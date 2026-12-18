// design_system - every ui component in every state, drawn by pyco base's own ui core.
// One entry per component group, and every control it draws also has a case on one of the golden
// pages of pyco-ui-tests: the gallery is what a person looks at, the goldens are what the
// machine checks.
//
// The shell is the components' own: a navigation column of entries on the left with the theme
// picker over it, and the picked entry's page on the right.
//
//   design_system                                     the gpu backend
//   design_system --software                          the shapes rasteriser, no graphics context
//   design_system --item <label>                      the entry to show, by name subsequence
//   design_system [--software] --screenshot out.png [--frames N]
//   design_system --theme default|dark|light|one_dark|tiniri_dark|tiniri_light
//   design_system --inspect                           the ui core's inspector over the gallery
//   design_system --width 900 --height 1200            the window size; a page scrolls when it does not fit
//   design_system --item Canvas --zoom 400                the Canvas entry's view at a zoom, in percent: 100 is one image pixel a device pixel
//   design_system --benchmark --item <label> [--frames 600] [--warmup 60] [--track-memory]
//                                                     one entry, headless, N frames: median / p90 / p99 / worst
//   design_system --rest                              every entry, headless, until it asks for no frame: exit 1 naming each that did not in two seconds
//
// A tool on `application::run`, at rest until there is a reason to draw - and the one tool here that
// keeps the gamepads: two of its entries are for a pad. The game family's
// controls are walked by one, and the Drag and drop entry's carry answers `wants_gamepad` with a pad
// on the desk, which is a check a hand makes there. So a pad's button is a reason to draw here, and
// the gamepad subsystem's look for a new pad - a turn every three seconds, and no frame - is what it
// costs at rest.

#include "pyco_base.h"
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>

using namespace pyco;

// ---- the gallery ------------------------------------------------------------------------
// One entry per group of components, in the order the port lands them. `declare` draws the
// entry's page into the builder; the navigation column and the page both read this table.

// One tile of the Tiles entry's folder: an id that stays the thing's own while its name and its
// place change, which is what a selection, a rename and a drag all go by.
constexpr uint32_t TILE_DEMO_CAPACITY = 40;
constexpr uint32_t TILE_DEMO_PICTURES = 9; // three shapes - square, wide, tall - in three colorings
struct tile_demo_item_t
{
    uint64_t id;
    char name[40];
    bool folder;
    uint32_t picture; // which of the generated pictures; meaningless for a folder and a note
    bool note;        // a file with no picture: its icon stands in
    uint32_t held;    // a folder's: how many tiles have been dropped into it
};

// The values the interactive controls edit. One struct the shell owns - never statics in the
// entries - so the gallery is one instance among any number, reachable and resettable.
// One hunk of the File diff entry's diff (a version control's diff page): what it took out of the old text, as bytes of it, and
// where it stands in the new - the line its old lines sit above, and how many lines each side holds.
struct file_diff_hunk_t
{
    uint32_t old_begin, old_end; // bytes of DIFF_BEFORE
    uint32_t line;               // the new text's line the hunk starts at: its new lines, or the line its old ones were above
    uint32_t old_lines;
    uint32_t new_lines;
    char id[16]; // its section's id: the old lines' pane
    // The bytes of its old lines that changed (`text::diff_changes`), from the old lines' start: the block's own offsets.
    pyco::text::match_span_t words[8];
    uint32_t word_count;
};
constexpr uint32_t FILE_DIFF_MAXIMUM_HUNKS = 8;
constexpr uint32_t FILE_DIFF_MAXIMUM_WORDS = 32; // the new side's changed words, every hunk's

struct demo_t
{
    // The Leader keys entry: the leader set on the gallery's context once the entry is shown, and the last command it
    // reported, with how many came.
    bool leader_set;
    uint64_t leader_last;
    uint32_t leader_count;
    // The Game entry: the second component family, drawn from the flat
    // defaults unless `--sheet <path>` hands it a skin. Its values are the caller's, as
    // everything in that family is.
    bool game_sound;
    bool game_music; // a second toggle, off: the two states side by side, since a label has to read beside both
    float32_t game_volume;
    float32_t game_health;
    uint32_t game_tab;
    uint32_t game_belt[5], game_belt_count[5]; // the Game entry's row of slots: which thing lies in each (0 = none) and how many
    ui::sheet_t game_sheet;
    shapes::surface_t game_image;
    bool game_skinned;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::texture_t game_texture;
#endif
    // The Data grid entry. Three grids, because what this component is cannot be shown
    // in one: the bands, the styling, and an open editor.
    ui::grid_t grid_main, grid_panes, grid_editing;
    bool grid_staged;
    uint32_t grid_panes_settle; // frames the frozen grid is still being scrolled away from its start for
    // The Curves entry: the app owns every curve, as the authoring family's first
    // rule says - the editor writes them in place and holds no copy of its own.
    ui::curve_t curve_tone, curve_shaped, curve_field_value;
    uint32_t curve_preset;
    bool curve_fitted; // what curve_set_easing answered: an ease that is no cubic comes back fitted
    // The Gradients entry: the runs are the app's, and a handful of named ones are
    // registered from code into the context's pool - the preset dropdown copies one into the editor
    // and Save puts the edited run back under its name, which every paint pointing at it follows.
    gradient_t gradient_value, gradient_states, gradient_field_value;
    ui::gradient_geometry_t gradient_geometry;
    uint32_t gradient_preset;
    // The Levels entry: a histogram measured once from an image the gallery
    // generates, the value the control edits and the tone curve over the backdrop - all the app's.
    ui::histogram_t histogram;
    ui::levels_value_t levels, levels_locked;
    ui::curve_t curve_backdrop;
    bool histogram_logarithmic;          // the entry's switch; --histogram-log starts it on
    ui::levels_channel_t levels_showing; // what the control said it was showing, which the backdrop follows
    // ...and what the app makes of the report, which is the half of the control a person can see:
    // the picture before, the same picture through the three baked tables, and the result binned
    // again. The control never applies anything; this is the app doing it, the way an app would.
    shapes::surface_t levels_before, levels_after;
    ui::histogram_t levels_result;
    bool levels_software; // which of the two paints the pictures are drawn with
#if !defined(PYCO_NO_GRAPHICS)
    graphics::context_t levels_gpu;
    graphics::texture_t levels_before_texture, levels_after_texture;
#endif
    // The Diagram entry: a small graph the gallery builds, what each of its nodes
    // means - here, a value and a color by the node's id - and the view's switches and last report.
    diagram::graph_t diagram;
    ui::diagram_view_t diagram_view;
    float64_t diagram_values[8];
    color_t diagram_colors[8];
    bool diagram_snap, diagram_dots, diagram_overview;
    char diagram_said[96];
    // ... and its ports and wires: each node's two rows a port each, the wires' shape for
    // what the view connects, arrows, and the probe - the app's tool, a marker on the wire it
    // pressed saying what that wire carries
    bool diagram_arrows, diagram_probe;
    uint32_t diagram_shape;
    diagram::wire_t diagram_probe_wire;
    float64_t diagram_probe_along;
    char diagram_over[96];
    // The Canvas entry: a picture the gallery generates, the canvas that shows it
    // and the switches over it - all the app's, as the canvas's value is.
    ui::canvas_t canvas;
    shapes::surface_t canvas_image;
    bool canvas_checkerboard, canvas_grid, canvas_rulers, canvas_snap;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::texture_t canvas_texture;
#endif
    // The Waveform entry: a sound the gallery generates, the view over it and its
    // switches and playhead - all the app's, as the waveform's value is.
    float32_t *waveform_sound;
    allocator_t *waveform_allocator;
    ui::waveform_t waveform;
    bool waveform_mixed, waveform_decibels, waveform_rms, waveform_playing;
    // The Tiles entry: a folder the gallery generates - pictures of three shapes,
    // two folders and a note - under a view whose every option is on a switch. The names, the order,
    // the selection and what a drop means are the app's, as they are for a tree and a table.
    ui::tile_view_t tiles;
    tile_demo_item_t tile_items[TILE_DEMO_CAPACITY];
    uint32_t tile_count;
    shapes::surface_t tile_pictures[TILE_DEMO_PICTURES];
#if !defined(PYCO_NO_GRAPHICS)
    graphics::texture_t tile_textures[TILE_DEMO_PICTURES];
#endif
    float32_t tile_size;
    bool tile_details, tile_zoom, tile_several, tile_marquee, tile_type_ahead, tile_drag, tile_drops, tile_hand;
    uint64_t tile_menu;                      // the tile the open context menu is about; 0 = the ground
    uint64_t tile_moved[TILE_DEMO_CAPACITY]; // a drop written down for the next frame: these tiles ...
    uint32_t tile_moved_count;               //
    uint64_t tile_moved_into;                // ... go into this folder
    char tile_outcome[192];                  // what the view last reported
    bool tooltip_arrow;                      // the Tooltips entry's switch; the theme carries it, so a preset change puts it back
    // The Charts entry. Its numbers come from a fixed seed and its time axis is pinned:
    // a gallery page that read the clock would draw a different picture tomorrow, which is the rule
    // the golden pages follow and there is no reason for a gallery to differ.
    ui::chart_t chart_lines, chart_bars, chart_scatter, chart_time, chart_pie;
    ui::chart3_t chart_surface;
    bool chart_ready;
    float32_t chart_x[80], chart_a[80], chart_b[80];
    float32_t chart_bars_first[6], chart_bars_second[6];
    float32_t chart_scatter_x[140], chart_scatter_y[140], chart_scatter_size[140];
    int64_t chart_times[80];
    float32_t chart_over_time[80];
    float32_t chart_shares[5];
    float32_t chart_surface_values[21 * 21];
    ui::code_document_t document;      // the code editor entry's four documents: the one being edited,
    ui::code_document_t code_wrapped;  // one wrapped at its width,
    ui::code_document_t code_readonly; // one that refuses edits,
    ui::code_document_t code_disabled; // and one that is disabled - each in a view of its own
    ui::code_view_t document_view;
    ui::code_view_t wrapped_view;
    ui::code_view_t readonly_view;
    ui::code_view_t disabled_view;
    // The first one's change bar: a source of the app's, which publishes once, at seeding, the
    // byte ranges of the lines the gallery says have changed - the array read where it lies.
    ui::code_source_t document_changes;
    ui::code_change_range_t document_change_ranges[4];
    // The hunk a press on the change bar opened under its lines (a version control's marks): its lines and kind, as
    // `code_change_at` answered; closed by its own button, read at the top of the next frame.
    bool peek_open;
    bool peek_close;
    ui::code_change_at_t peek;
    bool code_ready; // the four have been given their text
    // The fifth is a `.pdoc` under the format's own language provider: a real
    // schema, a real validation, and a real squiggle - no scripted answers anywhere.
    ui::code_document_t code_checked;
    ui::code_view_t checked_view;
    document::schema_t code_schema;
    document::editor_provider_t code_language;
    // The Code sections entry's four: one file per view, so each says one thing - plus the
    // document the peek pane shows.
    ui::code_document_t code_sections;
    ui::code_document_t code_peek;
    ui::code_document_t code_diff;
    ui::code_document_t code_hint;
    ui::code_view_t sections_view;
    ui::code_view_t peek_view;
    ui::code_view_t diff_view;
    ui::code_view_t hint_view;
    bool sections_ready;
    bool hint_answered; // the suggestion's pane was accepted or cancelled: it is declared until then
    // The File diff entry's: the new text, read-only, with the change source a real diff fed once, at seeding - its
    // ranges kept where they lie, as a published source's must be - and the hunks the washes and the old lines' panes
    // are declared from every frame.
    ui::code_document_t file_diff;
    ui::code_view_t file_diff_view;
    ui::code_source_t file_diff_changes;
    list_t<ui::code_change_range_t> file_diff_ranges;
    file_diff_hunk_t file_diff_hunks[FILE_DIFF_MAXIMUM_HUNKS];
    uint32_t file_diff_hunk_count;
    bool file_diff_ready;
    // ... and the new side's changed words: a style source of the view's, its ranges kept where they lie, published again
    // in the color the theme gives the added lines whenever that color moves.
    ui::code_source_t file_diff_words;
    ui::code_style_range_t file_diff_word_ranges[FILE_DIFF_MAXIMUM_WORDS];
    uint32_t file_diff_word_count;
    color_t file_diff_word_color;

    bool split_menu;
    uint32_t segment;
    bool shadows;
    bool reflections;
    bool fog;
    uint32_t filtering;
    bool grid_off[5]; // the check grid's columns, one per state
    bool grid_on[5];
    uint32_t grid_choice[5];
    ui::tag_input_t tags;          // the filled one
    ui::tag_input_t tags_empty;    // the placeholder
    ui::tag_input_t tags_narrow;   // narrow enough that its chips wrap
    ui::tag_input_t tags_focused;  // a forced state, so a screenshot shows the focused frame
    ui::tag_input_t tags_disabled; //
    char name[64];                 // the fields entry's values
    char search[64];
    char quick_open[64]; // the text page's quick open: text::fuzzy_score over a few synthetic paths
    char url[128];
    char weight[32];
    char secret[64];
    char invalid[64];
    char states[5][64];         // one per forced state, so the grid's rows do not share a value
    float32_t states_number[5]; //
    char notes[512];            // the text areas entry
    char wrapped[512];
    char growing[512];
    char scrolling[512];
    char message[512];   // the submit's box: cleared by its submit, as a commit box is
    char submitted[512]; // ... and what the last submit took from it
    float32_t exposure;  // the numbers entry
    float32_t roughness;
    int32_t samples;
    float64_t frequency;
    float32_t bounded;
    vector3_t position; // the vector field entry
    vector3_t scaling;
    vector2_t tiling;
    char path[128];
    float32_t volume; // the sliders entry
    float32_t balance;
    int32_t quality;
    float32_t range_low, range_high;
    char code[512];
    uint32_t projection; // the menus entry's dropdowns
    uint32_t compression;
    uint32_t sample_rate;
    bool word_wrap; // the menu's checked rows
    bool minimap;
    char material[64]; // the pickers entry's combo field
    char engine[64];
    color_t tint; // the color fields
    color_t glow;
    color_t inline_color;
    pyco::date_time_t due; // the dates entry
    pyco::date_time_t reminder;
    pyco::date_time_t span_start, span_end;
    pyco::date_time_t inline_day;
    float32_t sidebar; // the panes entry's split sizes, caller-owned so the app persists them
    float32_t log_height;
    float32_t thirds;
    uint32_t rail;         // the chrome entry's actionbar selection
    uint32_t command;      // the last toolbar_items index clicked
    uint32_t encoding;     // the statusbar item that opens a menu
    bool grid, snap, wire; // the toolbar toggles
    char new_name[64];     // the dialogs entry's prompt
    const char *answered;  // what the last dialog reported, shown beside the buttons
    ui::tree_t tree;       // the tree entry's three trees, whose state is the caller's
    ui::tree_t decorated;
    ui::tree_t status; // the status-marked tree: a version control's changes on its rows
    // The changes panel (a version control's): which of its files are staged - a bit each, by CHANGES_FILES' order - and the
    // line the panel's last action left.
    ui::tree_t changes;
    uint32_t changes_staged;
    char changes_said[96];
    ui::tree_t movable;
    ui::table_t files; // the table entry's state: selection, sort order, column widths
    const char *answered_table;
    ui::dock_t workspace; // the docking entry's tree, caller-owned as plain data
    bool workspace_staged;
    bool one_bar; // --tabs: every panel docked into one leaf
    ui::dock_tab_shape_t tab_shape;
    float32_t tab_gap;      // the bar's shape, live: everything the options say about a tab,
    float32_t tab_radius;   // driven from the entry so the effect of each is visible rather
    float32_t tab_bar_size; // than described
    float32_t tab_size;
    bool tab_accent;
    const char *answered_dock;
    ui::properties_t properties; // the properties entry's grid: the label column and the collapsed set are the caller's
    char properties_filter[64];
    char object_name[64];    // the values its rows edit
    char object_shader[192]; // a code_field in a property row: the editor's second host
    vector3_t object_position;
    float32_t object_mass;
    float32_t object_friction;
    int32_t object_layer;
    color_t object_tint;
    uint32_t object_shading;
    bool object_visible, object_shadows, object_static;
    char object_notes[256]; // its own, not the text areas entry's: two entries sharing one buffer is one entry editing the other
    const char *answered_property;
    const char *answered_tree;
    char moved_tree[128];
    uint32_t locked;             // a bit per node of the decorated tree: what its lock toggle holds
    uint64_t menu_row;           // the row whose overflow menu was chosen from
    char decorated_names[8][64]; // ... and its rows' names, which are the entry's own so that a rename has somewhere to land
    char renamed_tree[128];      // what the last rename did, said under the tree
    ui::tree_node_t movable_nodes[16];
    uint32_t movable_count;
    uint64_t drop_source, drop_target; // what the row callback saw; applied after the tree, never inside it
    int32_t drop_zone;                 // -1 above the target, 0 onto it, 1 below
    uint32_t drop_depth;               // and for an edge zone, the sibling level the pointer's x chose
    uint64_t self_drop_row;            // the dragged row whose own after edge the pointer is on right now, 0 when it is not
    uint32_t self_drop_depth;          // ... and that edge's chosen level, committed when the drag ends
    char drag_outcome[192];            // the drag and drop entry: what the last drop was, as the exchange decided it
    bool drag_trashed[8];              // ... which chips a move took away
    uint32_t drag_tab;                 // ... the tab its strip shows, which a drag held over a tab changes
    bool drag_refused;                 // ... and the thing carried was put down where nothing takes it, and is carried still
    uint64_t material_albedo;          // the reference fields entry: a small material - what each slot refers to, by the entry's own asset ids
    uint64_t material_normal;          //
    uint64_t material_sound;           //
    char material_name[64];            // ... its name, which takes dropped text
    char material_output[128];         // ... and where it is baked to, which takes a dropped file
    char material_outcome[160];        // ... what the last thing done to it was
    bool material_seeded;              //
    int32_t drag_list_row;             // ... and the row of the long list last dropped on, -1 before any
    const char *stage_open;            // --open <layer>: what a headless run stages, since it cannot press a menu open
    bool staged;                       // it is opened once, on the first frame, and left open
    bool staged_inner;                 // ... and the dialog stacked on it, once that one is open to declare it from
    // What the code editor's suggestion pane reported. A control inside a section runs in the
    // view's solve, so the app writes down what it said and acts on it at the top of the next
    // frame: Accept is an ordinary edit of the document the pane hangs in, Cancel shuts the pane.
    bool section_accepted, section_cancelled;
};

typedef void (*entry_declare_t)(ui::builder_t frame, demo_t *demo);

// The presets in theme_preset_t's order: what --theme takes, and what the picker shows.
static const char *PRESET_NAMES[] = {"default", "dark", "light", "one_dark", "tiniri_dark", "tiniri_light"};
static const char *PRESET_LABELS[] = {"Default", "Dark", "Light", "One Dark", "Tiniri Dark", "Tiniri Light"};

// The gallery's own look on top of whichever preset is picked. `set_theme(preset)` replaces every
// token, so anything the app has an opinion about has to be put back after each change - here the
// tooltip arrow, which every preset leaves at 0 because whether an interface's tooltips point at
// what they explain is the app's decision and not the library's.
static void _apply_theme(ui::context_t panel, ui::theme_preset_t preset, bool arrow)
{
    ui::set_theme(panel, preset);
    ui::theme_t tokens = ui::theme(panel);
    tokens.tooltip_arrow = arrow ? 5.0f : 0.0f;
    ui::set_theme(panel, tokens);
}

struct entry_t
{
    const char *label;
    entry_declare_t declare;
};

static void _entry_buttons(ui::builder_t frame, demo_t *demo);
static void _entry_checks(ui::builder_t frame, demo_t *demo);
static void _entry_icons(ui::builder_t frame, demo_t *demo);
static void _entry_text(ui::builder_t frame, demo_t *demo);
static void _entry_tags(ui::builder_t frame, demo_t *demo);
static void _entry_leader(ui::builder_t frame, demo_t *demo);
static void _entry_fields(ui::builder_t frame, demo_t *demo);
static void _entry_text_areas(ui::builder_t frame, demo_t *demo);
static void _entry_numbers(ui::builder_t frame, demo_t *demo);
static void _entry_sliders(ui::builder_t frame, demo_t *demo);
static void _entry_menus(ui::builder_t frame, demo_t *demo);
static void _entry_pickers(ui::builder_t frame, demo_t *demo);
static void _entry_dates(ui::builder_t frame, demo_t *demo);
static void _entry_tooltips(ui::builder_t frame, demo_t *demo);
static void _entry_dialogs(ui::builder_t frame, demo_t *demo);
static void _entry_chrome(ui::builder_t frame, demo_t *demo);
static void _entry_panes(ui::builder_t frame, demo_t *demo);
static void _entry_tree(ui::builder_t frame, demo_t *demo);
static void _entry_table(ui::builder_t frame, demo_t *demo);
static void _entry_properties(ui::builder_t frame, demo_t *demo);
static void _entry_docking(ui::builder_t frame, demo_t *demo);
static void _entry_code_editor(ui::builder_t frame, demo_t *demo);
static void _entry_code_sections(ui::builder_t frame, demo_t *demo);
static void _entry_file_diff(ui::builder_t frame, demo_t *demo);
static void _entry_charts(ui::builder_t frame, demo_t *demo);
static void _entry_data_grid(ui::builder_t frame, demo_t *demo);
static void _entry_game(ui::builder_t frame, demo_t *demo);
static void _entry_curves(ui::builder_t frame, demo_t *demo);
static void _entry_levels(ui::builder_t frame, demo_t *demo);
static void _entry_gradients(ui::builder_t frame, demo_t *demo);
static void _entry_canvas(ui::builder_t frame, demo_t *demo);
static void _entry_diagram(ui::builder_t frame, demo_t *demo);
static void _entry_waveform(ui::builder_t frame, demo_t *demo);
static void _entry_drag(ui::builder_t frame, demo_t *demo);
static void _entry_references(ui::builder_t frame, demo_t *demo);
static void _entry_tiles(ui::builder_t frame, demo_t *demo);

static entry_t GALLERY[] = {
    {"Buttons", _entry_buttons},
    {"Checkbox, radio, toggle", _entry_checks},
    {"Icons", _entry_icons},
    {"Fields", _entry_fields},
    {"Text areas", _entry_text_areas},
    {"Numbers", _entry_numbers},
    {"Sliders", _entry_sliders},
    {"Menus and dropdowns", _entry_menus},
    {"Combo and color", _entry_pickers},
    {"Dates and times", _entry_dates},
    {"Tooltips", _entry_tooltips},
    {"Modals and dialogs", _entry_dialogs},
    {"Chrome: bars and rails", _entry_chrome},
    {"Panes and splits", _entry_panes},
    {"Tree view", _entry_tree},
    {"Table view", _entry_table},
    {"Tiles", _entry_tiles},
    {"Data grid", _entry_data_grid},
    {"Properties", _entry_properties},
    {"Docking", _entry_docking},
    {"Drag and drop", _entry_drag},
    {"Reference fields", _entry_references},
    {"Code editor", _entry_code_editor},
    {"Code sections", _entry_code_sections},
    {"File diff", _entry_file_diff},
    {"Charts", _entry_charts},
    {"Curves", _entry_curves},
    {"Levels", _entry_levels},
    {"Gradients", _entry_gradients},
    {"Canvas", _entry_canvas},
    {"Waveform", _entry_waveform},
    {"Diagram", _entry_diagram},
    {"Game controls", _entry_game},
    {"Tag input", _entry_tags},
    {"Leader keys", _entry_leader},
    {"Text and layout", _entry_text},
};

// ---- the gallery's own prose ------------------------------------------------------------------
// A paragraph wraps at the width of the column it is in. A text leaf's default is `fit` - the
// unwrapped width - so a paragraph written as a plain text_muted is one line as wide as its text,
// and the page under it becomes wider than the window: a sideways scrollbar, and every `grow` row
// on the page laid out at that width rather than the window's. One helper for every paragraph in
// the gallery, so the next entry cannot forget the two options that say it.
static void _prose(ui::builder_t frame, const char *text)
{
    ui::text_muted(frame, text, {.wrap = pyco::text::wrap_t::word, .width = ui::grow()});
}

// ---- the Curves entry -----------------------------------------------------
//
// The first of the authoring controls: a function the app owns, edited on a canvas of handles. The
// entry is written the way an app would write one - a preset dropdown that calls `curve_set_easing`
// and a mode toolbar that calls `curve_editor_set_tangent` over whatever is selected - because the
// two doors an app drives this through are the part of it a screenshot cannot otherwise show.
// The five states, as a **table beside the names** and never a cast from the loop index:
// control_state_t begins with `automatic = 0`, so `(control_state_t)index` labels every panel one
// state off - the one called "disabled" forces `focused`, which is a picture of the wrong thing
// with the right caption. The data grid entry keeps the same pair for the same reason.
static const ui::control_state_t CURVE_STATES[] = {ui::control_state_t::normal, ui::control_state_t::hovered, ui::control_state_t::active,
                                                   ui::control_state_t::focused, ui::control_state_t::disabled};
static const char *CURVE_STATE_NAMES[] = {"normal", "hovered", "active", "focused", "disabled"};
static const char *const CURVE_PRESETS[] = {"linear", "in quad", "out quad", "in out cubic", "out back", "out bounce"};
static const ui::easing_kind_t CURVE_PRESET_KINDS[] = {
    ui::easing_kind_t::linear, ui::easing_kind_t::in_quad, ui::easing_kind_t::out_quad,
    ui::easing_kind_t::in_out_cubic, ui::easing_kind_t::out_back, ui::easing_kind_t::out_bounce};

static void _entry_curves(ui::builder_t frame, demo_t *demo)
{
    ui::heading(frame, "A curve, and the modes that shape it");
    _prose(frame, "Points with a tangent handle per side and a mode per side. `automatic` is a monotone cubic through the neighbours and never overshoots a value the points do not have - a tone curve is every point automatic; `free` is where the person put the handle, which is what a CSS easing is; `linear` and `constant` are a straight segment and a step. A handle's x is clamped into its own segment, so every curve is a function of x however it was built.");

    // `grow` on the row as well as on the column inside it: a `fit` box measures its children and
    // a `grow` child measures as its minimum, so a fit over a grow collapses to nothing - which
    // here is an editor 200 points tall and 0 wide, drawing nothing at all and saying nothing
    // about it.
    ui::begin_box(frame, {.id = "row", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(16.0f)});
    ui::begin_box(frame, {.id = "tone", .gap = ui::points(6.0f)});
    _prose(frame, "a tone curve: square, ends locked, no handles");
    ui::curve_editor(frame, "##tone", &demo->curve_tone,
                     {.width = 210.0f, .height = 210.0f, .square = true, .lock_ends = true, .no_handles = true, .interactions = ui::CURVE_INTERACTIVE});
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "shaped", .width = ui::grow(), .gap = ui::points(6.0f)});
    _prose(frame, "an easing, with a preset door and a mode toolbar");
    // The preset dropdown is `curve_set_easing`: every ease that IS a cubic comes back exact, and
    // the two that are not come back fitted - `fitted` is what says which, and the entry shows it.
    // Rows of controls that may not fit wrap rather than widening the page: a row too long for a
    // narrow window pushed the whole column past its edge, where the end of it was cut away.
    ui::begin_box(frame, {.id = "controls", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center, .wrap = true});
    uint32_t chosen = demo->curve_preset;
    if (ui::dropdown(frame, "Preset", CURVE_PRESETS, PYCO_COUNT_OF(CURVE_PRESETS), &chosen, 150.0f))
    {
        demo->curve_preset = chosen;
        ui::curve_set_easing(&demo->curve_shaped, CURVE_PRESET_KINDS[chosen], &demo->curve_fitted);
        demo->curve_shaped.minimum_y = -0.25f;
        demo->curve_shaped.maximum_y = 1.25f;
    }
    ui::text_muted(frame, demo->curve_fitted ? "fitted: not one cubic" : "exact: one cubic");
    ui::end_box(frame);
    // `control_size` travels by the scope, as it does on a compact toolbar: a row of small
    // buttons is a box that says small, not four buttons that each say it.
    ui::begin_box(frame, {.id = "modes", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(4.0f), .wrap = true, .control_size = ui::control_size_t::small});
    // Over the selection, which is the editor's own and is read back through its door: an app that
    // wants to act on what a person has picked needs nothing else.
    if (ui::button(frame, "Automatic"))
    {
        ui::curve_editor_set_tangent(frame, "##shaped", &demo->curve_shaped, ui::curve_tangent_t::automatic, ui::curve_tangent_t::automatic);
    }
    if (ui::button(frame, "Free"))
    {
        ui::curve_editor_set_tangent(frame, "##shaped", &demo->curve_shaped, ui::curve_tangent_t::free, ui::curve_tangent_t::free);
    }
    if (ui::button(frame, "Linear"))
    {
        ui::curve_editor_set_tangent(frame, "##shaped", &demo->curve_shaped, ui::curve_tangent_t::linear, ui::curve_tangent_t::linear);
    }
    if (ui::button(frame, "Step"))
    {
        ui::curve_editor_set_tangent(frame, "##shaped", &demo->curve_shaped, ui::curve_tangent_t::linear, ui::curve_tangent_t::constant);
    }
    ui::end_box(frame);
    ui::curve_editor(frame, "##shaped", &demo->curve_shaped,
                     {.width = 0.0f, .height = 200.0f, .interactions = ui::CURVE_INTERACTIVE, .readout = true, .decimals = 2});
    ui::end_box(frame);
    ui::end_box(frame);

    ui::heading(frame, "Every state, and the field");
    _prose(frame, "The compact form is the color field's anatomy exactly: the leading zone is a thumbnail of the curve, the zone is the door, and there is no chevron - a second mark into the same layer costs width in the one field whose value has the least to spare.");
    ui::begin_box(frame, {.id = "states", .direction = ui::direction_t::row, .gap = ui::points(12.0f), .wrap = true});
    for (uint32_t state_index = 0; state_index < PYCO_COUNT_OF(CURVE_STATE_NAMES); state_index++)
    {
        ui::begin_box(frame, {.id = "state", .key = state_index + 1, .gap = ui::points(4.0f)});
        ui::text_muted(frame, CURVE_STATE_NAMES[state_index]);
        ui::push_forced_state(frame, CURVE_STATES[state_index]);
        ui::curve_editor(frame, "##state", &demo->curve_tone, {.width = 96.0f, .height = 72.0f, .no_handles = true, .no_grid = true, .key = state_index + 1});
        ui::pop_forced_state(frame);
        ui::end_box(frame);
    }
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "fields", .width = ui::percent(0.6f), .gap = ui::points(8.0f)});
    // A headless run cannot press a thumbnail, so --open curve asks for the same layer once, by
    // the name the field gives it: the field's own id with "editor" one level under it.
    if (demo->stage_open && !demo->staged && strcmp(demo->stage_open, "curve") == 0)
    {
        demo->staged = true;
        ui::open(frame, ui::child_id(ui::id(frame, "Falloff"), "editor"),
                 {.kind = ui::layer_kind_t::popup, .anchor_id = ui::id(frame, "Falloff"), .placement = {.gap = 4.0f}});
    }
    ui::curve_field(frame, "Falloff", &demo->curve_field_value, {});
    ui::curve_field(frame, "Locked", &demo->curve_field_value, {.read_only = true});
    ui::curve_field(frame, "Refused", &demo->curve_field_value, {.invalid = true});
    ui::push_forced_state(frame, ui::control_state_t::disabled);
    ui::curve_field(frame, "Disabled", &demo->curve_field_value, {.disabled = true});
    ui::pop_forced_state(frame);
    ui::curve_field(frame, "No popup", &demo->curve_field_value, {.no_popup = true});
    ui::end_box(frame);
}

// ---- the Canvas entry -----------------------------------------------------
//
// The surface an image tool sits on, over a small picture the gallery **generates** - a sky, a sun,
// two hills and a hole in the alpha for the checkerboard to show through - so the entry needs no
// file and draws the same on every machine. Everything the canvas offers is live: the zoom's doors
// on the toolbar, the four switches, a selection, the guides, and the probe in the row under it.
constexpr uint32_t CANVAS_PICTURE_WIDTH = 96;
constexpr uint32_t CANVAS_PICTURE_HEIGHT = 64;

// The gallery's backend is `levels_software` and its device `levels_gpu`, set before either
// picture is made: a paint carries a texture and a surface, and each backend reads its own.
static void _canvas_picture(demo_t *demo, allocator_t *allocator)
{
    if (!shapes::surface_init(&demo->canvas_image, allocator, CANVAS_PICTURE_WIDTH, CANVAS_PICTURE_HEIGHT))
    {
        return;
    }
    for (uint32_t row = 0; row < CANVAS_PICTURE_HEIGHT; row++)
    {
        for (uint32_t column = 0; column < CANVAS_PICTURE_WIDTH; column++)
        {
            float32_t x = (float32_t)column + 0.5f;
            float32_t y = (float32_t)row + 0.5f;
            float32_t down = y / (float32_t)CANVAS_PICTURE_HEIGHT;
            float32_t red = 0.16f + 0.40f * down;
            float32_t green = 0.34f + 0.42f * down;
            float32_t blue = 0.76f + 0.20f * down;
            float32_t alpha = 1.0f;
            float32_t sun_x = x - 72.0f;
            float32_t sun_y = y - 17.0f;
            if (sun_x * sun_x + sun_y * sun_y <= 8.0f * 8.0f)
            {
                red = 1.0f;
                green = 0.84f;
                blue = 0.34f;
            }
            if (y >= 40.0f + 6.0f * sinf(x * 0.11f + 0.6f))
            {
                red = 0.32f;
                green = 0.58f;
                blue = 0.38f;
            }
            if (y >= 49.0f + 5.0f * sinf(x * 0.07f + 2.1f))
            {
                bool furrow = ((uint32_t)y % 4) == 0;
                red = furrow ? 0.16f : 0.21f;
                green = furrow ? 0.36f : 0.44f;
                blue = furrow ? 0.18f : 0.23f;
            }
            // the hole: transparent inside, half transparent round it
            float32_t hole_x = (x - 24.0f) / 11.0f;
            float32_t hole_y = (y - 20.0f) / 7.0f;
            float32_t hole = hole_x * hole_x + hole_y * hole_y;
            alpha = hole < 1.0f ? 0.0f : (hole < 1.6f ? 0.5f : 1.0f);
            uint8_t *pixel = demo->canvas_image.pixels + ((size_t)row * CANVAS_PICTURE_WIDTH + column) * 4;
            pixel[0] = (uint8_t)(red * 255.0f + 0.5f);
            pixel[1] = (uint8_t)(green * 255.0f + 0.5f);
            pixel[2] = (uint8_t)(blue * 255.0f + 0.5f);
            pixel[3] = (uint8_t)(alpha * 255.0f + 0.5f);
        }
    }
#if !defined(PYCO_NO_GRAPHICS)
    if (!demo->levels_software && graphics::is_valid(demo->levels_gpu))
    {
        uint32_t bytes = CANVAS_PICTURE_WIDTH * CANVAS_PICTURE_HEIGHT * 4;
        demo->canvas_texture = graphics::make_texture(demo->levels_gpu, {.width = CANVAS_PICTURE_WIDTH, .height = CANVAS_PICTURE_HEIGHT, .data = demo->canvas_image.pixels, .data_size = bytes, .label = "canvas picture"});
    }
#endif
}

static void _entry_canvas(ui::builder_t frame, demo_t *demo)
{
    ui::heading(frame, "An image under zoom, pan, rulers and guides");
    _prose(frame, "The surface an image tool sits on. Control or Command with the wheel zooms about the pointer - three notches to a doubling - and so does a pinch; the wheel alone and the bars scroll; Space with a drag, or the middle button, pans. A plain drag draws a selection, a drag out of a ruler makes a guide, a guide dragged back onto its ruler goes, and Escape puts back what a drag found. A zoom is device pixels per image pixel, so 100 % is one image pixel on one device pixel on any display.");
    ui::begin_box(frame, {.id = "canvas_tools", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center, .wrap = true});
    if (ui::button(frame, "Fit"))
    {
        ui::canvas_fit(&demo->canvas);
    }
    if (ui::button(frame, "1:1"))
    {
        ui::canvas_actual_pixels(&demo->canvas);
    }
    if (ui::button(frame, "Zoom out"))
    {
        ui::canvas_step_zoom(&demo->canvas, -1);
    }
    char percent[32];
    snprintf(percent, sizeof(percent), "%.0f %%", (float64_t)demo->canvas.zoom * 100.0);
    ui::text(frame, percent, {.width = ui::fixed(56.0f)});
    if (ui::button(frame, "Zoom in"))
    {
        ui::canvas_step_zoom(&demo->canvas, 1);
    }
    ui::toggle(frame, "Checkerboard", &demo->canvas_checkerboard);
    ui::toggle(frame, "Pixel grid", &demo->canvas_grid);
    ui::toggle(frame, "Rulers", &demo->canvas_rulers);
    ui::toggle(frame, "Snap", &demo->canvas_snap);
    ui::end_box(frame);

    ui::canvas_options_t options = {};
    options.width = CANVAS_PICTURE_WIDTH;
    options.height = CANVAS_PICTURE_HEIGHT;
    options.surface = &demo->canvas_image;
#if !defined(PYCO_NO_GRAPHICS)
    options.texture = demo->canvas_texture;
#endif
    options.checkerboard = demo->canvas_checkerboard;
    options.pixel_grid = demo->canvas_grid;
    options.rulers = demo->canvas_rulers;
    options.snap_to_guides = demo->canvas_snap;
    options.interactions = ui::CANVAS_INTERACTIVE;
    options.box = {.id = "canvas", .width = ui::grow(), .height = ui::fixed(380.0f)};
    ui::canvas_event_t event = ui::canvas_view(frame, &demo->canvas, options);
    // An image tool drops its selection on a click; the view never does it for the app, since a
    // click is as often the start of a tool's own gesture.
    if (event.clicked)
    {
        demo->canvas.has_selection = false;
    }

    // what the canvas reports: the pointer in image pixels, the probe's color, the selection
    ui::begin_box(frame, {.id = "canvas_status", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(12.0f), .align_y = ui::alignment_t::center, .wrap = true});
    char where[64];
    if (event.pointer_valid)
    {
        snprintf(where, sizeof(where), "x %.1f  y %.1f", (float64_t)event.pointer.x, (float64_t)event.pointer.y);
    }
    else
    {
        snprintf(where, sizeof(where), "the pointer is not over the image");
    }
    ui::text_muted(frame, where);
    ui::begin_box(frame, {.id = "probe", .width = ui::fixed(16.0f), .height = ui::fixed(16.0f), .style = {.fill = ui::checkerboard_paint(ui::context(frame), 4.0f), .corner_radius = ui::corners(3.0f)}});
    ui::box(frame, {.id = "color", .width = ui::grow(), .height = ui::grow(), .style = {.fill = event.pixel_valid ? ui::solid(event.pixel) : ui::none(), .corner_radius = ui::corners(3.0f)}});
    ui::end_box(frame);
    char color[32];
    if (event.pixel_valid)
    {
        snprintf(color, sizeof(color), "#%02x%02x%02x%02x", (uint32_t)(event.pixel.r * 255.0f + 0.5f), (uint32_t)(event.pixel.g * 255.0f + 0.5f), (uint32_t)(event.pixel.b * 255.0f + 0.5f),
                 (uint32_t)(event.pixel.a * 255.0f + 0.5f));
    }
    else
    {
        snprintf(color, sizeof(color), "-");
    }
    ui::text_muted(frame, color);
    char selection[64];
    if (demo->canvas.has_selection)
    {
        snprintf(selection, sizeof(selection), "selection %.0f x %.0f", (float64_t)demo->canvas.selection.width, (float64_t)demo->canvas.selection.height);
    }
    else
    {
        snprintf(selection, sizeof(selection), "no selection");
    }
    ui::text_muted(frame, selection);
    char guides[32];
    snprintf(guides, sizeof(guides), "%u guide%s", demo->canvas.guides.length, demo->canvas.guides.length == 1 ? "" : "s");
    ui::text_muted(frame, guides);
    ui::end_box(frame);
}

// ---- the Diagram entry ----------------------------------------------
//
// A graph the gallery builds - five nodes, two of them in a frame - whose nodes hold the library's
// own controls: what a node means is the gallery's, kept by the node's id, and the view draws the
// frame and the header round it. Each node's two rows are a port each - an amount and a color -
// and the wires between them are drawn in their kind's paint, a float dashed. Everything the view
// offers is live: the pan, the zoom about the pointer, the selection and a marquee, moving with the
// arrows too, collapse, a frame resized and made round the selection, Delete and duplicate; a drag
// from a port connects - a click carries the connection, the next click puts it down - a wire
// is selected, deleted and split by a double click, its middle segment dragged where it is
// orthogonal. **The probe** is the app's tool: a press on a wire is the gallery's, which puts a
// marker on that wire where it was pressed saying what it carries - the gallery's own number or
// color, which is what a circuit's probe would read from its simulator.
static const char *const DIAGRAM_DEMO_TITLES[5] = {"Noise", "Levels", "Blend", "Tint", "Output"};
static const char *const DIAGRAM_DEMO_SHAPES[3] = {"Curves", "Straight", "Orthogonal"};

// The gallery's answer of what connects: a port takes a port of its own kind.
static bool _diagram_same_kind(void *user_data, diagram::port_t from, diagram::port_t to)
{
    const diagram::graph_t *graph = (const diagram::graph_t *)user_data;
    diagram::port_description_t one = {};
    diagram::port_description_t two = {};
    return diagram::describe(*graph, from, &one) && diagram::describe(*graph, to, &two) && (!one.kind || !two.kind || one.kind == two.kind); // a kind is interned: one pointer a name
}

static diagram::port_t _diagram_demo_port(demo_t *demo, uint64_t node, const char *name, diagram::side_t side, diagram::direction_t direction, const char *kind)
{
    diagram::port_description_t port = {};
    port.node = {node};
    port.name = name;
    port.side = side;
    port.placement = diagram::placement_t::row;
    port.direction = direction;
    port.kind = kind;
    return diagram::add_port(&demo->diagram, port);
}

static void _diagram_build(demo_t *demo, allocator_t *allocator)
{
    demo->diagram.allocator = allocator;
    const float64_t places[5][2] = {{40.0, 60.0}, {300.0, 40.0}, {560.0, 120.0}, {300.0, 230.0}, {820.0, 140.0}};
    for (uint32_t index = 0; index < 5; index++)
    {
        diagram::node_description_t node = {};
        node.x = places[index][0];
        node.y = places[index][1];
        node.width = 180.0f;
        node.height = 100.0f;
        diagram::add_node(&demo->diagram, node);
        demo->diagram_values[index] = 0.25 * (float64_t)(index + 1);
        demo->diagram_colors[index] = color_from_hsv(0.12f * (float32_t)index, 0.55f, 0.85f);
    }
    diagram::node_description_t frame = {};
    frame.x = 270.0;
    frame.y = 0.0;
    frame.width = 240.0f;
    frame.height = 380.0f;
    frame.is_frame = true;
    diagram::node_t made = diagram::add_node(&demo->diagram, frame);
    const uint64_t members[2] = {2, 4};
    diagram::set_frame(&demo->diagram, members, 2, made);
    // each node's rows: its amount and its color, in on the left and out on the right
    diagram::port_t value = _diagram_demo_port(demo, 1, "amount", diagram::side_t::right, diagram::direction_t::out, "float");
    diagram::port_t noise = _diagram_demo_port(demo, 1, "color", diagram::side_t::right, diagram::direction_t::out, "color");
    diagram::port_t ins[5] = {};
    diagram::port_t outs[5] = {};
    for (uint64_t node = 2; node <= 5; node++)
    {
        ins[node - 1] = _diagram_demo_port(demo, node, "amount", diagram::side_t::left, diagram::direction_t::in, "float");
        outs[node - 1] = _diagram_demo_port(demo, node, "color", node == 5 ? diagram::side_t::left : diagram::side_t::right, node == 5 ? diagram::direction_t::in : diagram::direction_t::out, "color");
    }
    diagram::connect(&demo->diagram, {noise.id}, {outs[1].id}, diagram::shape_t::curve);     // the noise into Levels' color ...
    diagram::connect(&demo->diagram, {value.id}, {ins[2].id}, diagram::shape_t::curve);      // ... its amount into Blend's
    diagram::connect(&demo->diagram, {value.id}, {ins[3].id}, diagram::shape_t::orthogonal); // ... and Tint's
    diagram::connect(&demo->diagram, {outs[2].id}, {outs[4].id}, diagram::shape_t::curve);   // Blend into the output
    demo->diagram_snap = true;
    demo->diagram_overview = true;
    demo->diagram_arrows = true;
    snprintf(demo->diagram_said, sizeof(demo->diagram_said), "nothing yet");
}

// What a wire carries, in the gallery's own words: its `from` end's node's amount, or its color.
static void _diagram_carried(const demo_t *demo, diagram::wire_t wire, char *out, size_t size)
{
    diagram::wire_description_t record = {};
    diagram::port_description_t from = {};
    if (!diagram::describe(demo->diagram, wire, &record) || !diagram::describe(demo->diagram, diagram::port_t{record.from.id}, &from) || from.node.id < 1 || from.node.id > 5)
    {
        snprintf(out, size, "-");
        return;
    }
    uint32_t at = (uint32_t)(from.node.id - 1);
    if (from.kind && strcmp(from.kind, "float") == 0)
    {
        snprintf(out, size, "%.2f", demo->diagram_values[at]);
        return;
    }
    const color_t &color = demo->diagram_colors[at];
    snprintf(out, size, "#%02x%02x%02x", (uint32_t)(color.r * 255.0f + 0.5f), (uint32_t)(color.g * 255.0f + 0.5f), (uint32_t)(color.b * 255.0f + 0.5f));
}

static void _entry_diagram(ui::builder_t frame, demo_t *demo)
{
    ui::heading(frame, "Nodes on a canvas that pans and zooms");
    _prose(frame, "A diagram the app owns, drawn and edited: each node holds the library's own controls, at any zoom a field rather than a picture of one. A swipe, the bars and the middle button pan - Space and a drag too, while the canvas has the keyboard; a pinch, Control or Command with the wheel and a mouse's notch zoom about the pointer. A click selects, Shift adds, Command toggles, a drag from the ground draws a marquee; a node dragged moves the selection - into a frame or out of one - and the arrows nudge it. The chevron collapses a node, a frame's edges resize it, F fits, Delete deletes, Command D duplicates. Every edit is reported as the events that undo it, one group a gesture.");
    _prose(frame, "A drag from a port connects it to a port of its own kind - a click carries the connection and the next click puts it down; a drag from a full input picks its wire up, and let go over nothing takes it away. Alt and a click clears a port. A wire is selected and deleted as a node is, split by a double click and, orthogonal, moved by its middle. With the probe on, a press on a wire is the gallery's: a marker on it says what it carries.");
    ui::begin_box(frame, {.id = "diagram_tools", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center, .wrap = true});
    if (ui::button(frame, "Fit"))
    {
        ui::diagram_fit(&demo->diagram_view, false);
    }
    if (ui::button(frame, "Fit the selection"))
    {
        ui::diagram_fit(&demo->diagram_view, true);
    }
    if (ui::button(frame, "Zoom out"))
    {
        ui::diagram_step_zoom(&demo->diagram_view, -1);
    }
    char percent[32];
    snprintf(percent, sizeof(percent), "%.0f %%", (float64_t)demo->diagram_view.zoom * 100.0);
    ui::text(frame, percent, {.width = ui::fixed(56.0f)});
    if (ui::button(frame, "Zoom in"))
    {
        ui::diagram_step_zoom(&demo->diagram_view, 1);
    }
    if (ui::button(frame, "Frame the selection"))
    {
        ui::diagram_frame_selection(&demo->diagram_view);
    }
    ui::toggle(frame, "Snap", &demo->diagram_snap);
    ui::toggle(frame, "Dots", &demo->diagram_dots);
    ui::toggle(frame, "Overview", &demo->diagram_overview);
    ui::toggle(frame, "Arrows", &demo->diagram_arrows);
    ui::toggle(frame, "Probe", &demo->diagram_probe);
    ui::dropdown(frame, "##shape", DIAGRAM_DEMO_SHAPES, 3, &demo->diagram_shape, 130.0f);
    ui::end_box(frame);

    const ui::theme_t &tokens = ui::theme(frame);
    const ui::diagram_kind_t kinds[2] = {
        {"color", ui::solid(color_t{0.94f, 0.58f, 0.22f, 1.0f}), 2.5f, 0.0f, 0.0f},
        {"float", ui::solid(tokens.accent), 2.0f, 6.0f, 4.0f},
    };
    ui::diagram_options_t options = {};
    options.ground = demo->diagram_dots ? ui::diagram_ground_t::dots : ui::diagram_ground_t::lines;
    options.snap = demo->diagram_snap;
    options.overview = demo->diagram_overview;
    options.interactions = ui::DIAGRAM_INTERACTIVE;
    options.kinds = kinds;
    options.kind_count = 2;
    options.arrow = demo->diagram_arrows;
    options.accepts = _diagram_same_kind;
    options.user_data = &demo->diagram;
    options.wire_shape = (diagram::shape_t)demo->diagram_shape;
    options.tool = demo->diagram_probe ? ui::diagram_tool_t::app : ui::diagram_tool_t::select;
    options.box = {.id = "diagram", .width = ui::grow(), .height = ui::fixed(420.0f)};
    ui::diagram_event_t event = ui::begin_diagram(frame, &demo->diagram_view, &demo->diagram, options);
    uint32_t count = 0;
    const uint64_t *seen = ui::diagram_seen(demo->diagram_view, &count);
    for (uint32_t index = 0; index < count; index++)
    {
        diagram::node_t node = {seen[index]};
        bool known = node.id >= 1 && node.id <= 5;
        const char *title = known ? DIAGRAM_DEMO_TITLES[node.id - 1] : (node.id == 6 ? "Adjustments" : "Node");
        ui::diagram_detail_t detail = ui::begin_diagram_node(frame, &demo->diagram_view, node, {.title = title});
        if (detail == ui::diagram_detail_t::whole && known)
        {
            // a row a port: the control named, and the port beside it
            uint32_t at = (uint32_t)(node.id - 1);
            ui::begin_box(frame, {.id = "amount row"});
            ui::number_field(frame, "Amount", &demo->diagram_values[at], {.minimum = 0.0, .maximum = 1.0, .step = 0.05, .width = 156.0f});
            ui::end_box(frame);
            ui::diagram_port(frame, &demo->diagram_view, diagram::port(demo->diagram, node, "amount"));
            ui::begin_box(frame, {.id = "color row"});
            ui::color_field(frame, "##color", &demo->diagram_colors[at], {.width = 156.0f});
            ui::end_box(frame);
            ui::diagram_port(frame, &demo->diagram_view, diagram::port(demo->diagram, node, "color"));
        }
        if (detail != ui::diagram_detail_t::none)
        {
            ui::end_diagram_node(frame, &demo->diagram_view);
        }
    }
    // the probe: the tool's press on a wire is the gallery's, and its marker rides that wire
    if (demo->diagram_probe && event.pressed_button == ui::POINTER_BUTTON_LEFT && event.pressed.element == diagram::element_t::wire)
    {
        demo->diagram_probe_wire = {event.pressed.id};
        demo->diagram_probe_along = event.pressed.along;
    }
    if (demo->diagram_probe && diagram::element(demo->diagram, demo->diagram_probe_wire.id) == diagram::element_t::wire)
    {
        char reading[32];
        _diagram_carried(demo, demo->diagram_probe_wire, reading, sizeof(reading));
        ui::begin_diagram_marker(frame, &demo->diagram_view,
                                 {.box = {.id = "probe", .padding = ui::edges(8.0f, 3.0f), .style = {.fill = ui::solid(tokens.background_raised), .border = ui::solid(tokens.accent), .border_width = ui::pixels(1.0f), .corner_radius = ui::pill()}},
                                  .wire = demo->diagram_probe_wire,
                                  .along = demo->diagram_probe_along,
                                  .align_x = ui::alignment_t::center,
                                  .align_y = ui::alignment_t::end,
                                  .upright = true});
        ui::text(frame, reading);
        ui::end_diagram_marker(frame, &demo->diagram_view);
    }
    ui::end_diagram(frame, &demo->diagram_view);
    // what the view last said, in a line under it
    if (event.committed)
    {
        snprintf(demo->diagram_said, sizeof(demo->diagram_said), "an edit of %u event%s - one undo step", event.edit_count, event.edit_count == 1 ? "" : "s");
    }
    else if (event.cancelled)
    {
        snprintf(demo->diagram_said, sizeof(demo->diagram_said), "a gesture put back");
    }
    else if (event.activated)
    {
        snprintf(demo->diagram_said, sizeof(demo->diagram_said), "node %llu opened", (unsigned long long)event.node.id);
    }
    else if (event.renamed)
    {
        snprintf(demo->diagram_said, sizeof(demo->diagram_said), "renamed to %s", event.name);
    }
    else if (event.wire_dropped)
    {
        snprintf(demo->diagram_said, sizeof(demo->diagram_said), "a connection let go over nothing at %.0f, %.0f", event.x, event.y);
    }
    // what the pointer is over, every frame
    static const char *const ELEMENTS[5] = {"nothing", "node", "port", "joint", "wire"};
    const ui::diagram_hit_t &over = event.hovered;
    if (over.element == diagram::element_t::wire)
    {
        snprintf(demo->diagram_over, sizeof(demo->diagram_over), "over wire %llu, %.0f along %.0f", (unsigned long long)over.id, over.along, over.length);
    }
    else if (event.pointer_valid && over.element != diagram::element_t::none)
    {
        snprintf(demo->diagram_over, sizeof(demo->diagram_over), "over %s %llu", ELEMENTS[(uint32_t)over.element], (unsigned long long)over.id);
    }
    else if (event.pointer_valid)
    {
        snprintf(demo->diagram_over, sizeof(demo->diagram_over), "over the ground");
    }
    uint32_t selected = 0;
    diagram::selection(demo->diagram, &selected);
    char status[256];
    snprintf(status, sizeof(status), "%u selected - %s - %s", selected, demo->diagram_said, demo->diagram_over[0] ? demo->diagram_over : "the pointer is elsewhere");
    ui::text_muted(frame, status);
}

// ---- the Waveform entry ---------------------------------------------------
//
// A sound looked at: two seconds of stereo the gallery **generates** - a chirp under a swell on the
// left and a struck tone decaying on the right - so the entry needs no file and draws the same on
// every machine. Everything the view offers is live: the zoom about the pointer, the pan, a
// selection, the window's doors and the lane switches on the toolbar, and Play, which moves the
// playhead by the frame's own clock with `follow` on, so the window pages along under it. A click
// puts the playhead where it was pressed, which is the door a player seeks through.
constexpr uint32_t WAVEFORM_DEMO_RATE = 48000;
constexpr uint32_t WAVEFORM_DEMO_FRAMES = WAVEFORM_DEMO_RATE * 2;

static void _waveform_sound(demo_t *demo, allocator_t *allocator)
{
    demo->waveform_allocator = allocator;
    demo->waveform_sound = allocate_array<float32_t>(allocator, (size_t)WAVEFORM_DEMO_FRAMES * 2);
    if (!demo->waveform_sound)
    {
        return;
    }
    random_t noise = {};
    random_seed(&noise, 2405);
    for (uint32_t frame = 0; frame < WAVEFORM_DEMO_FRAMES; frame++)
    {
        float64_t time = (float64_t)frame / (float64_t)WAVEFORM_DEMO_RATE;
        float64_t swell = sin(3.14159265358979323846 * time / 2.0);
        float64_t chirp = sin(2.0 * 3.14159265358979323846 * (40.0 + 230.0 * time) * time) * 0.85 * swell * swell;
        float64_t tone = sin(2.0 * 3.14159265358979323846 * 110.0 * time) * 0.9 * exp(-1.6 * time) + (float64_t)random_range(&noise, -0.04f, 0.04f);
        demo->waveform_sound[(size_t)frame * 2] = (float32_t)chirp;
        demo->waveform_sound[(size_t)frame * 2 + 1] = (float32_t)tone;
    }
}

// A second as a person reads it at this zoom: m:ss.mmm.
static void _seconds_text(char *out, size_t size, float64_t seconds)
{
    uint64_t milliseconds = (uint64_t)floor((seconds > 0.0 ? seconds : 0.0) * 1000.0 + 0.5);
    snprintf(out, size, "%llu:%02llu.%03llu", (unsigned long long)(milliseconds / 60000), (unsigned long long)(milliseconds / 1000 % 60), (unsigned long long)(milliseconds % 1000));
}

// ---- drag and drop ------------------------------------------------------------------
// **A drag is a copy carried by the pointer.** A chip says what a drag from it carries, a well says
// what it takes, and the core does the rest: it matches the two, picks the operation, lights the
// well, draws what follows the pointer, opens the tab a drag is held over and scrolls the list a
// drag rests at the edge of. What is written under the wells is what that exchange decided - the
// entry works none of it out.

struct drag_chip_t
{
    const char *label;
    const char *glyph;
    const char *paths[2]; // the files it stands for; none for the chip that is text
    uint32_t path_count;
    const char *sentence; // ... or the text it carries
};

static const drag_chip_t DRAG_CHIPS[] = {
    {"brick.png", "file", {"/assets/textures/brick.png"}, 1, nullptr},
    {"impact.wav", "file", {"/assets/sounds/impact.wav"}, 1, nullptr},
    {"notes.txt", "file", {"/assets/notes.txt"}, 1, nullptr},
    {"2 pictures", "copy", {"/assets/textures/brick.png", "/assets/textures/moss.png"}, 2, nullptr},
    {"A sentence", "pencil", {}, 0, "The quick brown fox jumps over the lazy dog."},
};

// The clipboard's own signature: a chip's Copy would hand this very function to
// application::set_clipboard_provider. It is asked once, when the drag begins, for a payload worth
// building only if it is dragged - here a selection's paths as a text/uri-list.
static bool _drag_chip_provide(void *user_data, const char *mime_type, allocator_t *allocator, void **data, size_t *size)
{
    const drag_chip_t *chip = (const drag_chip_t *)user_data;
    if (strcmp(mime_type, application::FORMAT_FILES) != 0)
    {
        return false;
    }
    return filesystem::uri_list_from_paths(allocator, chip->paths, chip->path_count, data, size) && *data;
}

static ui::style_t _drag_surface(const ui::theme_t &tokens, bool raised)
{
    return {.fill = ui::solid(raised ? tokens.surface_active : tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(tokens.corner_radius)};
}

static void _drag_chip(ui::builder_t frame, demo_t *demo, uint32_t index)
{
    static const char *const file_formats[] = {application::FORMAT_FILES};
    const drag_chip_t &chip = DRAG_CHIPS[index];
    const ui::theme_t &tokens = ui::theme(frame);
    uint32_t glyph = 0;
    ui::icon_index(ui::builtin_icons(), chip.glyph, &glyph);
    // The two forms a source has. A sentence is the bytes outright, copied when the chip is
    // declared; a file chip announces its format and is asked for the bytes only if it is dragged.
    application::clipboard_flavor_t sentence = {application::FORMAT_TEXT, chip.sentence, chip.sentence ? strlen(chip.sentence) : 0};
    ui::drag_source_t source = {};
    if (chip.sentence)
    {
        source.flavors = &sentence;
        source.flavor_count = 1;
    }
    else
    {
        source.formats = file_formats;
        source.format_count = 1;
        source.provide = _drag_chip_provide;
        source.user_data = (void *)&chip; // a constant of the program: it outlives the frame, which a provider's user_data must
    }
    source.operations = application::DROP_COPY | application::DROP_MOVE;
    source.image.figures = &ui::builtin_icons();
    source.image.icon = glyph;
    source.image.label = chip.label;
    source.image.count = chip.path_count > 1 ? chip.path_count : 1;
    source.put_back = true; // put down on the chip it came from, it is back where it was: Enter twice is no drop
    ui::item_t item = ui::begin_item(frame,
                                     {.id = chip.label, .direction = ui::direction_t::row, .gap = ui::points(6.0f), .padding = ui::edges(10.0f, 6.0f), .align_y = ui::alignment_t::center, .style = _drag_surface(tokens, false)},
                                     {.tab_stop = true, .drag_source = &source});
    ui::icon(frame, ui::builtin_icons(), glyph);
    ui::text(frame, chip.label);
    ui::end_box(frame);
    // A drag for a person who uses no pointer: Enter or Space on the chip picks its thing up, with
    // nothing held, and from the next frame it is carried by the cursor. When that happens is the
    // component's to say - here a key's activation and not a click, a press that travels being
    // the held drag it always was.
    if (item.activated && !item.clicked)
    {
        ui::drag_pick_up(frame, item.id);
    }
    if (item.drag_refused)
    {
        demo->drag_refused = true; // put down where nothing takes it: still carried, and the line under the wells says so
    }
    // The source is told what became of its drag on the frame it ends, and a move is the source's
    // to carry out: the trash took this chip, so the chip goes.
    if (item.drag_ended && item.drop_operation == application::DROP_MOVE)
    {
        demo->drag_trashed[index] = true;
    }
}

// A well: what it is called, what it says it takes, and the target that says so to the core.
static ui::item_t _drag_well(ui::builder_t frame, const char *label, const char *takes_what, const ui::drop_target_t *takes)
{
    ui::item_t well = ui::begin_item(frame, {.id = label, .width = ui::grow(), .height = ui::fixed(92.0f), .gap = ui::points(4.0f), .padding = ui::edges(10.0f), .style = _drag_surface(ui::theme(frame), false)},
                                     {.tab_stop = true, .drop_target = takes}); // a stop for the cursor: where a thing carried by the keyboard is put down
    ui::text(frame, label);
    ui::text_muted(frame, takes_what, {.wrap = pyco::text::wrap_t::word, .width = ui::grow()});
    ui::end_box(frame);
    return well;
}

// What a drop was, written down for the line under the wells. The frame that reports a drop still
// sees the drag - ended, with what became of it - so the count is asked of the drag itself.
static void _drag_record(ui::builder_t frame, demo_t *demo, const char *where, const ui::item_t &item)
{
    if (!item.dropped)
    {
        return;
    }
    const ui::drag_payload_t *payload = ui::drag_payload(frame);
    const char *operation = item.drop.operation == application::DROP_MOVE ? "move" : (item.drop.operation == application::DROP_LINK ? "link" : "copy");
    snprintf(demo->drag_outcome, sizeof(demo->drag_outcome), "%s took %s as a %s: %u thing(s) in %zu byte(s).", where, item.drop.format, operation, payload ? payload->count : 1u, item.drop.size);
}

static void _entry_drag(ui::builder_t frame, demo_t *demo)
{
    static const char *const files[] = {"text/uri-list"};
    static const char *const words[] = {"text/plain"};
    static const char *const anything[] = {"*/*"};
    static const char *const TABS[] = {"Notes", "Archive"};
    const ui::theme_t &tokens = ui::theme(frame);
    ui::drop_target_t takes_files = {files, 1, application::DROP_COPY};
    ui::drop_target_t takes_words = {words, 1, application::DROP_COPY};
    ui::drop_target_t takes_anything = {anything, 1, application::DROP_MOVE};

    ui::heading(frame, "Things to pick up");
    _prose(frame, "Each chip says what a drag from it carries: the file chips announce text/uri-list and build it only when a drag begins, the sentence carries its text outright. A path is not text, so no file lands in the well that takes text. Every chip allows a copy and a move.");
    _prose(frame, "Without a pointer: Tab to a chip and press Enter, and its thing is picked up - carried, with nothing held. Tab carries it from stop to stop, the image beside the stop the cursor is on and the well under it lit; Enter puts it down there, and Escape, or Enter back on the chip it came from, puts it back. In a context that asks for spatial navigation, as a game's does, the arrows and a pad's stick carry it too.");
    ui::begin_box(frame, {.id = "chips", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(8.0f), .wrap = true, .align_y = ui::alignment_t::center});
    bool any_trashed = false;
    for (uint32_t index = 0; index < PYCO_COUNT_OF(DRAG_CHIPS); index++)
    {
        any_trashed = any_trashed || demo->drag_trashed[index];
        if (!demo->drag_trashed[index])
        {
            _drag_chip(frame, demo, index);
        }
    }
    if (any_trashed && ui::button(frame, "Put them back"))
    {
        memset(demo->drag_trashed, 0, sizeof(demo->drag_trashed));
    }
    ui::end_box(frame);

    ui::heading(frame, "Places to put them");
    _prose(frame, "The well under the pointer - or under the cursor, for a thing carried by the keyboard - that takes the drag is lit, and the image says what letting go or putting down would do: a plus for a copy, nothing for a move. The first well takes files only when every one of them is a picture - it reads the drag as it declares, and says it takes it only when it would.");
    // A target that takes a drag only for what is in it. The bytes cannot change mid-drag, so
    // what it reads now is what it would be handed; one frame behind like every item option.
    bool pictures = false;
    const void *list = nullptr;
    size_t list_size = 0;
    if (ui::drag_data(frame, application::FORMAT_FILES, &list, &list_size))
    {
        char **paths = nullptr;
        uint32_t count = filesystem::uri_list_paths(allocator_temporary(), list, list_size, &paths);
        pictures = count > 0;
        for (uint32_t index = 0; index < count; index++)
        {
            pictures = pictures && filesystem::path_has_extension(string(paths[index]), "png;jpg;jpeg;bmp");
        }
    }
    ui::begin_box(frame, {.id = "wells", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(12.0f)});
    _drag_record(frame, demo, "Pictures", _drag_well(frame, "Pictures", "Files, and only when every one is a picture.", pictures ? &takes_files : nullptr));
    _drag_record(frame, demo, "Text", _drag_well(frame, "Text", "text/plain - which takes the sentence, and no file.", &takes_words));
    _drag_record(frame, demo, "The trash", _drag_well(frame, "Trash", "Anything, and only as a move: the chip it takes goes.", &takes_anything));
    ui::end_box(frame);
    const ui::drag_payload_t *payload = ui::drag_payload(frame);
    if (payload && !payload->ended && payload->carried)
    {
        // carried: no button holds it, so the line says how it is put down - and that the last try found no taker
        ui::text_muted(frame, ui::format(frame, "Carried: %u thing(s) as %s%s. Enter, or a press, puts it down; Escape puts it back.%s", payload->count, payload->formats[0], payload->format_count > 1 ? " and more" : "",
                                         demo->drag_refused ? " Nothing takes it there - it is carried still." : ""));
    }
    else if (payload && !payload->ended)
    {
        ui::text_muted(frame, ui::format(frame, "In flight: %u thing(s) as %s%s.", payload->count, payload->formats[0], payload->format_count > 1 ? " and more" : ""));
    }
    else
    {
        demo->drag_refused = false;
        ui::text_muted(frame, demo->drag_outcome[0] ? demo->drag_outcome : "Nothing has been dropped yet.");
    }

    ui::heading(frame, "A list a drag scrolls");
    _prose(frame, "Carry a file chip to the list's bottom edge and rest there: resting at the edge for a moment is what starts it, so a chip carried across the edge on its way somewhere else scrolls nothing. How deep the pointer then sits in the band inside the edge steers how fast it goes; pull back past the band and it lets go. Every slot takes files.");
    ui::begin_box(frame, {.id = "long list", .width = ui::grow(), .height = ui::fixed(156.0f), .style = _drag_surface(tokens, false), .overflow = ui::overflow_t::scroll_y, .scrollbars = true});
    for (uint32_t row = 0; row < 40; row++)
    {
        ui::item_t slot = ui::begin_item(frame, {.id = "slot", .key = row + 1, .width = ui::grow(), .padding = ui::edges(10.0f, 5.0f)}, {.drop_target = &takes_files});
        ui::text(frame, ui::format(frame, "Slot %u%s", row + 1, demo->drag_list_row == (int32_t)row ? " - the last drop landed here" : ""));
        ui::end_box(frame);
        if (slot.dropped)
        {
            demo->drag_list_row = (int32_t)row;
            _drag_record(frame, demo, ui::format(frame, "Slot %u", row + 1), slot);
        }
    }
    ui::end_box(frame);

    ui::heading(frame, "A tab a drag opens");
    _prose(frame, "A tab is no target: nothing is dropped on it. It asks to be told how long a drag has been held over it, and comes forward after half a second - which is how a drag reaches a well that was not on screen when it began. A thing carried by the keyboard rests on the tab the cursor is on in the same way: Tab to Archive, wait, and Tab on to the well behind it.");
    ui::begin_box(frame, {.id = "tabs", .direction = ui::direction_t::row, .gap = ui::points(2.0f)});
    for (uint32_t tab = 0; tab < PYCO_COUNT_OF(TABS); tab++)
    {
        ui::item_t item = ui::begin_item(frame, {.id = TABS[tab], .padding = ui::edges(14.0f, 6.0f), .style = _drag_surface(tokens, demo->drag_tab == tab)}, {.tab_stop = true, .drag_hover = true});
        ui::text(frame, TABS[tab]);
        ui::end_box(frame);
        // The core says for how long; opening is the component's, and the core opens nothing.
        // (Under a carried drag Enter on the tab is a put-down, which a tab refuses: it opens by
        // the dwell, as under a held one.)
        if (item.activated || (item.drag_hovered && item.drag_hover_time >= ui::DRAG_SPRING_DELAY))
        {
            demo->drag_tab = tab;
        }
    }
    ui::end_box(frame);
    if (demo->drag_tab == 0)
    {
        ui::begin_box(frame, {.id = "notes panel", .width = ui::grow(), .height = ui::fixed(92.0f), .padding = ui::edges(10.0f), .style = _drag_surface(tokens, false)});
        ui::text_muted(frame, "Nothing to drop on here. Hold a file chip over the Archive tab.", {.wrap = pyco::text::wrap_t::word, .width = ui::grow()});
        ui::end_box(frame);
    }
    else
    {
        _drag_record(frame, demo, "The archive", _drag_well(frame, "Archive", "Files - reached through the tab.", &takes_files));
    }
}

// ---- reference fields -------------------------------------------------------
// The places a drag is let go of in a tool: a small material whose slots are reference fields, a
// name that takes dropped text and an output path that takes a dropped file - with chips beside it
// to carry. The entry owns the assets, as an app does: a field is handed an id and asks what it
// means, so the table below is the whole of what "a texture" is here.

static const char *const MATERIAL_ASSET_FORMAT = "application/x-design-system-asset"; // a uint64_t: the asset's id

struct material_asset_t
{
    uint64_t id;
    const char *name;
    const char *kind; // "Texture" or "Sound": what a slot holds
    const char *glyph;
    const char *path; // the file it stands for
};
static const material_asset_t MATERIAL_ASSETS[] = {
    {1, "brick", "Texture", "file", "/assets/textures/brick.png"},
    {2, "brick normals", "Texture", "file", "/assets/textures/brick_normals.png"},
    {3, "moss", "Texture", "file", "/assets/textures/moss.png"},
    {4, "slate", "Texture", "file", "/assets/textures/slate.png"},
    {10, "impact", "Sound", "player-play", "/assets/sounds/impact.wav"},
    {11, "footstep", "Sound", "player-play", "/assets/sounds/footstep.wav"},
};

static const material_asset_t *_material_asset(uint64_t id)
{
    for (uint32_t index = 0; index < PYCO_COUNT_OF(MATERIAL_ASSETS); index++)
    {
        if (MATERIAL_ASSETS[index].id == id)
        {
            return &MATERIAL_ASSETS[index];
        }
    }
    return nullptr;
}

// `user_data` is the kind the slot holds: the three callbacks are one app's view of its assets.
static bool _material_describe(void *user_data, uint64_t value, ui::reference_t *out)
{
    const material_asset_t *asset = _material_asset(value);
    out->detail = asset ? asset->kind : (const char *)user_data;
    if (!asset)
    {
        return false;
    }
    out->name = asset->name;
    out->figures = &ui::builtin_icons();
    ui::icon_index(ui::builtin_icons(), asset->glyph, &out->icon);
    return true;
}

// The index-th asset of a kind whose name holds what was typed; 0 past the last.
static uint64_t _material_match(const char *kind, const char *filter, uint32_t wanted, uint32_t *count)
{
    uint32_t found = 0;
    uint64_t at = 0;
    for (uint32_t index = 0; index < PYCO_COUNT_OF(MATERIAL_ASSETS); index++)
    {
        const material_asset_t &asset = MATERIAL_ASSETS[index];
        if (strcmp(asset.kind, kind) != 0 || (filter && filter[0] && !strstr(asset.name, filter)))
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

static uint32_t _material_count(void *user_data, const char *filter)
{
    uint32_t count = 0;
    _material_match((const char *)user_data, filter, 0, &count);
    return count;
}

static uint64_t _material_candidate(void *user_data, const char *filter, uint32_t index) { return _material_match((const char *)user_data, filter, index, nullptr); }

// What a drag's bytes are, to a slot: an asset of the kind it holds, or nothing. A lookup - it is
// asked on every frame a drag offering the format is in flight, and again at the drop.
static bool _material_resolve(void *user_data, const char *format, const void *data, size_t size, uint64_t *value)
{
    uint64_t id = 0;
    if (!ui::format_matches(MATERIAL_ASSET_FORMAT, format) || size != sizeof(id))
    {
        return false;
    }
    memcpy(&id, data, sizeof(id));
    const material_asset_t *asset = _material_asset(id);
    if (!asset || strcmp(asset->kind, (const char *)user_data) != 0)
    {
        return false;
    }
    *value = id;
    return true;
}

// An asset as something to pick up: its id in the entry's own format, for a slot, and the file it
// stands for as text/uri-list, for anything that takes a file. Asked once, when a drag begins.
static bool _material_chip_provide(void *user_data, const char *mime_type, allocator_t *allocator, void **data, size_t *size)
{
    const material_asset_t *asset = (const material_asset_t *)user_data;
    if (strcmp(mime_type, MATERIAL_ASSET_FORMAT) == 0)
    {
        *size = sizeof(asset->id);
        *data = allocate(allocator, *size, alignof(uint64_t));
        memcpy(*data, &asset->id, *size);
        return true;
    }
    return strcmp(mime_type, application::FORMAT_FILES) == 0 && filesystem::uri_list_from_paths(allocator, &asset->path, 1, data, size) && *data;
}

static void _material_chip(ui::builder_t frame, const material_asset_t *asset, const char *label, const char *sentence)
{
    static const char *const asset_formats[] = {MATERIAL_ASSET_FORMAT, application::FORMAT_FILES};
    const ui::theme_t &tokens = ui::theme(frame);
    uint32_t glyph = 0;
    ui::icon_index(ui::builtin_icons(), asset ? asset->glyph : "pencil", &glyph);
    application::clipboard_flavor_t words = {application::FORMAT_TEXT, sentence, sentence ? strlen(sentence) : 0};
    ui::drag_source_t source = {};
    if (asset)
    {
        source.formats = asset_formats;
        source.format_count = PYCO_COUNT_OF(asset_formats);
        source.provide = _material_chip_provide;
        source.user_data = (void *)asset; // a constant of the program: it is there when the provider is asked, in the next frame's input
        source.operations = application::DROP_COPY | application::DROP_LINK;
    }
    else
    {
        source.flavors = &words;
        source.flavor_count = 1;
    }
    source.image.figures = &ui::builtin_icons();
    source.image.icon = glyph;
    source.image.label = label;
    ui::begin_item(frame, {.id = label, .direction = ui::direction_t::row, .gap = ui::points(6.0f), .padding = ui::edges(10.0f, 6.0f), .align_y = ui::alignment_t::center, .style = _drag_surface(tokens, false)},
                   {.drag_source = &source});
    ui::icon(frame, ui::builtin_icons(), glyph);
    ui::text(frame, label);
    ui::end_box(frame);
}

// One slot of the material: a caption and the reference field under it, and what happened to it
// written down for the line under the material.
static void _material_slot(ui::builder_t frame, demo_t *demo, const char *caption, const char *kind, uint64_t *value, bool required)
{
    static const char *const formats[] = {MATERIAL_ASSET_FORMAT};
    ui::reference_field_options_t options = {};
    options.describe = _material_describe;
    options.candidate_count = _material_count;
    options.candidate = _material_candidate;
    options.formats = formats;
    options.format_count = 1;
    options.resolve = _material_resolve;
    options.user_data = (void *)kind;
    options.no_clear = required;
    ui::begin_box(frame, {.id = caption, .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f), .align_y = ui::alignment_t::center});
    ui::text_muted(frame, caption, {.width = ui::fixed(90.0f)});
    ui::reference_event_t event = ui::reference_field(frame, "##slot", value, options);
    ui::end_box(frame);
    const material_asset_t *now = _material_asset(*value);
    const char *what = event.dropped ? "was dropped on" : (event.picked ? "was picked for" : (event.cleared ? "was cleared:" : (event.opened ? "asked to open" : (event.located ? "asked where to find" : nullptr))));
    if (what)
    {
        snprintf(demo->material_outcome, sizeof(demo->material_outcome), "%s %s %s.", caption, what, now ? now->name : "nothing");
    }
}

static void _entry_references(ui::builder_t frame, demo_t *demo)
{
    if (!demo->material_seeded)
    {
        demo->material_seeded = true;
        demo->material_albedo = 1;
        demo->material_sound = 10;
        snprintf(demo->material_name, sizeof(demo->material_name), "Brick wall");
        snprintf(demo->material_output, sizeof(demo->material_output), "/renders/brick_wall.png");
    }
    ui::heading(frame, "Things to carry");
    _prose(frame, "Each asset chip carries two things at once: its id, in a format of this entry's own, and the file it stands for, as text/uri-list. A slot takes the id; a path takes the file. The note is text.");
    ui::begin_box(frame, {.id = "chips", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(8.0f), .wrap = true, .align_y = ui::alignment_t::center});
    _material_chip(frame, _material_asset(3), "moss.png", nullptr);
    _material_chip(frame, _material_asset(2), "brick_normals.png", nullptr);
    _material_chip(frame, _material_asset(11), "footstep.wav", nullptr);
    _material_chip(frame, nullptr, "A note", "weathered ");
    ui::end_box(frame);

    ui::heading(frame, "A material");
    _prose(frame, "A slot lights only under what it would hold: carry the sound over a texture slot and nothing happens, since the slot has asked what the bytes are and been told. Letting go links - the image wears a link, and the chip stays where it was. The picture in a slot is its door: press it for a list to search, or Enter with the slot focused. A click on the name asks where the thing is, a double click asks for it to be opened. Albedo must always be set, so it has no clear mark.");
    ui::begin_box(frame, {.id = "material", .width = ui::grow(1.0f, 0.0f, 460.0f), .gap = ui::points(8.0f)}); // grows to its cap: a fit box round grow fields measures them as nothing
    _material_slot(frame, demo, "Albedo", "Texture", &demo->material_albedo, true);
    _material_slot(frame, demo, "Normal map", "Texture", &demo->material_normal, false);
    _material_slot(frame, demo, "Footstep", "Sound", &demo->material_sound, false);
    ui::begin_box(frame, {.id = "name", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f), .align_y = ui::alignment_t::center});
    ui::text_muted(frame, "Name", {.width = ui::fixed(90.0f)});
    if (ui::text_field(frame, "##name", demo->material_name, sizeof(demo->material_name)).changed)
    {
        snprintf(demo->material_outcome, sizeof(demo->material_outcome), "The name is now \"%s\".", demo->material_name);
    }
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "output", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f), .align_y = ui::alignment_t::center});
    ui::text_muted(frame, "Bake to", {.width = ui::fixed(90.0f)});
    if (ui::path_field(frame, "##output", demo->material_output, sizeof(demo->material_output), {.kind = ui::path_field_kind_t::save_file, .extensions = "png"}).committed)
    {
        snprintf(demo->material_outcome, sizeof(demo->material_outcome), "It bakes to %s.", demo->material_output);
    }
    ui::end_box(frame);
    ui::end_box(frame);
    ui::text_muted(frame, demo->material_outcome[0] ? demo->material_outcome : "Nothing has been done to it yet.", {.wrap = pyco::text::wrap_t::word, .width = ui::grow()});
    _prose(frame, "The note lands in the name where it is let go, as a paste would put it - a mark shows where, and the field's frame lights. The output path takes a picture's file whole and lights as a slot does; it takes the note too, as text, at a point. The folder at its end opens the platform's own dialog.");

    ui::heading(frame, "Its states");
    _prose(frame, "What a slot shows for a value the app no longer knows, for a selection whose values differ, and when it may not be changed.");
    static uint64_t gone = 99;
    static uint64_t several = 1;
    static uint64_t fixed_value = 4;
    static uint64_t locked = 3;
    ui::begin_box(frame, {.id = "states", .width = ui::grow(1.0f, 0.0f, 460.0f), .gap = ui::points(8.0f)});
    static const char *const captions[] = {"Missing", "Mixed", "Read-only", "Disabled"};
    uint64_t *const values[] = {&gone, &several, &fixed_value, &locked};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(captions); index++)
    {
        ui::reference_field_options_t options = {};
        options.describe = _material_describe;
        options.candidate_count = _material_count;
        options.candidate = _material_candidate;
        options.user_data = (void *)"Texture";
        options.mixed = index == 1;
        options.read_only = index == 2;
        options.disabled = index == 3;
        ui::begin_box(frame, {.id = captions[index], .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f), .align_y = ui::alignment_t::center});
        ui::text_muted(frame, captions[index], {.width = ui::fixed(90.0f)});
        ui::reference_field(frame, "##state", values[index], options);
        ui::end_box(frame);
    }
    ui::end_box(frame);

    ui::heading(frame, "In less room");
    _prose(frame, "The name is the last thing to give way. Where the two words do not fit together the detail goes first, and it goes whole; only then is the name cut at its end, down to a few letters and its mark. The same value at four widths.");
    static uint64_t narrowed[4] = {2, 2, 2, 2};
    static const float32_t widths[4] = {260.0f, 170.0f, 130.0f, 110.0f}; // the last at the name's floor: narrower than that a field clips what is left, as it clips any value
    ui::begin_box(frame, {.id = "narrowed", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f), .wrap = true, .align_y = ui::alignment_t::center});
    for (uint32_t index = 0; index < PYCO_COUNT_OF(narrowed); index++)
    {
        ui::reference_field_options_t options = {};
        options.describe = _material_describe;
        options.candidate_count = _material_count;
        options.candidate = _material_candidate;
        options.user_data = (void *)"Texture";
        options.width = widths[index];
        ui::reference_field(frame, ui::format(frame, "##narrowed %u", index), &narrowed[index], options);
    }
    ui::end_box(frame);
}

// ---- tiles ------------------------------------------------------------------
// The view an asset browser is made of, over a folder the gallery makes up: pictures of three
// shapes - a thumbnail is fitted into its square, which a folder of squares would never show - two
// folders that take what is dropped on them, and a note with no picture at all.

static const char *const TILE_DEMO_FORMAT = "application/x-design-system-tile"; // uint64_t ids: the tiles carried

static const char *const TILE_DEMO_NAMES[] = {"brick", "moss", "slate", "band", "sash", "dune", "pile", "post", "spire"}; // short on purpose: a name of one line at every size but the smallest

static void _tiles_generate(demo_t *demo, allocator_t *allocator)
{
    static const uint32_t sizes[3][2] = {{96, 96}, {128, 64}, {64, 128}};
    static const float32_t hues[3] = {18.0f, 135.0f, 215.0f};
    for (uint32_t index = 0; index < TILE_DEMO_PICTURES; index++)
    {
        uint32_t shape = index / 3;
        uint32_t width = sizes[shape][0];
        uint32_t height = sizes[shape][1];
        shapes::surface_t *surface = &demo->tile_pictures[index];
        if (!shapes::surface_init(surface, allocator, width, height))
        {
            continue;
        }
        color_t light = color_from_hsv(hues[index % 3], 0.35f, 0.92f);
        color_t dark = color_from_hsv(hues[index % 3] + 20.0f, 0.70f, 0.45f);
        for (uint32_t row = 0; row < height; row++)
        {
            for (uint32_t column = 0; column < width; column++)
            {
                // bands across the longer side, so the shape of the picture is in the picture
                uint32_t along = shape == 2 ? row : column;
                float32_t down = (float32_t)(shape == 2 ? column : row) / (float32_t)(shape == 2 ? width : height);
                bool band = (along / 16) % 2 == 0;
                color_t color = band ? light : dark;
                uint8_t *pixel = surface->pixels + ((size_t)row * width + column) * 4;
                pixel[0] = (uint8_t)(clamp(color.r * (1.0f - 0.25f * down), 0.0f, 1.0f) * 255.0f + 0.5f);
                pixel[1] = (uint8_t)(clamp(color.g * (1.0f - 0.25f * down), 0.0f, 1.0f) * 255.0f + 0.5f);
                pixel[2] = (uint8_t)(clamp(color.b * (1.0f - 0.25f * down), 0.0f, 1.0f) * 255.0f + 0.5f);
                pixel[3] = 255;
            }
        }
#if !defined(PYCO_NO_GRAPHICS)
        if (!demo->levels_software && graphics::is_valid(demo->levels_gpu))
        {
            demo->tile_textures[index] = graphics::make_texture(demo->levels_gpu, {.width = width, .height = height, .data = surface->pixels, .data_size = width * height * 4, .label = "gallery tile"});
        }
#endif
    }
    // the folder: two folders first, then the pictures by name, then a note
    uint64_t next_id = 1;
    static const char *const folders[] = {"archive", "used"};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(folders); index++)
    {
        tile_demo_item_t *folder = &demo->tile_items[demo->tile_count++];
        *folder = {.id = next_id++, .folder = true};
        snprintf(folder->name, sizeof(folder->name), "%s", folders[index]);
    }
    for (uint32_t index = 0; index < 27; index++)
    {
        tile_demo_item_t *item = &demo->tile_items[demo->tile_count++];
        *item = {.id = next_id++, .picture = index % TILE_DEMO_PICTURES};
        snprintf(item->name, sizeof(item->name), index < TILE_DEMO_PICTURES ? "%s.png" : "%s_%u.png", TILE_DEMO_NAMES[index % TILE_DEMO_PICTURES], index / TILE_DEMO_PICTURES + 1);
    }
    tile_demo_item_t *note = &demo->tile_items[demo->tile_count++];
    *note = {.id = next_id++, .note = true};
    snprintf(note->name, sizeof(note->name), "a note about every one of these.txt");
    demo->tile_size = 80.0f;
    demo->tile_details = true;
    demo->tile_zoom = true;
    demo->tile_several = true;
    demo->tile_marquee = true;
    demo->tile_type_ahead = true;
    demo->tile_drag = true;
    demo->tile_drops = true;
}

static tile_demo_item_t *_tile_demo_item(demo_t *demo, uint64_t id)
{
    for (uint32_t index = 0; index < demo->tile_count; index++)
    {
        if (demo->tile_items[index].id == id)
        {
            return &demo->tile_items[index];
        }
    }
    return nullptr;
}

// What a tile shows: pulled inside the solve, for the tiles on screen. `user_data` is the gallery's
// own state, which is there for as long as the window is.
static void _tile_demo_pull(void *user_data, uint32_t index, uint64_t id, ui::tile_t *out)
{
    PYCO_UNUSED(index); // the tile is found by its id; its place is the view's
    demo_t *demo = (demo_t *)user_data;
    const tile_demo_item_t *item = _tile_demo_item(demo, id);
    if (!item)
    {
        return;
    }
    out->label = item->name;
    out->figures = &ui::builtin_icons();
    ui::icon_index(ui::builtin_icons(), item->folder ? "folder" : "file", &out->icon);
    out->no_drop = !item->folder; // a picture takes no picture
    if (item->folder)
    {
        // from the frame's temporary memory: there until the frame has been drawn
        out->detail = item->held ? string_format(allocator_temporary(), item->held == 1 ? "%u tile" : "%u tiles", item->held) : "empty";
        out->badge = item->held ? string_format(allocator_temporary(), "%u", item->held) : nullptr;
        return;
    }
    if (item->note)
    {
        out->detail = "Text";
        out->dimmed = true;
        return;
    }
    static const char *const shapes_said[] = {"96 x 96", "128 x 64", "64 x 128"};
    out->detail = shapes_said[item->picture / 3];
    out->picture = ui::image(&demo->tile_pictures[item->picture]);
#if !defined(PYCO_NO_GRAPHICS)
    if (!demo->levels_software)
    {
        out->picture = ui::image(demo->tile_textures[item->picture]);
    }
#endif
}

static const char *_tile_demo_label(void *user_data, uint32_t index, uint64_t id)
{
    PYCO_UNUSED(index);
    const tile_demo_item_t *item = _tile_demo_item((demo_t *)user_data, id);
    return item ? item->name : "";
}

static bool _tile_demo_provide(void *user_data, const uint64_t *ids, uint32_t count, const char *mime_type, allocator_t *allocator, void **data, size_t *size)
{
    PYCO_UNUSED(user_data); // the ids are the whole of what is carried
    if (strcmp(mime_type, TILE_DEMO_FORMAT) != 0 || count == 0)
    {
        return false;
    }
    *size = (size_t)count * sizeof(uint64_t);
    *data = allocate(allocator, *size, alignof(uint64_t));
    memcpy(*data, ids, *size);
    return true;
}

static void _entry_tiles(ui::builder_t frame, demo_t *demo)
{
    // A drop the last frame reported is carried out here, before anything is declared: the view was
    // in the middle of drawing the very tiles it takes away.
    if (demo->tile_moved_count)
    {
        tile_demo_item_t *folder = _tile_demo_item(demo, demo->tile_moved_into);
        for (uint32_t index = 0; folder && index < demo->tile_moved_count; index++)
        {
            tile_demo_item_t *moved = _tile_demo_item(demo, demo->tile_moved[index]);
            if (!moved || moved == folder)
            {
                continue;
            }
            folder->held += moved->folder ? moved->held + 1 : 1;
            uint32_t place = (uint32_t)(moved - demo->tile_items);
            memmove(moved, moved + 1, sizeof(tile_demo_item_t) * (demo->tile_count - place - 1));
            demo->tile_count--;
            folder = _tile_demo_item(demo, demo->tile_moved_into); // the array closed up under it
        }
        demo->tile_moved_count = 0;
        ui::tile_view_deselect_all(&demo->tiles); // what was selected went into the folder
    }

    ui::heading(frame, "A folder as tiles");
    _prose(frame, "A wrapping grid of pictures with their names, virtualised: the ids are the caller's array in display order and what a tile shows is pulled for the tiles on screen. A thumbnail is fitted into its square with its aspect kept - the pictures here are square, wide and tall for that reason - and a name runs to two lines and then an ellipsis. A press selects; Command or Control toggles and Shift takes a range; a drag from the ground between the tiles draws a rectangle that selects what it crosses and scrolls the view at its edges. F2 renames in place, letters jump by name, and the arrows walk the grid.");
    ui::begin_box(frame, {.id = "tile options", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(14.0f), .align_y = ui::alignment_t::center, .wrap = true});
    ui::toggle(frame, "Details", &demo->tile_details);
    ui::toggle(frame, "Zoom", &demo->tile_zoom);
    ui::toggle(frame, "Several", &demo->tile_several);
    ui::toggle(frame, "Marquee", &demo->tile_marquee);
    ui::toggle(frame, "Type-ahead", &demo->tile_type_ahead);
    ui::toggle(frame, "Drag", &demo->tile_drag);
    ui::toggle(frame, "Folders take drops", &demo->tile_drops);
    ui::toggle(frame, "Hand", &demo->tile_hand);
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "tile tools", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f), .align_y = ui::alignment_t::center, .wrap = true});
    ui::text_muted(frame, "Size");
    ui::slider(frame, "##tile size", &demo->tile_size, {.minimum = (float64_t)ui::TILE_SIZE_MINIMUM, .maximum = (float64_t)ui::TILE_SIZE_MAXIMUM, .step = 1.0, .width = 180.0f, .show_value = true});
    if (ui::button(frame, "Reveal the last") && demo->tile_count)
    {
        ui::tile_view_reveal(&demo->tiles, demo->tile_items[demo->tile_count - 1].id);
    }
    if (ui::button(frame, "Rename the cursor's", {.disabled = demo->tiles.active == 0}))
    {
        const tile_demo_item_t *item = _tile_demo_item(demo, demo->tiles.active);
        if (item)
        {
            ui::tile_view_rename(&demo->tiles, item->id, item->name);
        }
    }
    ui::end_box(frame);

    static const char *const formats[] = {TILE_DEMO_FORMAT};
    static const ui::drop_target_t takes = {formats, 1, application::DROP_MOVE | application::DROP_COPY};
    uint64_t ids[TILE_DEMO_CAPACITY]; // on the stack on purpose: the view copies the ids at the call
    for (uint32_t index = 0; index < demo->tile_count; index++)
    {
        ids[index] = demo->tile_items[index].id;
    }
    ui::tile_view_options_t options = {};
    options.tile = _tile_demo_pull;
    options.label = demo->tile_type_ahead ? _tile_demo_label : nullptr;
    options.user_data = demo;
    options.tile_size = demo->tile_size;
    options.details = demo->tile_details;
    options.zoom = demo->tile_zoom;
    options.multiple_selection = demo->tile_several;
    options.marquee = demo->tile_marquee;
    if (demo->tile_drag)
    {
        options.drag_formats = formats;
        options.drag_format_count = 1;
        options.drag_provide = _tile_demo_provide;
        options.drag_operations = application::DROP_MOVE | application::DROP_COPY;
    }
    options.drop_target = demo->tile_drops ? &takes : nullptr;
    options.height = 400.0f;
    options.tile_cursor = demo->tile_hand ? application::cursor_t::pointer : application::cursor_t::arrow;
    ui::begin_box(frame, {.id = "tile well", .width = ui::grow(), .style = {.fill = ui::solid(ui::theme(frame).surface), .border = ui::solid(ui::theme(frame).border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(ui::theme(frame).corner_radius)}, .overflow = ui::overflow_t::clip});
    ui::tile_view_event_t event = ui::tile_view(frame, &demo->tiles, ids, demo->tile_count, options);
    ui::end_box(frame);

    if (event.tile_size > 0.0f)
    {
        demo->tile_size = event.tile_size; // the zoom's answer is the caller's number to keep
    }
    const tile_demo_item_t *activated = _tile_demo_item(demo, event.activated);
    tile_demo_item_t *renamed = _tile_demo_item(demo, event.renamed);
    if (activated)
    {
        snprintf(demo->tile_outcome, sizeof(demo->tile_outcome), "Activated %s: a double click, or Enter.", activated->name);
    }
    if (renamed && demo->tiles.rename_text[0])
    {
        snprintf(renamed->name, sizeof(renamed->name), "%s", demo->tiles.rename_text);
        snprintf(demo->tile_outcome, sizeof(demo->tile_outcome), "Renamed to %s.", renamed->name);
    }
    if (event.context_requested)
    {
        demo->tile_menu = event.context_tile;
        ui::open_popup_anchored(frame, "tile menu", event.context_element);
    }
    if (event.dropped)
    {
        const tile_demo_item_t *onto = _tile_demo_item(demo, event.dropped_on);
        uint32_t count = (uint32_t)(event.drop.size / sizeof(uint64_t));
        bool copy = event.drop.operation == application::DROP_COPY;
        if (onto && !copy && count <= TILE_DEMO_CAPACITY)
        {
            // into the folder, at the top of the next frame; the bytes are the drag's own and are read now
            memcpy(demo->tile_moved, event.drop.data, (size_t)count * sizeof(uint64_t));
            demo->tile_moved_count = count;
            demo->tile_moved_into = onto->id;
        }
        snprintf(demo->tile_outcome, sizeof(demo->tile_outcome), "%u dropped on %s as a %s%s", count, onto ? onto->name : "the ground between the tiles", copy ? "copy" : "move",
                 onto ? (copy ? ": this folder only takes a move." : ".") : ": they are in this folder already.");
    }
    if (ui::begin_popup(frame, "tile menu"))
    {
        const tile_demo_item_t *about = _tile_demo_item(demo, demo->tile_menu);
        if (about && ui::menu_item(frame, "Rename", "F2"))
        {
            ui::tile_view_rename(&demo->tiles, about->id, about->name);
        }
        if (!about && ui::menu_item(frame, "Select all"))
        {
            for (uint32_t index = 0; index < demo->tile_count; index++)
            {
                ui::tile_view_select(&demo->tiles, demo->tile_items[index].id, true);
            }
        }
        ui::end_popup(frame);
    }
    ui::begin_box(frame, {.id = "tile said", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(16.0f), .wrap = true});
    ui::text_muted(frame, ui::format(frame, "%u tiles, %u selected, size %.0f", demo->tile_count, demo->tiles.selected.length, (float64_t)demo->tile_size));
    ui::text_muted(frame, demo->tile_outcome[0] ? demo->tile_outcome : "Nothing has happened yet.");
    ui::end_box(frame);
    _prose(frame, "Drag a selection onto a folder and it goes in - the folder counts what it holds - while a tile among those dragged never offers itself, so one let go on itself is let go on the ground, in the folder it is already in. Hold the copy key, Option or Control, and the image wears a plus. A right click selects first and asks for a menu: on a tile, or on the ground. The view's own element and every tile's are an app's to ask for (`tile_view_id`), which is how a menu is anchored and how a folder just opened is shown from its top.");
}

static void _entry_waveform(ui::builder_t frame, demo_t *demo)
{
    ui::heading(frame, "A sound, drawn per pixel column");
    _prose(frame, "Decoded samples the app owns, drawn for the cost of the columns and never of the samples: each column is the extremes of what it covers with their RMS inside them, read from a pyramid built once per sound - and once a column covers fewer than two samples, the samples themselves, a line through them. Control or Command with the wheel zooms about the pointer, and so does a pinch; a sideways swipe, Shift with the wheel and the bar scroll the sound, while the wheel alone goes on to the page; Space with a drag, or the middle button, pans. A drag selects whole frames, Shift extends the nearer end, Escape puts back what a drag found, a double click shows the whole sound, and a click moves the playhead.");
    ui::begin_box(frame, {.id = "waveform_tools", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center, .wrap = true});
    if (ui::button(frame, demo->waveform_playing ? "Pause" : "Play", {.kind = ui::button_kind_t::primary}))
    {
        demo->waveform_playing = !demo->waveform_playing;
    }
    if (ui::button(frame, "Whole sound"))
    {
        demo->waveform.view_start = 0.0;
        demo->waveform.view_seconds = 0.0;
    }
    if (ui::button(frame, "Zoom to selection", {.disabled = !demo->waveform.has_selection}))
    {
        ui::waveform_zoom_to_selection(&demo->waveform);
    }
    ui::toggle(frame, "Mixed", &demo->waveform_mixed);
    ui::toggle(frame, "Decibels", &demo->waveform_decibels);
    ui::toggle(frame, "RMS", &demo->waveform_rms);
    ui::end_box(frame);

    // the player's half, the app's: the playhead moves by the frame's clock and loops, and the
    // window follows it a page at a time while it plays
    float64_t duration = (float64_t)WAVEFORM_DEMO_FRAMES / (float64_t)WAVEFORM_DEMO_RATE;
    if (demo->waveform_playing)
    {
        ui::request_frame(frame); // the playhead is the frame's clock, which moves only where a frame is asked for
        demo->waveform.playhead += (float64_t)ui::delta(frame);
        if (demo->waveform.playhead >= duration)
        {
            demo->waveform.playhead = fmod(demo->waveform.playhead, duration);
        }
    }
    demo->waveform.follow = demo->waveform_playing;
    ui::waveform_options_t options = {};
    options.samples = demo->waveform_sound;
    options.frame_count = demo->waveform_sound ? WAVEFORM_DEMO_FRAMES : 0;
    options.channels = 2;
    options.sample_rate = WAVEFORM_DEMO_RATE;
    options.mixed = demo->waveform_mixed;
    options.decibels = demo->waveform_decibels;
    options.no_rms = !demo->waveform_rms;
    options.show_playhead = true;
    options.interactions = ui::WAVEFORM_INTERACTIVE;
    options.box = {.id = "waveform", .width = ui::grow(), .height = ui::fixed(260.0f)};
    ui::waveform_event_t event = ui::waveform_view(frame, &demo->waveform, options);
    if (event.clicked)
    {
        demo->waveform.playhead = event.time;
    }

    // what the view reports: the second under the pointer, the window, the selection, the playhead
    ui::begin_box(frame, {.id = "waveform_status", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(12.0f), .align_y = ui::alignment_t::center, .wrap = true});
    char text[96];
    char first[32];
    char second[32];
    if (event.pointer_valid)
    {
        _seconds_text(first, sizeof(first), event.time);
        snprintf(text, sizeof(text), "at %s", first);
    }
    else
    {
        snprintf(text, sizeof(text), "the pointer is not over the sound");
    }
    ui::text_muted(frame, text);
    _seconds_text(first, sizeof(first), demo->waveform.view_start);
    _seconds_text(second, sizeof(second), demo->waveform.view_start + demo->waveform.view_seconds);
    snprintf(text, sizeof(text), "showing %s to %s", first, second);
    ui::text_muted(frame, text);
    if (demo->waveform.has_selection)
    {
        _seconds_text(first, sizeof(first), demo->waveform.selection_start);
        snprintf(text, sizeof(text), "selection from %s, %.3f s", first, demo->waveform.selection_end - demo->waveform.selection_start);
    }
    else
    {
        snprintf(text, sizeof(text), "no selection");
    }
    ui::text_muted(frame, text);
    _seconds_text(first, sizeof(first), demo->waveform.playhead);
    snprintf(text, sizeof(text), "playhead %s", first);
    ui::text_muted(frame, text);
    ui::end_box(frame);
}

// ---- the Gradients entry --------------------------------------------------
//
// A run of stops edited over the ramp the renderer draws. The entry is written the way an app would
// use the pool: a handful of named gradients registered from code when the gallery starts, a preset
// dropdown that copies one into the editor, and Save, which registers the edited run under its name
// again - in place, so the box painted from that name beside the editor changes with no call of its
// own, which is the whole point of a paint holding the pool's pointer.
static const char *const GRADIENT_PRESETS[] = {"sunset", "ocean", "neon", "fade"};
// The five states, as a **table beside the names** and never a cast from the loop index:
// control_state_t begins with `automatic = 0`, so `(control_state_t)index` labels every panel one
// state off. The Curves entry keeps the same pair for the same reason.
static const ui::control_state_t GRADIENT_STATES[] = {ui::control_state_t::normal, ui::control_state_t::hovered, ui::control_state_t::active,
                                                      ui::control_state_t::focused, ui::control_state_t::disabled};
static const char *GRADIENT_STATE_NAMES[] = {"normal", "hovered", "active", "focused", "disabled"};

// The presets the entry registers: stops a person would reach for, one per space and spread worth
// seeing, so a preset change is also a change of the two dropdowns under the editor.
static gradient_t _gradient_preset(uint32_t preset)
{
    gradient_t run = {};
    switch (preset)
    {
    case 0:
    {
        gradient_add_stop(&run, {0.0f, {0.99f, 0.84f, 0.38f, 1.0f}, 0.0f});
        gradient_add_stop(&run, {0.35f, {0.96f, 0.45f, 0.26f, 1.0f}, 0.0f});
        gradient_add_stop(&run, {0.7f, {0.62f, 0.18f, 0.45f, 1.0f}, 0.4f});
        gradient_add_stop(&run, {1.0f, {0.14f, 0.1f, 0.32f, 1.0f}, 0.0f});
        run.space = color_space_t::oklab;
        break;
    }
    case 1:
    {
        gradient_add_stop(&run, {0.0f, {0.02f, 0.18f, 0.35f, 1.0f}, 0.0f});
        gradient_add_stop(&run, {0.55f, {0.05f, 0.55f, 0.7f, 1.0f}, 0.0f});
        gradient_add_stop(&run, {1.0f, {0.7f, 0.95f, 0.9f, 1.0f}, 0.0f});
        run.space = color_space_t::linear;
        break;
    }
    case 2:
    {
        gradient_add_stop(&run, {0.0f, {1.0f, 0.1f, 0.6f, 1.0f}, 0.0f});
        gradient_add_stop(&run, {0.5f, {0.3f, 0.2f, 1.0f, 1.0f}, 0.0f});
        gradient_add_stop(&run, {1.0f, {0.1f, 0.9f, 0.9f, 1.0f}, 0.0f});
        run.spread = gradient_spread_t::reflect;
        break;
    }
    default:
    {
        gradient_add_stop(&run, {0.0f, {1.0f, 1.0f, 1.0f, 1.0f}, 0.0f});
        gradient_add_stop(&run, {1.0f, {1.0f, 1.0f, 1.0f, 0.0f}, 0.0f});
        break;
    }
    }
    return run;
}

static void _entry_gradients(ui::builder_t frame, demo_t *demo)
{
    ui::context_t owner = ui::context(frame);
    ui::heading(frame, "A run of stops");
    _prose(frame, "Stops with a color and a midpoint each, in a color space and a spread, laid linear, radial or angular over whatever is painted with it. A press on the track under the ramp adds a stop with the color the run already has there and drags it; a stop pulled off the track goes when it is let go; the diamonds beside the selected stop are its midpoints; a double click opens the color picker. The ramp is the renderer's own drawing, so what the editor shows is what a style gets.");
    // Rows that may not fit wrap rather than widening the page, and every column is `grow` inside
    // a `grow` row: a `fit` over a `grow` measures that child at its minimum, which is nothing.
    ui::begin_box(frame, {.id = "row", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(16.0f), .wrap = true});
    ui::begin_box(frame, {.id = "editor", .width = ui::fixed(340.0f), .gap = ui::points(6.0f)});
    ui::gradient_editor(frame, "##run", &demo->gradient_value, {.alpha = true, .geometry = &demo->gradient_geometry});
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "presets", .width = ui::grow(), .gap = ui::points(8.0f)});
    ui::begin_box(frame, {.id = "controls", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center, .wrap = true});
    uint32_t chosen = demo->gradient_preset;
    const gradient_t *named = ui::theme_gradient(owner, GRADIENT_PRESETS[demo->gradient_preset]);
    if (ui::dropdown(frame, "Preset", GRADIENT_PRESETS, PYCO_COUNT_OF(GRADIENT_PRESETS), &chosen, 140.0f) && chosen != demo->gradient_preset)
    {
        demo->gradient_preset = chosen;
        named = ui::theme_gradient(owner, GRADIENT_PRESETS[chosen]);
        if (named)
        {
            demo->gradient_value = *named; // a copy: the editor edits the app's value, not the pool
        }
    }
    // Registering a name again replaces its stops **in place**: the box below paints from the name,
    // holds the pool's pointer and changes with no call of its own.
    if (ui::button(frame, "Save to preset"))
    {
        named = ui::register_gradient(owner, GRADIENT_PRESETS[demo->gradient_preset], demo->gradient_value);
    }
    ui::end_box(frame);
    _prose(frame, "The preset as a style paints it - from its name, laid by the editor's geometry:");
    ui::box(frame, {.id = "painted",
                    .width = ui::fixed(160.0f),
                    .height = ui::fixed(110.0f),
                    .style = {.fill = named ? ui::gradient(named, demo->gradient_geometry) : ui::none(),
                              .border = named ? ui::gradient(named, {gradient_kind_t::angular}) : ui::none(),
                              .border_width = ui::points(4.0f),
                              .corner_radius = ui::corners(12.0f)}});
    ui::end_box(frame);
    ui::end_box(frame);

    ui::heading(frame, "Every state, and the field");
    _prose(frame, "The compact form is the color field's anatomy: the leading zone is a swatch of the run - laid as the editor in its layer lays it, left to right unless the editor was given a geometry - the zone is the door, and there is no chevron.");
    ui::begin_box(frame, {.id = "states", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(12.0f), .wrap = true});
    for (uint32_t state_index = 0; state_index < PYCO_COUNT_OF(GRADIENT_STATE_NAMES); state_index++)
    {
        ui::begin_box(frame, {.id = "state", .key = state_index + 1, .gap = ui::points(4.0f)});
        ui::text_muted(frame, GRADIENT_STATE_NAMES[state_index]);
        ui::push_forced_state(frame, GRADIENT_STATES[state_index]);
        ui::gradient_editor(frame, "##state", &demo->gradient_states,
                            {.width = 230.0f, .no_settings = true, .disabled = GRADIENT_STATES[state_index] == ui::control_state_t::disabled, .key = state_index + 1});
        ui::pop_forced_state(frame);
        ui::end_box(frame);
    }
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "fields", .width = ui::percent(0.6f), .gap = ui::points(8.0f)});
    // A headless run cannot press a swatch, so --open gradient asks for the same layer once, by the
    // name the field gives it: the field's own id with "editor" one level under it.
    if (demo->stage_open && !demo->staged && strcmp(demo->stage_open, "gradient") == 0)
    {
        demo->staged = true;
        ui::open(frame, ui::child_id(ui::id(frame, "Sky"), "editor"), {.kind = ui::layer_kind_t::popup, .anchor_id = ui::id(frame, "Sky"), .placement = {.gap = 4.0f}});
    }
    ui::gradient_field(frame, "Sky", &demo->gradient_field_value, {.editor = {.alpha = true}});
    ui::gradient_field(frame, "Locked", &demo->gradient_field_value, {.read_only = true});
    ui::gradient_field(frame, "Refused", &demo->gradient_field_value, {.invalid = true});
    ui::push_forced_state(frame, ui::control_state_t::disabled);
    ui::gradient_field(frame, "Disabled", &demo->gradient_field_value, {.disabled = true});
    ui::pop_forced_state(frame);
    ui::gradient_field(frame, "No popup", &demo->gradient_field_value, {.no_popup = true});
    ui::end_box(frame);
}

// ---- the Levels entry -----------------------------------------------------
//
// The histogram and the five handles under it, over an image the gallery **generates** from a
// fixed seed: a page that loaded a file would depend on it, and the rule the golden pages follow -
// nothing the machine answers differently tomorrow - costs a gallery nothing to follow as well.
// The channel dropdown and Auto are live; `--histogram-log` starts the switch on, which is how a
// screenshot pictures the logarithmic axis. There is no five-state row: the control is a column of
// fields, a dropdown and handles whose states are each pictured on their own entries, and what is
// the control's own - read-only and disabled - is pictured here.

static const char *const LEVELS_CHANNEL_NAMES[] = {"master", "red", "green", "blue"};
// Which histogram channel each of the four is drawn from: the master's is the luminance, which is
// what an image tool's composite histogram shows.
static const uint32_t LEVELS_BACKDROPS[] = {ui::HISTOGRAM_LUMINANCE, ui::HISTOGRAM_RED, ui::HISTOGRAM_GREEN, ui::HISTOGRAM_BLUE};

// A sky over a field: the top two fifths bright and blue, the rest darker and warmer, with noise
// over both - two humps and three channels that disagree with each other. One corner of the sky is
// the sun's glare, **blown out in blue and in nothing else**, which is what a clipping mark is for:
// it lights on the blue strip alone and the other two show nothing lost at either end. The glare
// is a bounded patch rather than a sky bright enough to clip, because a clipped end bin as tall as
// half the sky would flatten every other bin of a linear view into the baseline.
// What an app does with the report: the three tables, master then channel, baked and read per
// pixel; the result binned again; and the after picture handed to whichever paint draws it. Run
// when the control says `changed` and never otherwise - which is what a real adjustment layer
// would do, since baking and mapping forty thousand pixels is not a thing to do sixty times a
// second for a value that did not move.
static void _levels_apply(demo_t *demo)
{
    if (!demo->levels_before.pixels || !demo->levels_after.pixels)
    {
        return;
    }
    uint8_t tables[3][256];
    for (uint32_t channel = 0; channel < 3; channel++)
    {
        ui::levels_bake(demo->levels, channel, tables[channel]);
    }
    const uint8_t *from = demo->levels_before.pixels;
    uint8_t *to = demo->levels_after.pixels;
    size_t pixel_count = (size_t)demo->levels_before.width * demo->levels_before.height;
    for (size_t pixel = 0; pixel < pixel_count; pixel++)
    {
        to[pixel * 4 + 0] = tables[0][from[pixel * 4 + 0]];
        to[pixel * 4 + 1] = tables[1][from[pixel * 4 + 1]];
        to[pixel * 4 + 2] = tables[2][from[pixel * 4 + 2]];
        to[pixel * 4 + 3] = from[pixel * 4 + 3];
    }
    // Binned again on this thread: the gallery keeps no worker pool, and an app with one hands
    // histogram_add_surface its jobs context and gets the same counts.
    ui::histogram_clear(&demo->levels_result);
    ui::histogram_add_surface(&demo->levels_result, demo->levels_after);
#if !defined(PYCO_NO_GRAPHICS)
    if (!demo->levels_software && graphics::is_valid(demo->levels_gpu))
    {
        // Recorded now, before the frame begins, and submitted by begin_frame: the upload lands
        // before the ui's pass reads the texture.
        graphics::update(demo->levels_gpu, demo->levels_after_texture, to, (uint32_t)(pixel_count * 4));
    }
#endif
}

static void _levels_picture(demo_t *demo, allocator_t *allocator)
{
    allocator_t *owner = allocator ? allocator : allocator_default();
    image_t picture = {};
    picture.width = 240;
    picture.height = 160;
    picture.allocator = owner;
    picture.pixels = allocate_array<uint8_t>(owner, (size_t)picture.width * picture.height * 4);
    if (!picture.pixels)
    {
        return;
    }
    ui::histogram_t *histogram = &demo->histogram;
    random_t noise = {};
    random_seed(&noise, 2402);
    for (uint32_t row = 0; row < picture.height; row++)
    {
        for (uint32_t column = 0; column < picture.width; column++)
        {
            float32_t across = (float32_t)column / (float32_t)(picture.width - 1);
            float32_t down = (float32_t)row / (float32_t)(picture.height - 1);
            bool sky = down < 0.4f;
            float32_t shade = sky ? 0.60f + 0.18f * (1.0f - down / 0.4f) : 0.20f + 0.24f * across;
            shade += random_range(&noise, -0.07f, 0.07f);
            float32_t red = shade * (sky ? 0.80f : 1.08f);
            float32_t green = shade * (sky ? 0.92f : 0.96f);
            float32_t blue = shade * (sky ? 1.14f : 0.64f);
            float32_t sun_x = (float32_t)column - (float32_t)(picture.width - 16);
            float32_t sun_y = (float32_t)row - 10.0f;
            bool glare = sun_x * sun_x + sun_y * sun_y <= 7.0f * 7.0f; // a small sun, not a box
            if (glare)
            {
                red = 0.90f;
                green = 0.95f;
                blue = 1.0f;
            }
            uint8_t *pixel = picture.pixels + ((size_t)row * picture.width + column) * 4;
            pixel[0] = (uint8_t)(clamp(red, 0.0f, 1.0f) * 255.0f + 0.5f);
            pixel[1] = (uint8_t)(clamp(green, 0.0f, 1.0f) * 255.0f + 0.5f);
            pixel[2] = (uint8_t)(clamp(blue, 0.0f, 1.0f) * 255.0f + 0.5f);
            pixel[3] = 255;
        }
    }
    // One pass on this thread: the gallery keeps no worker pool, and with one `histogram_add_image`
    // is the same call handed a `jobs::context_t`, split by rows and merged under a lock.
    if (ui::histogram_init(histogram, owner, 256, ui::HISTOGRAM_IMAGE_CHANNELS))
    {
        ui::histogram_add_image(histogram, picture);
    }
    // Kept as the before picture, with an after one the same size that the report is applied to.
    if (shapes::surface_init(&demo->levels_before, owner, picture.width, picture.height) &&
        shapes::surface_init(&demo->levels_after, owner, picture.width, picture.height) &&
        ui::histogram_init(&demo->levels_result, owner, 256, ui::HISTOGRAM_IMAGE_CHANNELS))
    {
        memcpy(demo->levels_before.pixels, picture.pixels, (size_t)picture.width * picture.height * 4);
#if !defined(PYCO_NO_GRAPHICS)
        if (!demo->levels_software && graphics::is_valid(demo->levels_gpu))
        {
            uint32_t bytes = picture.width * picture.height * 4;
            demo->levels_before_texture = graphics::make_texture(demo->levels_gpu, {.width = picture.width, .height = picture.height, .data = picture.pixels, .data_size = bytes, .label = "levels before"});
            demo->levels_after_texture = graphics::make_texture(demo->levels_gpu, {.width = picture.width, .height = picture.height, .data = picture.pixels, .data_size = bytes, .label = "levels after"});
        }
#endif
        _levels_apply(demo);
    }
    image_free(&picture);
}

// A picture of the levels' source or result, drawn with whichever paint this backend reads.
static void _levels_image(ui::builder_t frame, demo_t *demo, bool after, float32_t width, float32_t height)
{
    ui::paint_t paint = ui::image(after ? &demo->levels_after : &demo->levels_before);
#if !defined(PYCO_NO_GRAPHICS)
    if (!demo->levels_software)
    {
        paint = ui::image(after ? demo->levels_after_texture : demo->levels_before_texture);
    }
#endif
    ui::box(frame, {.id = after ? "after" : "before", .width = ui::fixed(width), .height = ui::fixed(height), .style = {.fill = paint}});
}

// The five states, as a **table beside the names** and never a cast from the loop index:
// control_state_t begins with `automatic = 0`, and a cast labels every panel one state off.
static const ui::control_state_t LEVELS_STATES[] = {ui::control_state_t::normal, ui::control_state_t::hovered, ui::control_state_t::active,
                                                    ui::control_state_t::focused, ui::control_state_t::disabled};
static const char *LEVELS_STATE_NAMES[] = {"normal", "hovered", "active", "focused", "disabled"};

static void _entry_levels(ui::builder_t frame, demo_t *demo)
{
    ui::heading(frame, "The histogram, and five handles under it");
    // A paragraph asks to wrap: a text leaf's default is `fit`, the unwrapped width, and a line as
    // wide as its text makes the whole page scroll sideways.
    _prose(frame, "Where an image's values are, per channel, from one pass over its pixels - split across the workers when an app has them - and under it the control every image tool has: input black, gamma and white, output black and white. The control reports a mapping and never applies one: levels_bake turns the five numbers into the table an adjustment reads, the master first and then the channel's own.");

    ui::begin_box(frame, {.id = "row", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(20.0f)});
    ui::begin_box(frame, {.id = "control", .width = ui::fixed(300.0f), .gap = ui::points(8.0f)});
    ui::toggle(frame, "Logarithmic", &demo->histogram_logarithmic);
    ui::levels_event_t event = ui::levels(frame, "##levels", &demo->levels, {.logarithmic = demo->histogram_logarithmic, .histogram = &demo->histogram});
    demo->levels_showing = event.channel;
    if (event.changed)
    {
        _levels_apply(demo);
    }
    // What an app does with the report: bake the table for the channel and read it. The master's
    // table is the master alone; a channel's is the master and then that channel's own.
    uint32_t showing = (uint32_t)event.channel;
    uint8_t table[256] = {};
    ui::levels_bake(demo->levels, showing == 0 ? 3 : showing - 1, table);
    char said[128];
    snprintf(said, sizeof(said), "showing the %s: its table takes 64, 128 and 192 to %u, %u and %u", LEVELS_CHANNEL_NAMES[showing % 4], table[64], table[128], table[192]);
    _prose(frame, said); // wraps inside the control's column rather than running under the views beside it
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "views", .width = ui::grow(), .gap = ui::points(4.0f)});
    _prose(frame, "luminance, with the bin under the pointer read out");
    ui::histogram_view(frame, &demo->histogram, {.height = 76.0f, .channels = ui::HISTOGRAM_LUMINANCE, .logarithmic = demo->histogram_logarithmic, .readout = true, .key = 1});
    _prose(frame, "red, green and blue overlaid, so where they cross reads as a mix");
    ui::histogram_view(frame, &demo->histogram, {.height = 76.0f, .channels = ui::HISTOGRAM_RGB, .logarithmic = demo->histogram_logarithmic, .readout = true, .key = 2});
    _prose(frame, "each channel alone, with the clipping marks on");
    ui::begin_box(frame, {.id = "channels", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(6.0f)});
    ui::histogram_view(frame, &demo->histogram, {.height = 56.0f, .channels = ui::HISTOGRAM_RED, .logarithmic = demo->histogram_logarithmic, .clipping = true, .key = 3});
    ui::histogram_view(frame, &demo->histogram, {.height = 56.0f, .channels = ui::HISTOGRAM_GREEN, .logarithmic = demo->histogram_logarithmic, .clipping = true, .key = 4});
    ui::histogram_view(frame, &demo->histogram, {.height = 56.0f, .channels = ui::HISTOGRAM_BLUE, .logarithmic = demo->histogram_logarithmic, .clipping = true, .key = 5});
    ui::end_box(frame);
    ui::end_box(frame);
    ui::end_box(frame);

    ui::heading(frame, "What the app made of it");
    _prose(frame, "The control never applies anything: it reports five numbers per channel and the app decides what they mean. This entry does what an adjustment layer would - bakes the three tables, maps every pixel through them and bins the result again - whenever the control says changed. The histogram above the handles stays the source's on purpose: it is where the pixels are, which is what the handles are placed against. The one below is the picture after.");
    ui::begin_box(frame, {.id = "preview", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(20.0f), .wrap = true});
    ui::begin_box(frame, {.id = "pictures", .gap = ui::points(4.0f)});
    ui::begin_box(frame, {.id = "labels", .direction = ui::direction_t::row, .gap = ui::points(8.0f)});
    ui::text_muted(frame, "before", {.width = ui::fixed(240.0f)});
    ui::text_muted(frame, "after", {.width = ui::fixed(240.0f)});
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "images", .direction = ui::direction_t::row, .gap = ui::points(8.0f)});
    _levels_image(frame, demo, false, 240.0f, 160.0f);
    _levels_image(frame, demo, true, 240.0f, 160.0f);
    ui::end_box(frame);
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "result", .width = ui::grow(1.0f, 260.0f), .gap = ui::points(4.0f)}); // a floor, so a narrow page puts it under the pictures
    // Luminance, like the source's above the handles, so the two compare like for like - and a
    // stretch leaves regular gaps in each channel it spreads (the comb every image tool shows as
    // lost tonal steps), which the weighted sum of three mostly fills.
    _prose(frame, "after, binned again: its luminance");
    ui::histogram_view(frame, &demo->levels_result, {.height = 160.0f, .channels = ui::HISTOGRAM_LUMINANCE, .logarithmic = demo->histogram_logarithmic, .clipping = true, .readout = true, .key = 6});
    ui::end_box(frame);
    ui::end_box(frame);

    ui::heading(frame, "Photoshop's Curves, and the treatments");
    _prose(frame, "A curve editor with square, lock_ends and the histogram behind its grid, drawn through the one ribbon function the view uses - so the backdrop follows whichever channel the control above is showing, and Curves needs no code of its own.");
    ui::begin_box(frame, {.id = "curves", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(20.0f), .wrap = true});
    ui::curve_editor(frame, "##backdrop", &demo->curve_backdrop,
                     {.width = 210.0f,
                      .height = 210.0f,
                      .square = true,
                      .lock_ends = true,
                      .no_handles = true,
                      .interactions = ui::CURVE_INTERACTIVE,
                      .backdrop = &demo->histogram,
                      .backdrop_channel = LEVELS_BACKDROPS[(uint32_t)demo->levels_showing % 4],
                      .backdrop_logarithmic = demo->histogram_logarithmic});
    ui::begin_box(frame, {.id = "locked", .width = ui::fixed(240.0f), .gap = ui::points(6.0f)});
    ui::text_muted(frame, "read-only");
    ui::levels(frame, "##read_only", &demo->levels_locked, {.no_output = true, .no_auto = true, .logarithmic = demo->histogram_logarithmic, .histogram = &demo->histogram, .read_only = true});
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "disabled", .width = ui::fixed(240.0f), .gap = ui::points(6.0f)});
    ui::text_muted(frame, "disabled");
    ui::push_forced_state(frame, ui::control_state_t::disabled);
    ui::levels(frame, "##disabled", &demo->levels_locked, {.no_output = true, .no_auto = true, .logarithmic = demo->histogram_logarithmic, .histogram = &demo->histogram, .disabled = true});
    ui::pop_forced_state(frame);
    ui::end_box(frame);
    ui::end_box(frame);

    ui::heading(frame, "Every state");
    _prose(frame, "The handles are what the control draws itself, so they are what its states change: a handle under the pointer, held or focused stands on a wash of the text color over its hit box, and a disabled control dims all of it, the histogram included.");
    ui::begin_box(frame, {.id = "states", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(12.0f), .wrap = true});
    for (uint32_t state_index = 0; state_index < PYCO_COUNT_OF(LEVELS_STATE_NAMES); state_index++)
    {
        ui::begin_box(frame, {.id = "state", .key = state_index + 1, .width = ui::fixed(170.0f), .gap = ui::points(4.0f)});
        ui::text_muted(frame, LEVELS_STATE_NAMES[state_index]);
        ui::push_forced_state(frame, LEVELS_STATES[state_index]);
        ui::levels(frame, "##state", &demo->levels_locked,
                   {.no_output = true, .no_channel = true, .no_auto = true, .logarithmic = demo->histogram_logarithmic, .histogram = &demo->histogram, .key = state_index + 1});
        ui::pop_forced_state(frame);
        ui::end_box(frame);
    }
    ui::end_box(frame);
}

// ---- the Game entry -------------------------------------------------------
//
// The second component family, `ui::game`, which is written on the public core exactly the way an
// app would write it - the check that the public core is enough for a family. Unskinned it draws from
// a **flat default** built out of the tool tokens, which is why every preset in the picker changes
// it and why it needs no asset at all; `--sheet <path>` hands it a sprite sheet document and the
// same screen comes out in the artist's art with not a line of this entry changed.
//
// The skin below is what an app writes: one `set_style` per name, every image a sprite out of the
// registered sheet, and a state the skin says nothing about left to the merge. Only the names the
// sheet actually has are set, so a sheet with half of them skins half the family and the rest
// falls through - which is the behaviour, not a concession.

struct game_skin_entry_t
{
    const char *style;  // the family's name
    const char *sprite; // ... and the sprite it is drawn from, if the sheet has one
    // **A quarter turn, for the art that is drawn across the grain.** The pack's bar sprites are
    // vertical capsules - straight sides, an arc at each end - and a nine-slice can only stretch
    // an edge that is uniform along the stretched axis, so used sideways unturned they smear the
    // arc across the whole width whatever their insets are.
    bool quarter_turn;
};

static const game_skin_entry_t GAME_SKIN[] = {
    {"game.panel", "panel_brown"},
    {"game.panel.inset", "panel_brown_dark"},
    {"game.button", "button_brown"},
    {"game.button.primary", "button_red"},
    {"game.toggle", "checkbox_brown_empty"},
    {"game.toggle.checked", "checkbox_brown_checked"},
    {"game.slider.track", "progress_blue_border", true},
    {"game.slider.fill", "progress_blue", true},
    {"game.slider.handle", "checkbox_brown_empty"},
    {"game.progress.track", "progress_blue_border", true},
    {"game.progress.fill", "progress_blue", true},
    {"game.progress.ghost", "progress_red", true},
    {"game.list.row", "button_grey"},
    {"game.list.cursor", "minimap_arrow_b"},
    {"game.tab", "button_grey"},
    {"game.tab.selected", "button_brown"},
    {"game.tooltip", "panel_grey_bolts"},
    {"game.banner", "banner_hanging", false},
    {"game.dialog", "panel_grey_bolts_dark"},
    {"game.slot", "panel_brown_dark"},
};

static void _apply_game_skin(ui::context_t panel, demo_t *demo)
{
    if (!demo->game_skinned)
    {
        return;
    }
    for (uint32_t index = 0; index < PYCO_COUNT_OF(GAME_SKIN); index++)
    {
        const game_skin_entry_t &entry = GAME_SKIN[index];
        if (!ui::sheet_find(demo->game_sheet, entry.sprite))
        {
            continue; // a name this sheet has nothing for falls through to the flat default
        }
        ui::named_style_t style = {};
        char qualified[128];
        snprintf(qualified, sizeof(qualified), "%s/%s", demo->game_sheet.name ? demo->game_sheet.name : "sheet", entry.sprite);
        style.normal.fill = ui::sprite_paint(panel, qualified);
        style.normal.fill.rotation = entry.quarter_turn ? rotation_t::quarter : rotation_t::none;
        if (strcmp(entry.style, "game.panel") == 0 || strcmp(entry.style, "game.button") == 0 || strcmp(entry.style, "game.button.primary") == 0 || strcmp(entry.style, "game.banner") == 0)
        {
            // A skin says its text look on the container and on the faces that carry a label, and
            // `style_t`'s inherited fields take it down from there - which is why `game.text` is
            // left unset: set, it would override the sheets painted in another color.
            style.normal.text = ui::solid({0.26f, 0.17f, 0.09f, 1.0f});
        }
        if (strcmp(entry.style, "game.button") == 0)
        {
            // The adventure pack ships no hover or pressed art, so the states are a **tint** -
            // the case the field-by-field paint merge exists for: the region, the insets and the
            // fits come from `normal` and the variant says only what differs.
            ui::paint_t tint = {};
            tint.kind = ui::paint_kind_t::image;
            tint.color = {0.82f, 0.82f, 0.82f, 1.0f};
            style.active.fill = tint;
            tint.color = {1.0f, 0.95f, 0.72f, 1.0f};
            style.focused.fill = tint;
            tint.color = {1.0f, 1.0f, 1.0f, 0.45f};
            style.disabled.fill = tint;
        }
        if (strcmp(entry.style, "game.slot") == 0)
        {
            // A slot's states are a tint as well, and a carry is read from them: at rest a shade
            // under the art, so that lit - under the pointer, or under a carried thing it would
            // take - is the art as drawn (a tint can only darken); darker where its thing is in
            // the hand; gold under the cursor. Its count stands on a chip the skin says once.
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
            tint.color = {0.80f, 0.80f, 0.80f, 0.45f};
            style.disabled.fill = tint;
            ui::named_style_t chip = {};
            chip.normal.fill = ui::solid({0.26f, 0.17f, 0.09f, 1.0f});
            chip.normal.text = ui::solid({1.0f, 0.96f, 0.90f, 1.0f});
            chip.normal.corner_radius = ui::corners(3.0f);
            ui::set_style(panel, "game.slot.count", chip);
        }
        ui::set_style(panel, entry.style, style);
    }
}

// What the Game entry's slots hold, by number: a name, a sprite for a skinned run and a built-in
// figure for a flat one. And what a slot there carries - **where the thing lies**, the slot's
// index - in a format of the gallery's own.
struct game_thing_t
{
    const char *name;
    const char *sprite;
    const char *figure;
};
static const game_thing_t GAME_THINGS[] = {{nullptr, nullptr, nullptr}, {"Key", "minimap_icon_exclamation_yellow", "lock"}, {"Scroll", "minimap_icon_jewel_white", "file"}, {"Star", "minimap_icon_star_yellow", "pin"}};
static constexpr application::format_name_t GAME_BELT_FORMAT = application::own_format("gallery-belt");
static const char *const GAME_BELT_TAKES[1] = {GAME_BELT_FORMAT.text};

static void _entry_game(ui::builder_t frame, demo_t *demo)
{
    using namespace ui;
    static const char *const STATES[5] = {"Rest", "Hover", "Press", "Focus", "Off"};
    static const char *const TABS[3] = {"Gear", "Map", "Log"};
    static const char *const ROWS[4] = {"Continue", "Inventory", "Options", "Quit"};

    heading(frame, "Game controls");
    _prose(frame, demo->game_skinned ? "Skinned from the sheet --sheet named. Not a line of this entry changes between the two."
                                     : "The flat default: a tool button's colors in a game button's shape, so every preset changes it. --sheet <path> skins it.");

    // A banner heads the first panel: absolute, out of the flow, rising by its own height from the
    // panel's content origin - so it fills the panel's top padding and stands out past the panel's
    // top edge by its height less that padding. Nothing makes room for that but the caller, which
    // is the only one that knows the padding: the row leaves it above its panels, out of the one
    // number the family has to be asked for. (It was not left, and the plate lay over the paragraph
    // above for as long as the entry had a banner.)
    const float32_t panel_padding = 12.0f;
    float32_t banner_room = maximum(0.0f, game::banner_height(frame) - panel_padding);
    begin_box(frame, {.id = "game panels", .width = grow(), .direction = direction_t::row, .gap = points(16.0f), .padding = {.top = points(banner_room)}, .wrap = true, .align_y = alignment_t::start});

    game::begin_panel(frame, {.id = "controls", .width = fixed(320.0f), .gap = points(8.0f), .padding = edges(panel_padding)});
    game::banner(frame, "Pause");
    for (uint32_t row = 0; row < 2; row++)
    {
        begin_box(frame, {.id = row ? "states b" : "states a", .width = grow(), .direction = direction_t::row, .gap = points(4.0f)});
        for (uint32_t index = row * 3; index < minimum((row + 1) * 3, 5u); index++)
        {
            push_forced_state(frame, (control_state_t)(index + 1));
            game::button(frame, STATES[index], {.width = fixed(96.0f), .tooltip = index == 0 ? "The family's own tooltip sheet" : nullptr});
            pop_forced_state(frame);
        }
        end_box(frame);
    }
    begin_box(frame, {.width = grow(), .direction = direction_t::row, .gap = points(12.0f)});
    game::toggle(frame, "Sound", &demo->game_sound);
    game::toggle(frame, "Music", &demo->game_music);
    if (game::button(frame, "Quit...", {.id = "ask", .width = grow()}).clicked)
    {
        game::open_dialog(frame, "confirm");
    }
    end_box(frame);
    game::slider(frame, "##volume", &demo->game_volume, 0.0f, 100.0f);
    game::progress(frame, 0.7f, {.id = "progress", .no_ghost = true});
    game::bar(frame, demo->game_health, {.id = "health", .pulse_below = 0.3f});
    game::tabs(frame, TABS, 3, &demo->game_tab, {.id = "tabs", .width = grow(), .stretch = true});
    game::end_panel(frame);

    game::begin_panel(frame, {.id = "menu", .width = fixed(260.0f), .gap = points(8.0f)});
    game::label(frame, "A list is the pad's control");
    game::list_t list = game::begin_list(frame, {.id = "rows", .width = grow(), .wrap = true, .cancel = true});
    for (uint32_t index = 0; index < 4; index++)
    {
        game::row(frame, &list, ROWS[index], {.detail = index == 1 ? "12" : nullptr, .disabled = index == 2});
    }
    game::end_list(frame, &list);
    begin_box(frame, {.width = grow(), .direction = direction_t::row, .gap = points(8.0f), .align_y = alignment_t::center});
    game::sprite(frame, demo->game_skinned ? format(frame, "%s/minimap_icon_star_yellow", demo->game_sheet.name ? demo->game_sheet.name : "sheet") : "", {20.0f, 20.0f});
    game::counter(frame, 1350);
    end_box(frame);
    game::end_panel(frame);

    // A row of slots and a hand, to carry between by hand: drag a thing with
    // the button held, or click it up and click it down; Tab onto a slot and Enter picks it up,
    // the arrows carry it and Enter puts it down, Escape puts it back. A slot is one item that is
    // both ends of the carry, the thing it took changes places with what it held - carried out
    // here, on the slot's `dropped` - and the last slot takes nothing, so a put-down there is
    // refused and the thing is still in the hand.
    game::begin_panel(frame, {.id = "belt", .width = fixed(320.0f), .gap = points(8.0f)});
    game::label(frame, "Slots: drag, or click and click");
    const drag_payload_t *carried = drag_payload(frame);
    const void *carried_bytes = nullptr;
    size_t carried_size = 0;
    uint32_t carried_from = 0;
    bool carrying = carried && !carried->ended && drag_data(frame, GAME_BELT_FORMAT.text, &carried_bytes, &carried_size) && carried_size == sizeof(carried_from);
    if (carrying)
    {
        memcpy(&carried_from, carried_bytes, sizeof(carried_from));
    }
    uint32_t moved_from = 0, moved_onto = 0;
    bool moved = false, refused = false;
    begin_box(frame, {.id = "slots", .width = grow(), .direction = direction_t::row, .gap = points(6.0f)});
    for (uint32_t slot = 0; slot < PYCO_COUNT_OF(demo->game_belt); slot++)
    {
        uint32_t thing = demo->game_belt[slot] < PYCO_COUNT_OF(GAME_THINGS) ? demo->game_belt[slot] : 0;
        bool last = slot + 1 == PYCO_COUNT_OF(demo->game_belt);
        game::slot_options_t options = {};
        options.width = fixed(52.0f);
        options.height = fixed(52.0f);
        if (thing)
        {
            uint32_t figure = 0;
            if (demo->game_skinned)
            {
                options.sprite = format(frame, "%s/%s", demo->game_sheet.name ? demo->game_sheet.name : "sheet", GAME_THINGS[thing].sprite);
            }
            else if (icon_index(builtin_icons(), GAME_THINGS[thing].figure, &figure))
            {
                options.figures = &builtin_icons();
                options.figure = figure;
            }
            options.detail = demo->game_belt_count[slot] > 1 ? format(frame, "%u", demo->game_belt_count[slot]) : nullptr;
            options.tooltip = GAME_THINGS[thing].name;
            options.format = GAME_BELT_FORMAT.text;
            options.data = &slot; // where it lies: copied as the slot is declared
            options.size = sizeof(slot);
        }
        if (!last)
        {
            options.takes = GAME_BELT_TAKES;
            options.take_count = 1;
        }
        game::slot_event_t event = game::slot(frame, format(frame, "##belt %u", slot), options);
        if (event.dropped && event.drop.data && event.drop.size == sizeof(moved_from))
        {
            memcpy(&moved_from, event.drop.data, sizeof(moved_from));
            moved_onto = slot;
            moved = true;
        }
        refused = refused || event.refused;
    }
    end_box(frame);
    if (moved && moved_from < PYCO_COUNT_OF(demo->game_belt) && moved_from != moved_onto)
    {
        uint32_t thing = demo->game_belt[moved_onto];
        uint32_t count = demo->game_belt_count[moved_onto];
        demo->game_belt[moved_onto] = demo->game_belt[moved_from];
        demo->game_belt_count[moved_onto] = demo->game_belt_count[moved_from];
        demo->game_belt[moved_from] = thing;
        demo->game_belt_count[moved_from] = count;
    }
    uint32_t in_hand = carrying && carried_from < PYCO_COUNT_OF(demo->game_belt) ? demo->game_belt[carried_from] : 0;
    game::label(frame, refused ? "That slot takes nothing: still in the hand" : (in_hand && in_hand < PYCO_COUNT_OF(GAME_THINGS) ? format(frame, "Carrying the %s", GAME_THINGS[in_hand].name) : "Nothing in hand - the last slot takes nothing"),
                {.width = grow(), .wrap = pyco::text::wrap_t::word});
    game::end_panel(frame);
    end_box(frame);
    // What is carried, drawn where it is - beside the pointer, or lifted off the cursor's slot.
    // Once, after the screen; nothing unless a thing from a slot is in flight.
    game::hand(frame, {.size = 52.0f});

    if (game::begin_dialog(frame, "confirm", nullptr, {.title = "Leave the dungeon?", .width = 320.0f, .dismiss_on_backdrop = true}))
    {
        game::label(frame, "East or Escape cancels it, through the core's own path.", {.width = grow(), .wrap = pyco::text::wrap_t::word});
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
}

// ---- the Data grid entry ---------------------------------------------------------
//
// The component's own idea is that the per-frame cost is a function of the **viewport** and never
// of the data, so the grids here address a million rows by sixteen thousand columns and the page
// draws at the same cost as one addressing twenty. What a gallery can show of that is nothing at
// all - which is why the three panels below show the parts a picture *can* say: the bands, the
// styling and the session.
static void _grid_entry_cell(void *user_data, uint32_t row, uint32_t column, ui::grid_cell_t *out)
{
    static char text[64];
    PYCO_UNUSED(user_data);
    if (row == 0)
    {
        static const char *HEADINGS[6] = {"Region", "Jan", "Feb", "Mar", "Apr", "Total"};
        out->text = string(HEADINGS[column % 6]);
        out->style = 1; // the bold band
        return;
    }
    if (column == 0)
    {
        static const char *LABELS[6] = {"North", "South", "East", "West", "Nordics", "DACH"};
        out->text = string(LABELS[(row - 1) % 6]);
        out->style = 1;
        return;
    }
    if (row == 3 && column == 2)
    {
        out->pending = true; // a store that has not answered: drawn as a placeholder, never as empty
        return;
    }
    if (row == 5 && column == 1)
    {
        out->text = string("a value wider than its column");
        return;
    }
    snprintf(text, sizeof(text), "%u.%02u", 100 + row * 7 + column * 3, (row * 13 + column * 5) % 100);
    out->text = string(text);
    out->style = row == 7 ? 2 : (uint32_t)0; // the accented total row
}

static uint32_t _grid_entry_merges(void *user_data, const ui::grid_window_t &window, ui::grid_merge_t *out, uint32_t capacity)
{
    PYCO_UNUSED(user_data);
    PYCO_UNUSED(window);
    if (!capacity)
    {
        return 1;
    }
    out[0] = {9, 1, 2, 3}; // two rows by three columns, drawn once and pressed as one cell
    return 1;
}

static uint32_t _grid_entry_styles(ui::builder_t frame, ui::grid_style_t *out, uint32_t capacity)
{
    const ui::theme_t &tokens = ui::theme(frame);
    uint32_t count = 0;
    out[count++] = {}; // 0: the theme's own
    if (count < capacity)
    {
        // A **synthesised bold**: none of the three built-in faces has a bold
        // cut, and a header that is not heavier than its column is not a header.
        out[count++] = {.face = pyco::text::emboldened_face(ui::text_context(ui::context(frame)), ui::default_face(ui::context(frame)), 0.03f),
                        .horizontal = ui::grid_align_t::center,
                        .bottom = {.style = ui::grid_border_style_t::solid, .color = tokens.border}};
    }
    if (count < capacity)
    {
        out[count++] = {.text = ui::solid(tokens.accent),
                        .horizontal = ui::grid_align_t::trailing,
                        .top = {.style = ui::grid_border_style_t::double_line, .color = tokens.accent}};
    }
    return count;
}

static void _entry_data_grid(ui::builder_t frame, demo_t *demo)
{
    const ui::theme_t &tokens = ui::theme(frame);
    ui::grid_style_t styles[4] = {};
    uint32_t style_count = _grid_entry_styles(frame, styles, PYCO_COUNT_OF(styles));
    ui::grid_options_t shared = {.rows = 1048576,
                                 .columns = 16384,
                                 .gridlines = true,
                                 .striped = true,
                                 .cell = _grid_entry_cell,
                                 .merges = _grid_entry_merges,
                                 .styles = styles,
                                 .style_count = style_count};

    // Staged once: a headless run has no pointer to drag a freeze with and no keyboard to type
    // into a cell, so the selection, the bands and the session are asked for through the same
    // doors a menu item would use.
    if (!demo->grid_staged)
    {
        demo->grid_staged = true;
        ui::grid_set_active(&demo->grid_main, 5, 2);
        ui::grid_select(&demo->grid_main, {2, 5, 1, 3});
        ui::grid_add_range(&demo->grid_main, {6, 8, 3, 5}); // two ranges, which is what a selection is
        demo->grid_panes.frozen_leading_rows = 1;
        demo->grid_panes.frozen_leading_columns = 1;
        ui::grid_set_active(&demo->grid_panes, 26, 14);
        ui::grid_set_active(&demo->grid_editing, 4, 2);
        ui::grid_select(&demo->grid_editing, {4, 5, 2, 3});
        ui::grid_begin_edit(&demo->grid_editing, 4, 2, ui::grid_edit_start_t::in_place);
    }

    // **Scrolled away from its start**, which is the only state a freeze says anything in: at the
    // top of a sheet a frozen row is the row that would have been there anyway, and what makes it
    // read as pinned is the seam's shadow falling over the entries sliding under it. Asked for a
    // few frames rather than once, because the first frame has no solved region to reveal against
    // - a grid is as large as the panel it is in, and the panel's size is last frame's - and after
    // them the panel is the person's to scroll.
    if (demo->grid_panes_settle < 4)
    {
        demo->grid_panes_settle++;
        ui::grid_reveal(&demo->grid_panes, 26, 14);
    }

    ui::heading(frame, "A count in, cells pulled");
    _prose(frame, "The grid takes a row *count* rather than an array of ids, which is the whole difference from the table view: both axes are virtualised over a prefix sum kept on the entries an app has resized, so a million rows cost what twenty do. These address 1 048 576 x 16 384.");

    ui::begin_box(frame, {.id = "grid row", .width = ui::grow(), .height = ui::fixed(300.0f), .direction = ui::direction_t::row, .gap = ui::points(12.0f)});
    ui::begin_box(frame, {.id = "main well",
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(tokens.corner_radius)},
                          .overflow = ui::overflow_t::clip});
    ui::grid_view(frame, &demo->grid_main, shared);
    ui::end_box(frame);

    // **Freeze, pin, split and the header strips are one construction**: an axis is a list of
    // bands, and the panes are the outer product of the two lists. This one has a frozen leading
    // row and column, so the corner pane is simply where two non-scrolling bands meet.
    ui::begin_box(frame, {.id = "panes well",
                          .width = ui::fixed(320.0f),
                          .height = ui::grow(),
                          .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(tokens.corner_radius)},
                          .overflow = ui::overflow_t::clip});
    ui::grid_view(frame, &demo->grid_panes, shared);
    ui::end_box(frame);
    ui::end_box(frame);

    ui::separator(frame);
    ui::heading(frame, "A cell being typed into");
    _prose(frame, "The session is the grid's and the editor may be the app's: which cell, how the edit began and what ends it are the same for every consumer, while what a cell is typed into is not. The editor opens on the cell's *edit* text, spills past its column and is clipped at the pane.");
    ui::begin_box(frame, {.id = "editing well",
                          .width = ui::grow(),
                          .height = ui::fixed(220.0f),
                          .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(tokens.corner_radius)},
                          .overflow = ui::overflow_t::clip});
    ui::grid_view(frame, &demo->grid_editing, shared);
    ui::end_box(frame);
}

// ---- the Charts entry ------------------------------------------------------------
//
// One page of every kind a chart comes in: the marks in the plane, the calendar ladder that is the
// reason the ticks are pyco base's rather than every app's, and one in space - projected on the CPU,
// so it is here in the `nographics` build too. Every number comes from a fixed seed and the time
// axis is pinned, because a gallery page that read the clock would draw a different picture
// tomorrow; that is the rule the golden pages follow and there is no reason for a gallery to differ.
static uint32_t _chart_random(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return (*state >> 8) % 10000u;
}

static void _chart_data(demo_t *demo)
{
    if (demo->chart_ready)
    {
        return;
    }
    demo->chart_ready = true;
    uint32_t state = 19680707u;
    int64_t start = 0;
    if (!date_time_to_epoch({.year = 2026, .month = 1, .day = 1}, &start))
    {
        return; // no instant for the date: no series (a date int64 nanoseconds cannot hold - this one always has one)
    }
    for (uint32_t index = 0; index < 80; index++)
    {
        float32_t t = (float32_t)index / 79.0f;
        demo->chart_x[index] = t * 8.0f;
        demo->chart_a[index] = sinf(t * 6.2831853f) * 26.0f + 50.0f;
        demo->chart_b[index] = cosf(t * 3.4f) * 16.0f + 46.0f;
        demo->chart_times[index] = start + (int64_t)index * 18ll * 3600ll * 1000000000ll;
        demo->chart_over_time[index] = 90.0f + sinf(t * 5.5f) * 20.0f + (float32_t)_chart_random(&state) * 0.0008f;
    }
    for (uint32_t index = 0; index < 6; index++)
    {
        demo->chart_bars_first[index] = 22.0f + (float32_t)_chart_random(&state) * 0.005f;
        demo->chart_bars_second[index] = 14.0f + (float32_t)_chart_random(&state) * 0.0035f;
    }
    for (uint32_t index = 0; index < 140; index++)
    {
        demo->chart_scatter_x[index] = (float32_t)_chart_random(&state) * 0.0008f;
        demo->chart_scatter_y[index] = demo->chart_scatter_x[index] * 4.0f + (float32_t)_chart_random(&state) * 0.003f;
        demo->chart_scatter_size[index] = (float32_t)_chart_random(&state) * 0.0001f;
    }
    for (uint32_t index = 0; index < 5; index++)
    {
        demo->chart_shares[index] = 8.0f + (float32_t)_chart_random(&state) * 0.003f;
    }
    for (uint32_t row = 0; row < 21; row++)
    {
        for (uint32_t column = 0; column < 21; column++)
        {
            float32_t x = ((float32_t)column - 10.0f) * 0.5f;
            float32_t y = ((float32_t)row - 10.0f) * 0.5f;
            float32_t r = sqrtf(x * x + y * y) + 0.0001f;
            demo->chart_surface_values[row * 21 + column] = sinf(r * 1.8f) / r * 2.0f;
        }
    }
}

static void _entry_charts(ui::builder_t frame, demo_t *demo)
{
    _chart_data(demo);
    static const char *MONTHS[6] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun"};
    static const char *SHARES[5] = {"Core", "Text", "Graphics", "Audio", "Jobs"};
    ui::series_t first = {.x = ui::channel(demo->chart_x), .y = ui::channel(demo->chart_a), .count = 80, .ordered = true};
    ui::series_t second = {.x = ui::channel(demo->chart_x), .y = ui::channel(demo->chart_b), .count = 80, .ordered = true};
    ui::series_t bars_first = {.y = ui::channel(demo->chart_bars_first), .count = 6};
    ui::series_t bars_second = {.y = ui::channel(demo->chart_bars_second), .count = 6};
    ui::series_t cloud = {.x = ui::channel(demo->chart_scatter_x),
                          .y = ui::channel(demo->chart_scatter_y),
                          .size = ui::channel(demo->chart_scatter_size),
                          .count = 140};
    ui::series_t over_time = {.x = ui::channel(demo->chart_times), .y = ui::channel(demo->chart_over_time), .count = 80, .ordered = true};
    ui::series_t shares = {.y = ui::channel(demo->chart_shares), .count = 5};
    ui::series_t surface = {.y = ui::channel(demo->chart_surface_values), .count = 21 * 21};

    ui::heading(frame, "In the plane");
    ui::begin_box(frame, {.id = "chart row 1", .direction = ui::direction_t::row, .width = ui::grow(), .height = ui::fixed(230.0f), .gap = ui::points(10.0f)});
    ui::begin_chart(frame, &demo->chart_lines,
                    {.title = "Lines",
                     .x = {.grid = true},
                     .y = {.grid = true, .minor_grid = true},
                     .legend = {.side = ui::side_t::right},
                     .crosshair = true,
                     .interactions = ui::CHART_INTERACTIVE,
                     .box = {.id = "gallery lines"}});
    ui::chart_line(frame, &demo->chart_lines, first, {.style = {.label = "sine"}});
    ui::chart_line(frame, &demo->chart_lines, second, {.style = {.label = "step"}, .step = ui::step_mode_t::after});
    ui::chart_reference(frame, &demo->chart_lines, {.text = "target", .horizontal = true, .value = 62.0});
    ui::end_chart(frame, &demo->chart_lines);
    ui::begin_chart(frame, &demo->chart_bars,
                    {.title = "Grouped bars",
                     .x = {.kind = ui::scale_kind_t::band, .names = MONTHS, .name_count = 6},
                     .y = {.grid = true},
                     .legend = {.side = ui::side_t::above},
                     .box = {.id = "gallery bars"}});
    ui::chart_bar(frame, &demo->chart_bars, bars_first, {.style = {.label = "this"}, .grouped = true, .corner_radius = ui::points(3.0f)});
    ui::chart_bar(frame, &demo->chart_bars, bars_second, {.style = {.label = "last"}, .grouped = true, .corner_radius = ui::points(3.0f)});
    ui::end_chart(frame, &demo->chart_bars);
    ui::end_box(frame);

    ui::heading(frame, "A calendar axis, a cloud and a donut");
    ui::begin_box(frame, {.id = "chart row 2", .direction = ui::direction_t::row, .width = ui::grow(), .height = ui::fixed(210.0f), .gap = ui::points(10.0f)});
    ui::begin_chart(frame, &demo->chart_time,
                    {.title = "Sixty days",
                     // The ticks land on real month boundaries through date_time_t's own civil
                     // arithmetic - never by adding a fixed span of nanoseconds, which drifts an
                     // hour twice a year. The offset is pinned so the page reads the same abroad.
                     .x = {.kind = ui::scale_kind_t::time, .time_offset = 0, .grid = true},
                     .y = {.grid = true},
                     .legend = {.hidden = true},
                     .interactions = ui::CHART_INTERACTIVE,
                     .box = {.id = "gallery time"}});
    ui::chart_area(frame, &demo->chart_time, over_time, {.style = {.label = "value"}});
    ui::chart_line(frame, &demo->chart_time, over_time, {.style = {.label = "value"}});
    ui::end_chart(frame, &demo->chart_time);
    ui::begin_chart(frame, &demo->chart_scatter,
                    {.title = "Bubbles",
                     .x = {.grid = true},
                     .y = {.grid = true},
                     .legend = {.hidden = true},
                     .pick = ui::chart_pick_t::nearest,
                     .interactions = ui::CHART_INTERACTIVE,
                     .box = {.id = "gallery scatter"}});
    ui::chart_scatter(frame, &demo->chart_scatter, cloud, {.size_channel = true, .minimum_size = 3.0f, .maximum_size = 14.0f});
    ui::end_chart(frame, &demo->chart_scatter);
    ui::begin_chart(frame, &demo->chart_pie,
                    {.title = "Donut", .x = {.hidden = true}, .y = {.hidden = true}, .legend = {.hidden = true}, .box = {.id = "gallery pie"}});
    ui::chart_pie(frame, &demo->chart_pie, shares, {.hole = 0.55f, .names = SHARES, .name_count = 5});
    ui::end_chart(frame, &demo->chart_pie);
    ui::end_box(frame);

    ui::heading(frame, "And in space");
    _prose(frame, "Projected on the CPU and emitted as ordinary quad records, so it goes through the same renderer, clip stack and inspector as everything else - and works without the graphics module.");
    ui::begin_box(frame, {.id = "chart row 3", .width = ui::grow(), .height = ui::fixed(240.0f)});
    ui::begin_chart3(frame, &demo->chart_surface,
                     {.title = "Surface",
                      .camera = {.azimuth = 0.7f, .elevation = 0.45f, .distance = 2.6f},
                      .box = true,
                      .grid_walls = true,
                      .axis_labels = true,
                      .interactions = ui::CHART3_INTERACTIVE,
                      .box_options = {.id = "gallery surface"}});
    ui::chart3_surface(frame, &demo->chart_surface, surface, {.columns = 21, .rows = 21, .color_channel = true});
    ui::end_chart3(frame, &demo->chart_surface);
    ui::end_box(frame);
}

// ---- the Code sections entry ----------------------------------------------------------------
//
// Rows between the lines that the **app** owns. The library ships no section of its own, so this
// entry is three of the things an app builds on the space it is given, in one file: a peek at a
// definition (a whole read-only view inside the pane), the lines a diff says were removed - above
// the line they were removed from, because what is gone sits between two lines - and a suggestion
// with the two buttons that answer it. Three views on one page, one pane each, because they are
// three different things an app builds on **one** mechanism and the page is what says so.
//
// One callback for all three panes, dispatching on the section's id, which is how an app with more
// than one kind of pane writes it. It runs inside the view's solve, so what a button reports is
// written down here and acted on at the top of the next frame.
// The one file the three views show, and the line in it the diff and the hint are both about:
// line 5 (from 0) is the `return`, which the hint suggests should use the light computed on the
// line above it and the diff says replaced a line that did not.
static const char *SECTIONS_SOURCE = "@fragment\n"
                                     "float4 shade(float2 uv, texture2d<float> albedo)\n"
                                     "{\n"
                                     "    float3 color = sample(albedo, uv).rgb;\n"
                                     "    float3 light = lighting(uv);\n"
                                     "    return float4(color, 1.0);\n"
                                     "}\n";
static const uint32_t SECTIONS_LINE = 5;
static const char *SECTIONS_SUGGESTION = "    return float4(color * light, 1.0);";

static void _seed_sample(ui::code_document_t *document, const char *text)
{
    ui::set_code_language(document, pyco::text::language_psl());
    ui::set_code_text(document, string(text));
}

static void _sections_seed(demo_t *demo)
{
    if (demo->sections_ready)
    {
        return;
    }
    demo->sections_ready = true;
    _seed_sample(&demo->code_sections, SECTIONS_SOURCE);
    _seed_sample(&demo->code_diff, SECTIONS_SOURCE);
    _seed_sample(&demo->code_hint, SECTIONS_SOURCE);
    _seed_sample(&demo->code_peek,
                 "float3 lighting(float2 uv)\n"
                 "{\n"
                 "    float3 key = float3(1.0, 0.96, 0.9);\n"
                 "    return key * saturate(1.0 - length(uv));\n"
                 "}\n");
}

// The suggestion taken: the line it is about replaced by what the pane proposed, as an
// **ordinary edit** of the document the pane hangs in - it journals, it undoes in one step, and
// every anchor, fold and section moves with it, which is the whole of what lets a section edit.
static void _accept_suggestion(ui::code_document_t *document, ui::code_view_t *view)
{
    pyco::text::editor_t *editor = &document->editor;
    if (SECTIONS_LINE + 1 >= pyco::text::buffer_line_count(editor->buffer))
    {
        return;
    }
    uint32_t begin = pyco::text::buffer_line_offset(editor->buffer, SECTIONS_LINE);
    uint32_t end = pyco::text::buffer_line_offset(editor->buffer, SECTIONS_LINE + 1) - 1; // before the line's own newline
    pyco::text::editor_set_selection(editor, view->carets, begin, end);
    apply(editor, view->carets, pyco::text::edit_command_t::insert_text, {.text = string(SECTIONS_SUGGESTION)});
}

static void _gallery_section(void *user_data, ui::builder_t frame, const ui::code_section_t &section, rectangle_t area)
{
    demo_t *demo = (demo_t *)user_data;
    PYCO_UNUSED(area);
    const ui::theme_t &tokens = ui::theme(frame);
    if (strcmp(section.id, "peek") == 0)
    {
        // A whole view of another document, read-only, inside the pane: the definition of the
        // function the line above calls. Its own carets, its own scrolling, its own document -
        // the section only gave it the room.
        ui::begin_box(frame, {.id = "peek",
                              .width = ui::grow(),
                              .height = ui::grow(),
                              .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f)},
                              .overflow = ui::overflow_t::clip});
        ui::begin_box(frame, {.id = "bar", .width = ui::grow(), .direction = ui::direction_t::row, .padding = ui::edges(8.0f, 2.0f), .gap = ui::points(6.0f), .align_y = ui::alignment_t::center, .style = {.fill = ui::solid(tokens.background_recessed)}});
        ui::icon(frame, ui::builtin_icons(), "file", {.size = 11.0f, .paint = ui::solid(tokens.text_muted)});
        ui::text_muted(frame, "lighting.psl  -  definition");
        ui::end_box(frame);
        ui::code_editor(frame, "definition", &demo->code_peek, &demo->peek_view, {.read_only = true, .no_find = true, .no_line_numbers = true, .height = ui::grow()});
        ui::end_box(frame);
    }
    else if (strcmp(section.id, "removed") == 0)
    {
        // What a diff says was taken out. It hangs **above** its line, because what is gone sits
        // between two lines - the same reason the change bar draws a removal as a wedge at a
        // line's top edge rather than a bar beside it.
        color_t ground = tokens.editor.change_removed.a > 0.0f ? tokens.editor.change_removed : tokens.text;
        ground.a *= 0.12f;
        ui::begin_box(frame, {.id = "removed", .width = ui::grow(), .height = ui::grow(), .padding = ui::edges(8.0f, 1.0f), .style = {.fill = ui::solid(ground)}});
        color_t gone = tokens.text_muted;
        ui::text(frame, "-    float3 light = float3(1.0, 1.0, 1.0);", {.style = {.text = ui::solid(gone)}});
        ui::end_box(frame);
    }
    else
    {
        color_t ground = tokens.surface;
        ground.a *= 0.7f;
        ui::begin_box(frame, {.id = "pane",
                              .width = ui::grow(),
                              .height = ui::grow(),
                              .padding = ui::edges(8.0f, 4.0f),
                              .gap = ui::points(2.0f),
                              .style = {.fill = ui::solid(ground), .border = ui::solid(tokens.accent), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(4.0f)}});
        ui::begin_box(frame, {.id = "head", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(6.0f), .align_y = ui::alignment_t::center});
        ui::icon(frame, ui::builtin_icons(), "info-circle", {.size = 12.0f, .paint = ui::solid(tokens.accent)});
        ui::text_muted(frame, "Suggested for this line");
        ui::spacer(frame);
        ui::push_control_size(frame, ui::control_size_t::small);
        // What a control in a section reports is the app's to act on **next** frame: this runs
        // inside the view's solve, after the app's own frame code has already gone by.
        demo->section_accepted = ui::button(frame, "Accept", {.kind = ui::button_kind_t::primary}) || demo->section_accepted;
        demo->section_cancelled = ui::button(frame, "Cancel") || demo->section_cancelled;
        ui::pop_control_size(frame);
        ui::end_box(frame);
        ui::text(frame, SECTIONS_SUGGESTION, {.style = {.text = ui::solid(tokens.syntax.string.a > 0.0f ? tokens.syntax.string : tokens.text)}});
        ui::end_box(frame);
    }
}

// One view per pane, so each says one thing: the peek that holds a whole editor, the deletion that
// hangs above its line, and the suggestion with the two buttons under it.
static void _sections_view(ui::builder_t frame, const char *name, const char *caption, ui::code_document_t *document, ui::code_view_t *view, const ui::code_section_t *sections, uint32_t count,
                           float32_t height,
                           const ui::code_line_wash_t *washes = nullptr, uint32_t wash_count = 0)
{
    const ui::theme_t &tokens = ui::theme(frame);
    ui::text_muted(frame, caption);
    ui::begin_box(frame, {.id = name,
                          .width = ui::grow(),
                          .height = ui::fixed(height),
                          .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f)},
                          .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, name, document, view, {.indent_guides = true, .sections = sections, .section_count = count, .washes = washes, .wash_count = wash_count});
    ui::end_box(frame);
}

static void _entry_code_sections(ui::builder_t frame, demo_t *demo)
{
    const ui::theme_t &tokens = ui::theme(frame);
    _sections_seed(demo);
    // What the suggestion's buttons said in the last frame's solve, acted on now - before the
    // views are declared, so the edit is in the buffer the view brings its map up to and the pane
    // that was answered is not declared again.
    if (demo->section_accepted)
    {
        _accept_suggestion(&demo->code_hint, &demo->hint_view);
    }
    demo->hint_answered = demo->hint_answered || demo->section_accepted || demo->section_cancelled;
    demo->section_accepted = false;
    demo->section_cancelled = false;

    ui::heading(frame, "Rows between the lines, and the app owns what is in them");
    _prose(frame, "A section is rows on a line: the file below it moves down, the numbers stay beside their own text, and the caret never enters one.");
    _prose(frame, "The height is points, rounded up to whole rows: rows are placed before anything in them is measured, so there is no fit here.");
    float32_t row = ui::code_row_height(frame);

    ui::code_section_t peek = {.id = "peek", .line = SECTIONS_LINE - 1, .side = ui::code_section_side_t::below, .height = row * 6.0f, .declare = _gallery_section, .user_data = demo};
    _sections_view(frame, "peek", "A peek: a whole read-only code_editor in the pane - its own document, its own carets, its own scrolling.", &demo->code_sections, &demo->sections_view, &peek, 1, 260.0f);

    color_t added = tokens.editor.change_added.a > 0.0f ? tokens.editor.change_added : tokens.accent;
    added.a *= 0.12f; // the line that replaced what was taken out, tinted as a diff tints it
    ui::code_line_wash_t hunk = {.line = SECTIONS_LINE, .paint = ui::solid(added)};
    ui::code_section_t removed = {.id = "removed", .line = SECTIONS_LINE, .side = ui::code_section_side_t::above, .height = row, .declare = _gallery_section, .user_data = demo};
    _sections_view(frame, "diff", "A deleted hunk above its line - what is gone sits between two lines - over the line that replaced it, washed.", &demo->code_diff, &demo->diff_view, &removed, 1, 180.0f, &hunk, 1);

    // The pane says "this line", so the line says so too: a wash over its row, in the same accent
    // the pane is outlined in. A pane that pointed at nothing would leave the eye to find the line
    // for itself, and the wash is the app's statement about *where*, which is why it is a paint
    // the app picks rather than a token the theme names. Both go when the pane is answered: a
    // section is shut by not declaring it, and a wash pointing at a line nothing is said about
    // would be pointing at nothing.
    color_t pointed = tokens.warning.a > 0.0f ? tokens.warning : tokens.accent;
    pointed.a *= 0.14f;
    ui::code_line_wash_t wash = {.line = SECTIONS_LINE, .paint = ui::solid(pointed)};
    ui::code_section_t hint = {.id = "suggestion", .line = SECTIONS_LINE, .side = ui::code_section_side_t::below, .height = row * 3.0f, .declare = _gallery_section, .user_data = demo};
    uint32_t hint_count = demo->hint_answered ? 0 : 1;
    _sections_view(frame, "hint", "A suggestion under the line it is about, with that line washed; Accept applies the edit, Cancel shuts the pane.", &demo->code_hint, &demo->hint_view, &hint,
                   hint_count, 230.0f, &wash, hint_count);
}

// ---- the File diff entry ----------------------------------------------------------------------
// A file's whole diff, unified (a version control's diff page), from the pieces the code view already has and nothing new: the
// new text in a read-only view; the change bar and the minimap from a change source a real `text::diff` fed through
// `make_code_changes`; every hunk's new lines washed in the added color; and what each hunk took out, above its place,
// as an `above` section holding a `code_block` of the old lines on the removed color. Staged against unstaged is the
// same page over two bases (HEAD to the index, the index to the work tree).
static const char *DIFF_BEFORE = "// a sampled albedo, lit\n"
                                 "float4 shade(float2 uv)\n"
                                 "{\n"
                                 "    float3 color = albedo.sample(uv).rgb;\n"
                                 "    float3 light = lighting(uv);\n"
                                 "    color = saturate(color);\n"
                                 "    color = color * 0.5;\n"
                                 "    return float4(color * light, 1.0);\n"
                                 "}\n"
                                 "\n"
                                 "float3 lighting(float2 uv)\n"
                                 "{\n"
                                 "    return float3(1.0, 1.0, 1.0);\n"
                                 "}\n";
static const char *DIFF_AFTER = "// a sampled albedo, lit\n"
                                "float4 shade(float2 uv)\n"
                                "{\n"
                                "    float3 color = sample(albedo, uv).rgb;\n"
                                "    float3 light = lighting(uv);\n"
                                "    return float4(color * light, 1.0);\n"
                                "}\n"
                                "\n"
                                "float3 lighting(float2 uv)\n"
                                "{\n"
                                "    float3 key = float3(1.0, 0.96, 0.9);\n"
                                "    float falloff = saturate(1.0 - length(uv));\n"
                                "    return key * falloff;\n"
                                "}\n";

// The lines a range of bytes holds: its breaks, and one more for a last line without its own.
static uint32_t _file_diff_lines(const char *text, uint32_t begin, uint32_t end)
{
    uint32_t lines = 0;
    for (uint32_t at = begin; at < end; at++)
    {
        lines += text[at] == '\n' ? 1 : 0;
    }
    return lines + (end > begin && text[end - 1] != '\n' ? 1 : 0);
}

static void _file_diff_seed(demo_t *demo)
{
    if (demo->file_diff_ready)
    {
        return;
    }
    demo->file_diff_ready = true;
    _seed_sample(&demo->file_diff, DIFF_AFTER);
    // The diff an app runs on a worker over a snapshot's text (`take_code_snapshot`); here once, on the main thread,
    // over two texts that never change.
    pyco::text::diff_t diff = {};
    if (!pyco::text::diff(string(DIFF_BEFORE), string(DIFF_AFTER), allocator_default(), &diff))
    {
        return; // said by error(): the page shows the new text with no diff on it
    }
    demo->file_diff_changes = ui::add_code_source(&demo->file_diff);
    uint64_t version = 0;
    ui::take_code_version(&demo->file_diff, demo->file_diff_changes, &version);
    ui::make_code_changes(diff, allocator_default(), &demo->file_diff_ranges);
    ui::publish_code_changes(&demo->file_diff, demo->file_diff_changes, version, demo->file_diff_ranges.data, demo->file_diff_ranges.length);
    const pyco::text::buffer_t &buffer = demo->file_diff.editor.buffer;
    for (uint32_t index = 0; index < diff.hunks.length && demo->file_diff_hunk_count < FILE_DIFF_MAXIMUM_HUNKS; index++)
    {
        const pyco::text::diff_range_t &range = diff.hunks.data[index];
        file_diff_hunk_t *hunk = &demo->file_diff_hunks[demo->file_diff_hunk_count];
        *hunk = {.old_begin = range.old_begin, .old_end = range.old_end, .line = pyco::text::buffer_line_of(buffer, range.new_begin)};
        hunk->old_lines = _file_diff_lines(DIFF_BEFORE, range.old_begin, range.old_end);
        hunk->new_lines = _file_diff_lines(DIFF_AFTER, range.new_begin, range.new_end);
        // The words each side changed in the hunk: the old side's for its block, from the block's start; the new side's
        // for the view's style source, as bytes of the new text.
        pyco::text::match_span_t spans[FILE_DIFF_MAXIMUM_WORDS] = {};
        uint32_t old_count = minimum(pyco::text::diff_changes(diff, pyco::text::diff_side_t::old_text, string(DIFF_BEFORE), range.old_begin, range.old_end, hunk->words, PYCO_COUNT_OF(hunk->words)),
                                     (uint32_t)PYCO_COUNT_OF(hunk->words));
        for (uint32_t word = 0; word < old_count; word++)
        {
            hunk->words[word] = {hunk->words[word].begin - range.old_begin, hunk->words[word].end - range.old_begin};
        }
        hunk->word_count = old_count;
        uint32_t room = FILE_DIFF_MAXIMUM_WORDS - demo->file_diff_word_count;
        uint32_t new_count = minimum(pyco::text::diff_changes(diff, pyco::text::diff_side_t::new_text, string(DIFF_AFTER), range.new_begin, range.new_end, spans, room), room);
        for (uint32_t word = 0; word < new_count; word++)
        {
            demo->file_diff_word_ranges[demo->file_diff_word_count++] = {.begin = spans[word].begin, .end = spans[word].end};
        }
        snprintf(hunk->id, sizeof(hunk->id), "old %u", demo->file_diff_hunk_count);
        demo->file_diff_hunk_count++;
    }
    pyco::text::diff_free(&diff);
}

// A hunk's old lines, where they were: the old text's bytes in the code's own face and colors, on the removed
// color's wash, the section's rows one a line. The last break is the row's own, so it is not handed to the block.
static void _file_diff_old_lines(void *user_data, ui::builder_t builder, const ui::code_section_t &section, rectangle_t area)
{
    PYCO_UNUSED(section);
    const file_diff_hunk_t *hunk = (const file_diff_hunk_t *)user_data;
    const ui::theme_t &tokens = ui::theme(builder);
    color_t wash = tokens.editor.change_removed;
    wash.a *= 0.16f;
    ui::begin_box(builder, {.id = "old lines", .width = ui::fixed(area.width), .height = ui::fixed(area.height), .style = {.fill = ui::solid(wash)}});
    uint32_t end = hunk->old_end > hunk->old_begin && DIFF_BEFORE[hunk->old_end - 1] == '\n' ? hunk->old_end - 1 : hunk->old_end;
    // The words it took out, a band each in the removed color, stronger than the lines' ground.
    color_t word = tokens.editor.change_removed;
    word.a *= 0.4f;
    ui::code_block_mark_t marks[PYCO_COUNT_OF(hunk->words)] = {};
    for (uint32_t index = 0; index < hunk->word_count; index++)
    {
        marks[index] = {.begin = hunk->words[index].begin, .end = hunk->words[index].end, .paint = ui::solid(word)};
    }
    ui::code_block(builder, string_t{DIFF_BEFORE + hunk->old_begin, end - hunk->old_begin}, {.language = pyco::text::language_psl(), .id = "old", .version = 1, .marks = marks, .mark_count = hunk->word_count});
    ui::end_box(builder);
}

// The band pinned over the page's top (`code_pinned_t`): which hunk the lines under it are of, once that hunk's first line
// has left the top - a page of changes names a file the same way. Declared inside the view's solve.
static void _file_diff_pinned(void *user_data, ui::builder_t builder, const ui::code_pinned_t &pinned, uint32_t head, rectangle_t area)
{
    PYCO_UNUSED(user_data);
    ui::begin_box(builder, {.id = "hunk name", .width = ui::fixed(area.width), .height = ui::fixed(area.height), .direction = ui::direction_t::row, .padding = ui::edges(8.0f, 0.0f), .align_y = ui::alignment_t::center});
    ui::text_muted(builder, ui::format(builder, "hunk %u of %u, from line %u", head + 1, pinned.head_count, pinned.heads[head] + 1));
    ui::end_box(builder);
}

static void _entry_file_diff(ui::builder_t frame, demo_t *demo)
{
    const ui::theme_t &tokens = ui::theme(frame);
    _file_diff_seed(demo);
    ui::heading(frame, "A file's whole diff, unified");
    _prose(frame, "The new text, read-only, with the change bar and the minimap from a change source a real diff fed (`text::diff`, "
                  "`make_code_changes`). Each hunk's new lines are washed, and what it took out stands above its place, in a "
                  "`code_block` on the removed color. The words each side changed (`text::diff_changes`) are banded: the new side's "
                  "through a style source, the old side's through the block's marks. Once a hunk's first line leaves the top, a band pinned there names the hunk "
                  "(`code_pinned_t`). Find, folding, selection and copy are the view's own.");
    float32_t row = ui::code_row_height(frame);
    color_t added = tokens.editor.change_added;
    added.a *= 0.16f;
    // The new side's changed words, a band each in the added color: published again only when the theme moves it.
    color_t word = tokens.editor.change_added;
    word.a *= 0.4f;
    if (demo->file_diff_word_count && (word.r != demo->file_diff_word_color.r || word.g != demo->file_diff_word_color.g || word.b != demo->file_diff_word_color.b || word.a != demo->file_diff_word_color.a))
    {
        if (!demo->file_diff_words.generation)
        {
            demo->file_diff_words = ui::add_code_source(&demo->file_diff);
        }
        for (uint32_t index = 0; index < demo->file_diff_word_count; index++)
        {
            demo->file_diff_word_ranges[index].style.background = ui::solid(word);
        }
        uint64_t version = 0;
        if (ui::take_code_version(&demo->file_diff, demo->file_diff_words, &version) &&
            ui::publish_code_styles(&demo->file_diff, demo->file_diff_words, version, demo->file_diff_word_ranges, demo->file_diff_word_count))
        {
            demo->file_diff_word_color = word;
        }
    }
    ui::code_line_wash_t washes[FILE_DIFF_MAXIMUM_HUNKS] = {};
    ui::code_section_t removed[FILE_DIFF_MAXIMUM_HUNKS] = {};
    uint32_t heads[FILE_DIFF_MAXIMUM_HUNKS] = {};
    uint32_t wash_count = 0;
    uint32_t removed_count = 0;
    uint32_t lines_added = 0;
    uint32_t lines_removed = 0;
    for (uint32_t index = 0; index < demo->file_diff_hunk_count; index++)
    {
        file_diff_hunk_t *hunk = &demo->file_diff_hunks[index];
        heads[index] = hunk->line;
        lines_added += hunk->new_lines;
        lines_removed += hunk->old_lines;
        if (hunk->new_lines > 0)
        {
            washes[wash_count++] = {.line = hunk->line, .lines = hunk->new_lines, .paint = ui::solid(added)};
        }
        if (hunk->old_lines > 0)
        {
            removed[removed_count++] = {.id = hunk->id,
                                        .line = hunk->line,
                                        .side = ui::code_section_side_t::above,
                                        .height = row * (float32_t)hunk->old_lines,
                                        .declare = _file_diff_old_lines,
                                        .user_data = hunk};
        }
    }
    ui::text_muted(frame, ui::format(frame, "%u hunk(s): %u line(s) added, %u taken out", demo->file_diff_hunk_count, lines_added, lines_removed));
    ui::begin_box(frame, {.id = "file diff",
                          .width = ui::grow(),
                          .height = ui::fixed(420.0f),
                          .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f)},
                          .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, "file diff", &demo->file_diff, &demo->file_diff_view,
                    {.read_only = true,
                     .indent_guides = true,
                     .change_sources = &demo->file_diff_changes,
                     .change_source_count = 1, // a source the seed never added is stale, and a stale source draws nothing
                     .sections = removed,
                     .section_count = removed_count,
                     .washes = washes,
                     .wash_count = wash_count,
                     .style_sources = &demo->file_diff_words,
                     .style_source_count = demo->file_diff_words.generation ? 1u : 0u,
                     .pinned = {.heads = heads, .head_count = demo->file_diff_hunk_count, .height = row, .declare = _file_diff_pinned}});
    ui::end_box(frame);
}

// Every control state in one picture: the gallery forces the four a headless run cannot
// produce, so one screenshot shows what a mouse would have to visit four times.
static const ui::control_state_t GRID_STATES[] = {ui::control_state_t::normal, ui::control_state_t::hovered, ui::control_state_t::active,
                                                  ui::control_state_t::focused, ui::control_state_t::disabled};
static const char *GRID_STATE_NAMES[] = {"normal", "hovered", "active", "focused", "disabled"};

// The gallery's own grid: a heading, a header row of state names, then one row per variant.
// The columns are the five control states - four of which a headless run cannot produce, so
// they are forced - and `cell` draws the control for one variant in one state.
typedef void (*grid_cell_t)(ui::builder_t frame, demo_t *demo, uint32_t row, uint32_t column);
constexpr float32_t GRID_LABEL_WIDTH = 88.0f;
constexpr float32_t GRID_COLUMN_WIDTH = 108.0f;

static void _state_grid(ui::builder_t frame, demo_t *demo, const char *title, const char *note, const char *const *rows, uint32_t row_count, grid_cell_t cell)
{
    ui::heading(frame, title);
    if (note)
    {
        ui::text_muted(frame, note);
    }
    // Named after the title: an anonymous box does not break an id path, so two grids on one
    // page would give their rows the same keys under the same seed.
    ui::begin_box(frame, {.id = title, .gap = ui::points(6.0f)});
    ui::begin_box(frame, {.direction = ui::direction_t::row, .gap = ui::points(8.0f)});
    ui::spacer(frame, GRID_LABEL_WIDTH);
    for (uint32_t column = 0; column < PYCO_COUNT_OF(GRID_STATE_NAMES); column++)
    {
        ui::text_muted(frame, GRID_STATE_NAMES[column], {.width = ui::fixed(GRID_COLUMN_WIDTH)});
    }
    ui::end_box(frame);
    for (uint32_t row = 0; row < row_count; row++)
    {
        ui::begin_box(frame, {.key = row + 1, .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center});
        ui::text_muted(frame, rows[row], {.width = ui::fixed(GRID_LABEL_WIDTH)});
        for (uint32_t column = 0; column < PYCO_COUNT_OF(GRID_STATES); column++)
        {
            ui::begin_box(frame, {.key = column + 1, .width = ui::fixed(GRID_COLUMN_WIDTH), .align_y = ui::alignment_t::center});
            ui::push_forced_state(frame, GRID_STATES[column]);
            cell(frame, demo, row, column);
            ui::pop_forced_state(frame);
            ui::end_box(frame);
        }
        ui::end_box(frame);
    }
    ui::end_box(frame);
}

// A case-insensitive subsequence match, the same rule the tree's filter uses: --item "tex"
// finds "Text and layout".
static bool _matches(const char *label, const char *needle)
{
    if (!needle || !*needle)
    {
        return true;
    }
    const char *at = needle;
    for (const char *character = label; *character && *at; character++)
    {
        if (tolower((unsigned char)*character) == tolower((unsigned char)*at))
        {
            at++;
        }
    }
    return *at == 0;
}

// ---- the entries ------------------------------------------------------------------------

static const ui::button_kind_t BUTTON_KINDS[] = {ui::button_kind_t::primary, ui::button_kind_t::secondary, ui::button_kind_t::danger,
                                                 ui::button_kind_t::ghost};
static const char *BUTTON_KIND_NAMES[] = {"Primary", "Secondary", "Danger", "Ghost"};

static void _buttons_cell(ui::builder_t frame, demo_t *demo, uint32_t row, uint32_t column)
{
    PYCO_UNUSED(demo);
    ui::button(frame, ui::format(frame, "Button##%u.%u", row, column), {.kind = BUTTON_KINDS[row]});
}

static void _icon_buttons_cell(ui::builder_t frame, demo_t *demo, uint32_t row, uint32_t column)
{
    PYCO_UNUSED(demo);
    uint32_t index = 0;
    ui::icon_index(ui::builtin_icons(), "pencil", &index);
    ui::icon_button(frame, ui::builtin_icons(), index, ui::format(frame, "Edit##%u.%u", row, column), {.kind = BUTTON_KINDS[row]});
}

static void _icon_only_cell(ui::builder_t frame, demo_t *demo, uint32_t row, uint32_t column)
{
    PYCO_UNUSED(demo);
    uint32_t index = 0;
    ui::icon_index(ui::builtin_icons(), "x", &index);
    ui::icon_button(frame, ui::builtin_icons(), index, ui::format(frame, "##close.%u.%u", row, column), {.kind = BUTTON_KINDS[row]});
}

static void _entry_buttons(ui::builder_t frame, demo_t *demo)
{
    _state_grid(frame, demo, "Buttons", "Four kinds, five states. A kind is a role, not a color: primary is the one main action of a view.",
                BUTTON_KIND_NAMES, PYCO_COUNT_OF(BUTTON_KINDS), _buttons_cell);
    _state_grid(frame, demo, "Icon buttons", "The same face; only what goes inside it differs.", BUTTON_KIND_NAMES, PYCO_COUNT_OF(BUTTON_KINDS),
                _icon_buttons_cell);
    _state_grid(frame, demo, "Icon only", "A label of \"##close\" draws nothing and the button is square: the toolbar and tab-close shape.",
                BUTTON_KIND_NAMES, PYCO_COUNT_OF(BUTTON_KINDS), _icon_only_cell);

    ui::heading(frame, "Split button and button group");
    ui::begin_box(frame, {.direction = ui::direction_t::row, .gap = ui::points(16.0f), .align_y = ui::alignment_t::center});
    ui::split_button(frame, "Build", &demo->split_menu, {.kind = ui::button_kind_t::primary});
    ui::split_button(frame, "Export", &demo->split_menu, {.kind = ui::button_kind_t::secondary}); // the outlined run: its seam is the border
    static const char *segments[] = {"Design", "Code", "Preview"};
    ui::button_group(frame, segments, PYCO_COUNT_OF(segments), &demo->segment);
    ui::end_box(frame);

    ui::heading(frame, "Disabled without a scope");
    _prose(frame, "button_options_t::disabled disables one control: it takes no press and draws disabled.");
    ui::begin_box(frame, {.direction = ui::direction_t::row, .gap = ui::points(12.0f), .align_y = ui::alignment_t::center});
    ui::button(frame, "Enabled##one");
    ui::button(frame, "Disabled##one", {.disabled = true});
    ui::button(frame, "Disabled primary##one", {.kind = ui::button_kind_t::primary, .disabled = true});
    ui::end_box(frame);

    ui::heading(frame, "Links, badges and avatars");
    ui::begin_box(frame, {.direction = ui::direction_t::row, .gap = ui::points(16.0f), .align_y = ui::alignment_t::center});
    ui::link(frame, "Read the documentation");
    ui::push_forced_state(frame, ui::control_state_t::hovered);
    ui::link(frame, "Hovered##link");
    ui::pop_forced_state(frame);
    ui::badge(frame, "neutral", ui::badge_kind_t::neutral);
    ui::badge(frame, "accent", ui::badge_kind_t::accent);
    ui::badge(frame, "ok", ui::badge_kind_t::success);
    ui::badge(frame, "check", ui::badge_kind_t::warning);
    ui::badge(frame, "failed", ui::badge_kind_t::error);
    ui::avatar(frame, "Edin Purkovic");
    ui::avatar(frame, "pyco base");
    ui::end_box(frame);
}

static const char *CHECK_ROW_NAMES[] = {"unchecked", "checked", "radio off", "radio on", "toggle off", "toggle on"};

// The grid is a still picture of every state: the "on" rows are pinned every frame so a click
// in the grid shows the press and not a changed value. The rows below the grid are live.
static void _checks_cell(ui::builder_t frame, demo_t *demo, uint32_t row, uint32_t column)
{
    demo->grid_on[column] = true;
    demo->grid_choice[column] = 1;
    const char *label = ui::format(frame, "Label##%u.%u", row, column);
    switch (row)
    {
    case 0:
        ui::checkbox(frame, label, &demo->grid_off[column]);
        break;
    case 1:
        ui::checkbox(frame, label, &demo->grid_on[column]);
        break;
    case 2:
        ui::radio(frame, label, &demo->grid_choice[column], 0);
        break;
    case 3:
        ui::radio(frame, label, &demo->grid_choice[column], 1);
        break;
    case 4:
        ui::toggle(frame, label, &demo->grid_off[column]);
        break;
    default:
        ui::toggle(frame, label, &demo->grid_on[column]);
        break;
    }
}

static void _entry_checks(ui::builder_t frame, demo_t *demo)
{
    _state_grid(frame, demo, "Checkbox, radio, toggle",
                "Every one is a control row tall with the glyph centred in it, so it lines up with the field beside it.", CHECK_ROW_NAMES,
                PYCO_COUNT_OF(CHECK_ROW_NAMES), _checks_cell);

    ui::heading(frame, "In a row");
    ui::begin_box(frame, {.direction = ui::direction_t::row, .gap = ui::points(20.0f), .align_y = ui::alignment_t::center});
    ui::checkbox(frame, "Shadows", &demo->shadows);
    ui::checkbox(frame, "Reflections", &demo->reflections);
    ui::toggle(frame, "Fog", &demo->fog);
    ui::end_box(frame);

    ui::heading(frame, "One of a set");
    ui::radio(frame, "Nearest", &demo->filtering, 0);
    ui::radio(frame, "Linear", &demo->filtering, 1);
    ui::radio(frame, "Anisotropic", &demo->filtering, 2);
}

static void _entry_icons(ui::builder_t frame, demo_t *demo)
{
    PYCO_UNUSED(demo);
    const shapes::figure_set_t &set = ui::builtin_icons();
    ui::heading(frame, "The built-in set");
    ui::text_muted(frame, ui::format(frame, "%u icons, compiled into the library and rasterised into the text atlas at the size they are drawn.",
                                     ui::icon_count(set)));
    ui::begin_box(frame, {.width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f), .wrap = true});
    for (uint32_t index = 0; index < ui::icon_count(set); index++)
    {
        ui::begin_box(frame, {.key = index + 1,
                              .width = ui::fixed(96.0f),
                              .gap = ui::points(4.0f),
                              .padding = ui::edges(6.0f),
                              .align_x = ui::alignment_t::center});
        ui::icon(frame, set, index, {.size = 24.0f});
        ui::text_muted(frame, ui::icon_name(set, index), {.width = ui::grow(), .truncate = pyco::text::truncate_t::end, .align = pyco::text::align_t::center});
        ui::end_box(frame);
    }
    ui::end_box(frame);

    ui::heading(frame, "At the size of the text beside them");
    ui::begin_box(frame, {.direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center});
    ui::icon(frame, set, "check");
    ui::text(frame, "an icon with no size takes the scope's font size");
    ui::end_box(frame);
}

// **Quick open** with `text::fuzzy_score` and FUZZY_PATH: a few synthetic paths ordered by how well the pattern names
// them, the matched runs lit in `accent` and the score beside each - the file name weighted over the folders, so
// "main" finds main.cpp before the folder called main. A row is plain and lit pieces side by side.
static void _entry_quick_open(ui::builder_t frame, demo_t *demo)
{
    const ui::theme_t &theme = ui::theme(frame);
    static const char *const paths[] = {
        "src/main/domain/main.cpp",
        "src/main/domain/model.h",
        "src/text/boundaries.cpp",
        "docs/text.md",
        "tests/core/run_tests.cpp",
        "examples/design_system/main.cpp",
        "tools/svgc/main.cpp",
        "README.md",
    };
    ui::heading(frame, "Quick open");
    _prose(frame, "text::fuzzy_score with FUZZY_PATH: the file name is weighted over its folders, and the matched runs are lit.");
    ui::search_field(frame, "Pattern##quick_open", demo->quick_open, sizeof(demo->quick_open));
    struct ranked_t
    {
        uint32_t path;
        int32_t score;
        text::match_span_t spans[8];
        uint32_t span_count;
    };
    ranked_t ranked[PYCO_COUNT_OF(paths)] = {};
    uint32_t count = 0;
    for (uint32_t path_index = 0; path_index < PYCO_COUNT_OF(paths); path_index++)
    {
        ranked_t row = {path_index};
        row.score = text::fuzzy_score(string(paths[path_index]), string(demo->quick_open), text::FUZZY_PATH, row.spans, PYCO_COUNT_OF(row.spans), &row.span_count);
        if (row.score == text::FUZZY_NO_MATCH)
        {
            continue;
        }
        uint32_t at = count++;
        while (at > 0 && ranked[at - 1].score < row.score) // the best first; equal scores keep the list's order
        {
            ranked[at] = ranked[at - 1];
            at--;
        }
        ranked[at] = row;
    }
    ui::begin_box(frame, {.id = "quick_open_rows", .width = ui::percent(0.75f), .gap = ui::points(4.0f)});
    for (uint32_t row_index = 0; row_index < count; row_index++)
    {
        const ranked_t &row = ranked[row_index];
        const char *path = paths[row.path];
        ui::begin_box(frame, {.id = ui::format(frame, "row%u", row.path), .width = ui::grow(), .direction = ui::direction_t::row});
        uint32_t at = 0;
        for (uint32_t span = 0; span <= row.span_count; span++)
        {
            uint32_t begin = span < row.span_count ? row.spans[span].begin : (uint32_t)strlen(path);
            if (begin > at)
            {
                ui::text(frame, ui::format(frame, "%.*s", (int)(begin - at), path + at));
            }
            if (span < row.span_count)
            {
                ui::text_colored(frame, theme.accent, ui::format(frame, "%.*s", (int)(row.spans[span].end - begin), path + begin));
                at = row.spans[span].end;
            }
        }
        ui::text_muted(frame, ui::format(frame, "   %d", row.score));
        ui::end_box(frame);
    }
    if (!count)
    {
        ui::text_muted(frame, "No path matches.");
    }
    ui::end_box(frame);
}

static void _entry_text(ui::builder_t frame, demo_t *demo)
{
    const ui::theme_t &theme = ui::theme(frame);

    ui::heading(frame, "Text");
    ui::text(frame, "text: the page's own color, at the theme's size.");
    ui::text_muted(frame, "text_muted: descriptions, secondary labels, units.");
    ui::text_disabled(frame, "text_disabled: a control that cannot be used.");
    ui::text_colored(frame, theme.link, "text_colored: any color the caller names.");

    ui::heading(frame, "Wrapping");
    ui::begin_box(frame, {.width = ui::percent(0.6f), .gap = ui::points(6.0f)});
    ui::text_wrapped(frame,
                     "text_wrapped grows to the width it is given and breaks between words. The solver measures every "
                     "element before it places any, so the break is against this frame's width and never last frame's - "
                     "resize the window and the paragraph reflows on the same frame.");
    ui::end_box(frame);

    ui::heading(frame, "Separators");
    _prose(frame, "A rule runs across the parent's direction and is one device pixel at any scale.");
    ui::separator(frame);
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::fixed(28.0f), .direction = ui::direction_t::row, .gap = ui::points(12.0f), .align_y = ui::alignment_t::center});
    ui::text(frame, "left");
    ui::separator(frame);
    ui::text(frame, "middle");
    ui::separator(frame);
    ui::text(frame, "right");
    ui::end_box(frame);

    ui::heading(frame, "Boxes");
    ui::text_muted(frame, "fit, fixed, grow and percent on one row.");
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::fixed(48.0f), .direction = ui::direction_t::row, .gap = ui::points(8.0f)});
    static const struct
    {
        const char *label;
        ui::extent_t width;
    } widths[] = {
        {"fit", ui::fit()},
        {"fixed 90", ui::fixed(90.0f)},
        {"grow", ui::grow()},
        {"grow 2", ui::grow(2.0f)},
        {"20 %", ui::percent(0.2f)},
    };
    for (uint32_t index = 0; index < PYCO_COUNT_OF(widths); index++)
    {
        ui::begin_box(frame, {.width = widths[index].width,
                              .height = ui::grow(),
                              .padding = ui::edges(8.0f, 6.0f),
                              .align_x = ui::alignment_t::center,
                              .align_y = ui::alignment_t::center,
                              .style = {.fill = ui::solid(theme.surface), .corner_radius = ui::corners(theme.corner_radius)}});
        ui::text(frame, widths[index].label);
        ui::end_box(frame);
    }
    ui::end_box(frame);

    _entry_quick_open(frame, demo);
}

static void _fields_cell(ui::builder_t frame, demo_t *demo, uint32_t row, uint32_t column)
{
    PYCO_UNUSED(row);
    ui::text_field(frame, ui::format(frame, "##state%u", column), demo->states[column], sizeof(demo->states[column]),
                   {.placeholder = "Placeholder", .width = 100.0f});
}

static void _entry_fields(ui::builder_t frame, demo_t *demo)
{
    static const char *rows[] = {"text_field"};
    _state_grid(frame, demo, "Every state", nullptr, rows, PYCO_COUNT_OF(rows), _fields_cell);

    ui::heading(frame, "Decorations");
    _prose(frame, "An icon, a prefix, a suffix and a clear button are options on the one field, never a component each.");
    ui::begin_box(frame, {.id = "decorated", .width = ui::percent(0.75f), .gap = ui::points(8.0f)});
    ui::text_field(frame, "Name", demo->name, sizeof(demo->name), {.placeholder = "Ada Lovelace"});
    ui::search_field(frame, "Search##field", demo->search, sizeof(demo->search));
    ui::text_field(frame, "Site", demo->url, sizeof(demo->url), {.leading_text = "https://", .placeholder = "example.com"});
    ui::text_field(frame, "Mass", demo->weight, sizeof(demo->weight), {.trailing_text = "kg", .width = 160.0f});
    ui::text_field(frame, "Password", demo->secret, sizeof(demo->secret), {.placeholder = "at least 8 characters", .password = true});
    ui::end_box(frame);

    ui::heading(frame, "States that are not the pointer's");
    ui::begin_box(frame, {.id = "states", .width = ui::percent(0.75f), .gap = ui::points(8.0f)});
    ui::text_field(frame, "Invalid", demo->invalid, sizeof(demo->invalid), {.invalid = true});
    ui::field_message(frame, ui::field_message_kind_t::error, "A name is required.");
    ui::text_field(frame, "Read only", demo->name, sizeof(demo->name), {.read_only = true});
    ui::field_message(frame, ui::field_message_kind_t::hint, "Read-only keeps its text at full strength and can still be selected and copied.");
    ui::text_field(frame, "Mixed", demo->name, sizeof(demo->name), {.mixed = true});
    ui::text_field(frame, "Disabled##field", demo->name, sizeof(demo->name), {.disabled = true});
    ui::text_field(frame, "Accent", demo->name, sizeof(demo->name), {.accent_line = ui::theme(frame).success});
    ui::end_box(frame);
}

static void _entry_text_areas(ui::builder_t frame, demo_t *demo)
{
    ui::heading(frame, "Text area");
    ui::text_muted(frame, "The same frame with rows instead of a row.");
    _prose(frame, "Enter is a newline here rather than a commit, and the value scrolls inside the frame.");
    ui::begin_box(frame, {.id = "areas", .width = ui::percent(0.75f), .gap = ui::points(10.0f)});
    ui::text_area(frame, "Notes", demo->notes, sizeof(demo->notes), {.placeholder = "Anything worth remembering"});
    ui::text_area(frame, "Wrapped", demo->wrapped, sizeof(demo->wrapped), {.rows = 4, .wrap = true});
    ui::end_box(frame);

    ui::heading(frame, "Scrolling");
    _prose(frame, "More rows than it shows: the wheel, the thumb and the clip are the core's, as for any scroll container.");
    ui::begin_box(frame, {.id = "scrolling", .width = ui::percent(0.75f), .gap = ui::points(10.0f)});
    ui::text_area(frame, "Long", demo->scrolling, sizeof(demo->scrolling), {.rows = 3, .wrap = true});
    ui::end_box(frame);

    ui::heading(frame, "Growing with its content");
    _prose(frame, "Between `rows` and `maximum_rows` it follows the text, keeping one empty row past it, and scrolls at the cap.");
    ui::begin_box(frame, {.id = "growing", .width = ui::percent(0.75f), .gap = ui::points(10.0f)});
    ui::text_area(frame, "Description", demo->growing, sizeof(demo->growing), {.rows = 2, .maximum_rows = 8, .wrap = true});
    ui::end_box(frame);

    ui::heading(frame, "Submitting");
    char chord[32] = {};
    application::chord_label(application::key_t::enter, application::MODIFIER_COMMAND, chord, sizeof(chord));
    _prose(frame, ui::format(frame, "%s is the box's submit - a message's send, a commit's commit: `submitted`, and no newline. Enter is still one.", chord));
    ui::begin_box(frame, {.id = "submitting", .width = ui::percent(0.75f), .gap = ui::points(10.0f)});
    ui::field_event_t sent = ui::text_area(frame, "Message", demo->message, sizeof(demo->message), {.placeholder = "Message", .rows = 2, .maximum_rows = 8, .wrap = true});
    if (sent.submitted && demo->message[0])
    {
        snprintf(demo->submitted, sizeof(demo->submitted), "%s", demo->message);
        demo->message[0] = 0;
    }
    ui::text_muted(frame, demo->submitted[0] ? ui::format(frame, "Submitted: %s", demo->submitted) : "Nothing submitted yet.");
    ui::end_box(frame);

    ui::heading(frame, "States that are not the pointer's");
    ui::begin_box(frame, {.id = "states", .width = ui::percent(0.75f), .gap = ui::points(10.0f)});
    ui::text_area(frame, "Tab indents", demo->code, sizeof(demo->code), {.rows = 3, .tab_indents = true});
    ui::field_message(frame, ui::field_message_kind_t::hint, "Tab inserts an indent here; everywhere else it moves to the next control.");
    ui::text_area(frame, "Read only", demo->notes, sizeof(demo->notes), {.rows = 3, .wrap = true, .read_only = true});
    ui::text_area(frame, "Invalid", demo->code, sizeof(demo->code), {.rows = 2, .invalid = true});
    ui::text_area(frame, "Disabled##area", demo->notes, sizeof(demo->notes), {.rows = 2, .wrap = true, .disabled = true});
    ui::end_box(frame);
}

static void _numbers_cell(ui::builder_t frame, demo_t *demo, uint32_t row, uint32_t column)
{
    PYCO_UNUSED(row);
    ui::number_field(frame, ui::format(frame, "##state%u", column), &demo->states_number[column], {.step = 0.1, .unit = "m", .width = 100.0f});
}

static void _entry_numbers(ui::builder_t frame, demo_t *demo)
{
    static const char *rows[] = {"number_field"};
    _state_grid(frame, demo, "Every state", nullptr, rows, PYCO_COUNT_OF(rows), _numbers_cell);

    ui::heading(frame, "Drag it to feel the value, click it to type one");
    _prose(frame, "The pointer is grabbed for the scrub, so it travels as far as the value needs; shift is fine, control is coarse.");
    ui::begin_box(frame, {.id = "numbers", .width = ui::percent(0.6f), .gap = ui::points(8.0f)});
    ui::number_field(frame, "Exposure", &demo->exposure, {.step = 0.1, .unit = "EV"});
    ui::number_field(frame, "Roughness", &demo->roughness, {.minimum = 0.0, .maximum = 1.0, .step = 0.01});
    ui::number_field(frame, "Samples", &demo->samples, {.minimum = 1.0, .maximum = 4096.0, .steppers = true});
    ui::number_field(frame, "Frequency", &demo->frequency, {.decimals = 2, .unit = "Hz", .steppers = true});
    ui::end_box(frame);

    ui::heading(frame, "Two to four of them on one row");
    _prose(frame, "Each component is a number field with its axis color down its edge; the run is one shape.");
    ui::begin_box(frame, {.id = "vectors", .width = ui::percent(0.6f), .gap = ui::points(8.0f)});
    ui::vector_field(frame, "Position", &demo->position, {.step = 0.1});
    ui::vector_field(frame, "Scale", &demo->scaling, {.step = 0.01, .uniform = true});
    ui::field_message(frame, ui::field_message_kind_t::hint, "The lock carries the other components by the same ratio.");
    ui::vector_field(frame, "Tiling", &demo->tiling, {.minimum = 1.0, .maximum = 64.0, .step = 1.0});
    ui::end_box(frame);

    ui::heading(frame, "A run of controls as one shape");
    _prose(frame, "begin_input_group: no gap, one outline, a hairline on each seam - the members are the ordinary controls.");
    ui::begin_box(frame, {.id = "group", .width = ui::percent(0.6f), .direction = ui::direction_t::row, .gap = ui::points(8.0f), .align_y = ui::alignment_t::center});
    ui::begin_input_group(frame, {.id = "path group"});
    // No width on either: the run grows into the room it is given and the field grows inside it,
    // which is how a group is written when the row's width is the thing that decides it.
    ui::text_field(frame, "##path", demo->path, sizeof(demo->path), {.placeholder = "/textures"});
    ui::button(frame, "Browse", {.kind = ui::button_kind_t::secondary});
    ui::end_input_group(frame);
    ui::end_box(frame);

    ui::heading(frame, "States that are not the pointer's");
    ui::begin_box(frame, {.id = "states", .width = ui::percent(0.6f), .gap = ui::points(8.0f)});
    ui::number_field(frame, "Typed only", &demo->bounded, {.step = 1.0, .text_only = true});
    ui::field_message(frame, ui::field_message_kind_t::hint, "text_only never scrubs: a port number or a seed is typed, not felt.");
    ui::number_field(frame, "Read only", &demo->exposure, {.step = 0.1, .unit = "EV", .read_only = true});
    ui::number_field(frame, "Mixed", &demo->exposure, {.step = 0.1, .mixed = true});
    ui::number_field(frame, "Invalid", &demo->exposure, {.step = 0.1, .invalid = true});
    ui::number_field(frame, "Disabled##number", &demo->exposure, {.step = 0.1, .disabled = true});
    ui::end_box(frame);
}

static const char *PROJECTIONS[] = {"Perspective", "Orthographic", "Isometric"};
static const char *COMPRESSIONS[] = {"None", "BC7", "BC5 (normal maps)", "ASTC 4x4", "ASTC 8x8"};
static const char *SAMPLE_RATES[] = {"44.1 kHz", "48 kHz", "96 kHz", "192 kHz"};

static void _dropdown_cell(ui::builder_t frame, demo_t *demo, uint32_t row, uint32_t column)
{
    PYCO_UNUSED(row);
    ui::dropdown(frame, ui::format(frame, "##state%u", column), PROJECTIONS, PYCO_COUNT_OF(PROJECTIONS), &demo->projection, 100.0f);
}

// The rows a File menu holds: icons in the gutter, accelerators on the trailing edge, a plain
// rule, a titled group, and two rows that carry a check instead of an icon.
static void _file_menu(ui::builder_t frame, demo_t *demo)
{
    uint32_t index = 0;
    ui::icon_index(ui::builtin_icons(), "file", &index);
    ui::menu_item(frame, ui::builtin_icons(), index, "New", "Cmd N");
    ui::icon_index(ui::builtin_icons(), "folder-open", &index);
    ui::menu_item(frame, ui::builtin_icons(), index, "Open...", "Cmd O");
    ui::icon_index(ui::builtin_icons(), "copy", &index);
    ui::menu_item(frame, ui::builtin_icons(), index, "Duplicate", "Cmd D");
    ui::menu_separator(frame);
    // No icons on these two: the gutter is reserved all the same, which is what keeps the
    // labels of a mixed menu in one column.
    ui::menu_item(frame, "Import", "Cmd I");
    ui::menu_item(frame, "Export as...", "Shift Cmd E");
    ui::menu_separator(frame, "View");
    if (ui::menu_item(frame, "Word wrap", nullptr, demo->word_wrap))
    {
        demo->word_wrap = !demo->word_wrap;
    }
    if (ui::menu_item(frame, "Minimap", nullptr, demo->minimap))
    {
        demo->minimap = !demo->minimap;
    }
    ui::menu_separator(frame);
    ui::icon_index(ui::builtin_icons(), "trash", &index);
    ui::menu_item(frame, ui::builtin_icons(), index, "Close window", "Cmd W");
}

static void _entry_menus(ui::builder_t frame, demo_t *demo)
{
    static const char *rows[] = {"dropdown"};
    _state_grid(frame, demo, "Every state", nullptr, rows, PYCO_COUNT_OF(rows), _dropdown_cell);

    ui::heading(frame, "A menu is a floating layer");
    _prose(frame, "It is placed against the control that opened it, flips side and alignment as the room runs out, and scrolls when it is capped.");
    ui::begin_box(frame, {.id = "menus", .direction = ui::direction_t::row, .gap = ui::points(8.0f)});
    if (ui::button(frame, "File", {.kind = ui::button_kind_t::secondary}))
    {
        ui::open_popup(frame, "file menu");
    }
    // A headless run can never press a button, so --open menu asks for the same layer once, from
    // the same place: the call has to follow the control it anchors to.
    if (demo->stage_open && !demo->staged && strcmp(demo->stage_open, "menu") == 0)
    {
        demo->staged = true;
        ui::open_popup(frame, "file menu");
    }
    if (ui::begin_popup(frame, "file menu"))
    {
        _file_menu(frame, demo);
        ui::end_popup(frame);
    }
    if (ui::button(frame, "Edit", {.kind = ui::button_kind_t::secondary}))
    {
        ui::open_popup(frame, "edit menu");
    }
    if (ui::begin_popup(frame, "edit menu"))
    {
        ui::menu_item(frame, "Undo", "Cmd Z");
        ui::menu_item(frame, "Redo", "Shift Cmd Z");
        ui::menu_separator(frame);
        ui::menu_item(frame, "Cut", "Cmd X");
        ui::menu_item(frame, "Copy", "Cmd C");
        ui::menu_item(frame, "Paste", "Cmd V");
        ui::end_popup(frame);
    }
    ui::end_box(frame);

    ui::heading(frame, "A context menu opens where the pointer is");
    // An item, not a box: a context menu belongs to an item, because "was this right-clicked"
    // is an item's report and nothing else in the core answers it.
    ui::begin_item(frame,
                   {.id = "context",
                    .width = ui::percent(0.6f),
                    .height = ui::fixed(72.0f),
                    .align_x = ui::alignment_t::center,
                    .align_y = ui::alignment_t::center,
                    .style = {.fill = ui::solid(ui::theme(frame).background_recessed),
                              .border = ui::solid(ui::theme(frame).border),
                              .border_width = ui::pixels(1.0f),
                              .corner_radius = ui::corners(ui::theme(frame).corner_radius)}},
                   {.buttons = ui::POINTER_BUTTON_LEFT | ui::POINTER_BUTTON_RIGHT});
    ui::text_muted(frame, "Right-click anywhere in here");
    ui::end_box(frame);
    if (ui::begin_context_menu(frame, "surface menu"))
    {
        ui::menu_item(frame, "Frame selection", "F");
        ui::menu_item(frame, "Isolate", "Shift I");
        ui::menu_separator(frame);
        ui::menu_item(frame, "Delete", "Del");
        ui::end_popup(frame);
    }

    ui::heading(frame, "A dropdown is a field with a list behind it");
    _prose(frame, "The list is never narrower than the control, and a row spans it however short its own label is.");
    ui::begin_box(frame, {.id = "dropdowns", .width = ui::percent(0.6f), .gap = ui::points(8.0f)});
    ui::dropdown(frame, "Projection", PROJECTIONS, PYCO_COUNT_OF(PROJECTIONS), &demo->projection);
    ui::dropdown(frame, "Compression", COMPRESSIONS, PYCO_COUNT_OF(COMPRESSIONS), &demo->compression);
    // The open-ended form: the rows are the caller's, so they can carry icons and a heading.
    if (ui::begin_dropdown(frame, "Sample rate", SAMPLE_RATES[demo->sample_rate]))
    {
        ui::menu_separator(frame, "Studio");
        for (uint32_t rate = 0; rate < PYCO_COUNT_OF(SAMPLE_RATES); rate++)
        {
            if (ui::menu_item(frame, SAMPLE_RATES[rate], nullptr, rate == demo->sample_rate))
            {
                demo->sample_rate = rate;
            }
        }
        ui::end_dropdown(frame);
    }
    ui::end_box(frame);

    ui::heading(frame, "In a run, and disabled");
    ui::begin_box(frame, {.id = "group", .width = ui::percent(0.6f), .gap = ui::points(8.0f)});
    ui::begin_input_group(frame, {.id = "rate group"});
    ui::number_field(frame, "##bitrate", &demo->bounded, {.minimum = 1.0, .maximum = 512.0, .step = 1.0, .width = 120.0f});
    ui::dropdown(frame, "##unit", SAMPLE_RATES, PYCO_COUNT_OF(SAMPLE_RATES), &demo->sample_rate, 130.0f);
    ui::end_input_group(frame);
    ui::push_forced_state(frame, ui::control_state_t::disabled);
    ui::dropdown(frame, "Disabled", COMPRESSIONS, PYCO_COUNT_OF(COMPRESSIONS), &demo->compression);
    ui::pop_forced_state(frame);
    ui::end_box(frame);
}

static const char *MATERIALS[] = {"Brushed brass", "Polished brass", "Anodised aluminium", "Rusted iron", "Cast iron",
                                  "Carbon fibre", "Oak", "Walnut", "Marble", "Frosted glass"};
static const char *ENGINES[] = {"Vulkan", "Metal", "Direct3D 12", "WebGPU"};

// A palette an app hands the picker: its brand colors, or a scene's materials.
static const pyco::color_t PALETTE[] = {
    pyco::color_rgb8(0xE5, 0x39, 0x35), pyco::color_rgb8(0xF5, 0x7C, 0x00), pyco::color_rgb8(0xFD, 0xD8, 0x35), pyco::color_rgb8(0x43, 0xA0, 0x47),
    pyco::color_rgb8(0x1E, 0x88, 0xE5), pyco::color_rgb8(0x5E, 0x35, 0xB1), pyco::color_rgb8(0xD8, 0x1B, 0x60), pyco::color_rgb8(0x6D, 0x4C, 0x41),
    pyco::color_rgb8(0x26, 0x26, 0x26), pyco::color_rgb8(0x9E, 0x9E, 0x9E), pyco::color_rgb8(0xEE, 0xEE, 0xEE), pyco::color_rgb8(0xFF, 0xFF, 0xFF, 0x60)};

static void _picker_cell(ui::builder_t frame, demo_t *demo, uint32_t row, uint32_t column)
{
    if (row == 0)
    {
        ui::combo_field(frame, ui::format(frame, "##combo%u", column), demo->states[column], sizeof(demo->states[column]), ENGINES,
                        PYCO_COUNT_OF(ENGINES), {.placeholder = "Engine", .width = 108.0f});
        return;
    }
    ui::color_field(frame, ui::format(frame, "##color%u", column), &demo->tint, {.width = 108.0f});
}

static void _entry_pickers(ui::builder_t frame, demo_t *demo)
{
    static const char *rows[] = {"combo_field", "color_field"};
    _state_grid(frame, demo, "Every state", nullptr, rows, PYCO_COUNT_OF(rows), _picker_cell);

    ui::heading(frame, "One of these, or something of your own");
    _prose(frame, "Typing filters the list and opens it; Down walks it, Enter takes the row, Escape closes it without touching the text.");
    ui::begin_box(frame, {.id = "combos", .width = ui::percent(0.6f), .gap = ui::points(8.0f)});
    if (demo->stage_open && !demo->staged && strcmp(demo->stage_open, "combo") == 0)
    {
        demo->staged = true;
        ui::open(frame, ui::child_id(ui::id(frame, "Material"), "list"),
                 {.kind = ui::layer_kind_t::menu, .anchor_id = ui::id(frame, "Material"), .placement = {.gap = 4.0f}, .focus = ui::layer_focus_t::leave});
    }
    ui::combo_field(frame, "Material", demo->material, sizeof(demo->material), MATERIALS, PYCO_COUNT_OF(MATERIALS));
    ui::combo_field(frame, "Backend", demo->engine, sizeof(demo->engine), ENGINES, PYCO_COUNT_OF(ENGINES), {.placeholder = "Pick one"});
    ui::end_box(frame);

    ui::heading(frame, "A color, picked rather than typed");
    _prose(frame, "The swatch opens the whole picker and there is no chevron - its zone is the control's full height from the leading edge, lit under the pointer. `model` shapes the field too: Glow below is `rgb`, which draws the picker's own channel run so a channel is scrubbed and typed here exactly as in the layer; `hex` is the one-slot form a narrow row asks for. The picker: a saturation / value square, a hue strip, an alpha strip, before and after, and the channels in any model.");
    ui::begin_box(frame, {.id = "colors", .width = ui::percent(0.6f), .gap = ui::points(8.0f)});
    // A headless run cannot press a chevron, so --open color asks for the same layer once, by the
    // name the field gives it: the field's own id with "picker" one level under it.
    if (demo->stage_open && !demo->staged && strcmp(demo->stage_open, "color") == 0)
    {
        demo->staged = true;
        ui::open(frame, ui::child_id(ui::id(frame, "Tint"), "picker"),
                 {.kind = ui::layer_kind_t::popup, .anchor_id = ui::id(frame, "Tint"), .placement = {.gap = 4.0f}});
    }
    ui::color_field(frame, "Tint", &demo->tint, {.swatches = PALETTE, .swatch_count = PYCO_COUNT_OF(PALETTE)});
    ui::color_field(frame, "Glow", &demo->glow, {.alpha = true, .model = ui::color_model_t::rgb, .swatches = PALETTE, .swatch_count = PYCO_COUNT_OF(PALETTE)});
    ui::color_field(frame, "Locked", &demo->tint, {.read_only = true});
    ui::color_field(frame, "No popup", &demo->tint, {.no_popup = true});
    ui::end_box(frame);

    ui::heading(frame, "The picker itself, in place");
    _prose(frame, "The same component a color field opens: a tool with the room puts it in a panel.");
    ui::begin_box(frame, {.id = "inline", .direction = ui::direction_t::row, .gap = ui::points(16.0f)});
    ui::color_picker(frame, "##inline", &demo->inline_color, {.alpha = true, .swatches = PALETTE, .swatch_count = PYCO_COUNT_OF(PALETTE)});
    ui::color_picker(frame, "##inline hsl", &demo->glow,
                     {.alpha = true, .model = ui::color_model_t::hsl, .previous = &demo->inline_color});
    ui::end_box(frame);
}

static const ui::date_range_preset_t RANGE_PRESETS[] = {
    {"Last 7 days", pyco::date(2026, 8, 31), pyco::date(2026, 9, 6)},
    {"This month", pyco::date(2026, 9, 1), pyco::date(2026, 9, 30)},
    {"Last quarter", pyco::date(2026, 4, 1), pyco::date(2026, 6, 30)},
    {"This year", pyco::date(2026, 1, 1), pyco::date(2026, 12, 31)},
};

static void _date_cell(ui::builder_t frame, demo_t *demo, uint32_t row, uint32_t column)
{
    PYCO_UNUSED(column);
    if (row == 0)
    {
        ui::date_field(frame, ui::format(frame, "##date%u", column), &demo->due, {.width = 104.0f, .no_calendar = true});
        return;
    }
    ui::time_field(frame, ui::format(frame, "##time%u", column), &demo->reminder, {.step = 30, .width = 104.0f, .list = true});
}

static void _entry_dates(ui::builder_t frame, demo_t *demo)
{
    static const char *rows[] = {"date_field", "time_field"};
    _state_grid(frame, demo, "Every state", nullptr, rows, PYCO_COUNT_OF(rows), _date_cell);

    ui::heading(frame, "Typed segment by segment, picked from a calendar");
    _prose(frame, "A digit fills the part the caret is in and moves on; the arrows step it, Home and End go to the ends, and Alt + arrow opens the picker.");
    _prose(frame, "The calendar and the clock are the doors, lit under the pointer - so there is no chevron, and a field with no picker draws no mark at all.");
    ui::begin_box(frame, {.id = "dates", .width = ui::percent(0.6f), .gap = ui::points(8.0f)});
    if (demo->stage_open && !demo->staged && strcmp(demo->stage_open, "calendar") == 0)
    {
        demo->staged = true;
        ui::open(frame, ui::child_id(ui::id(frame, "Due"), "picker"),
                 {.kind = ui::layer_kind_t::popup, .anchor_id = ui::id(frame, "Due"), .placement = {.gap = 4.0f}, .focus = ui::layer_focus_t::leave});
    }
    ui::date_field(frame, "Due", &demo->due, {.today_button = true, .clear_button = true});
    ui::date_field(frame, "Written", &demo->due, {.format = "dddd, D MMMM YYYY", .adjacent_days = true, .week_numbers = true});
    if (demo->stage_open && !demo->staged && strcmp(demo->stage_open, "times") == 0)
    {
        demo->staged = true;
        ui::open(frame, ui::child_id(ui::id(frame, "Reminder"), "picker"),
                 {.kind = ui::layer_kind_t::popup, .anchor_id = ui::id(frame, "Reminder"), .placement = {.gap = 4.0f}, .focus = ui::layer_focus_t::leave});
    }
    ui::time_field(frame, "Reminder", &demo->reminder, {.hour12 = true, .step = 15, .list = true, .clear_button = true});
    ui::datetime_field(frame, "Starts", &demo->reminder, {.hour12 = true, .step = 15, .today_button = true, .time_list = true});
    ui::end_box(frame);

    ui::heading(frame, "A span, both ends in one field");
    _prose(frame, "The caret walks across the separator; picking runs start-then-end and the grid previews the span as the pointer moves.");
    _prose(frame, "Two dates mean two marks: the calendars are segments of the run, one before each end, and both open the picker.");
    ui::begin_box(frame, {.id = "ranges", .width = ui::percent(0.6f), .gap = ui::points(8.0f)});
    if (demo->stage_open && !demo->staged && strcmp(demo->stage_open, "range") == 0)
    {
        demo->staged = true;
        ui::open(frame, ui::child_id(ui::id(frame, "Reporting period"), "picker"),
                 {.kind = ui::layer_kind_t::popup, .anchor_id = ui::id(frame, "Reporting period"), .placement = {.gap = 4.0f}, .focus = ui::layer_focus_t::leave});
    }
    ui::date_range_field(frame, "Reporting period", &demo->span_start, &demo->span_end,
                         {.presets = RANGE_PRESETS, .preset_count = PYCO_COUNT_OF(RANGE_PRESETS), .today_button = true, .clear_button = true});
    ui::end_box(frame);

    ui::heading(frame, "The calendar itself, in place");
    _prose(frame, "The header button zooms out - month, year, decade, century - and a cell zooms back in, so any month is three presses away.");
    ui::begin_box(frame, {.id = "inline", .direction = ui::direction_t::row, .gap = ui::points(16.0f)});
    ui::calendar(frame, "##calendar", &demo->inline_day, {.week_start = pyco::weekday_t::monday, .week_numbers = true, .adjacent_days = true, .today_button = true});
    ui::calendar(frame, "##months", &demo->inline_day, {.initial_view = ui::calendar_view_t::months});
    ui::end_box(frame);
}

// Group 7. A tooltip is a floating layer of the `tooltip` kind anchored to the element before it:
// never hit, never focused, and gone the moment nobody asks for it again. The delay is measured
// against `hovered`, so it belongs to the control the call follows and not only to whatever part
// of it the pointer is over - and a forced `hovered` scope shows one without a pointer, which is
// how the three below are pictured in a headless screenshot.
static void _entry_tooltips(ui::builder_t frame, demo_t *demo)
{
    // A pointer at the anchor is the theme's (`tooltip_arrow`, points, 0 in every preset), not a
    // per-call option: an interface's tooltips either point or they do not. The core draws it,
    // because only the solve knows the side the placement resolved to after a flip and where the
    // anchor ended up along that edge once the sheet was clamped into the window - so it follows
    // a tooltip round to whichever side it lands on, and a component could not draw it at all.
    ui::heading(frame, "A pointer at the anchor");
    _prose(frame, "theme_t::tooltip_arrow. Turn it off and every sheet below loses its point - the placement is unchanged, only the gap stops being spanned.");
    if (ui::checkbox(frame, "Draw the arrow", &demo->tooltip_arrow))
    {
        ui::theme_t tokens = ui::theme(ui::context(frame));
        tokens.tooltip_arrow = demo->tooltip_arrow ? 5.0f : 0.0f;
        ui::set_theme(ui::context(frame), tokens);
    }

    ui::heading(frame, "On the control it follows");
    _prose(frame, "Rest the pointer on one of these. The sheet is centred under the control, flips above when there is no room, and is clamped into the window.");
    ui::begin_box(frame, {.id = "live", .direction = ui::direction_t::row, .gap = ui::points(12.0f), .align_y = ui::alignment_t::center});
    uint32_t index = 0;
    ui::icon_index(ui::builtin_icons(), "file", &index);
    ui::icon_button(frame, ui::builtin_icons(), index, "##save", {.tooltip = "Save the document"});
    ui::icon_index(ui::builtin_icons(), "copy", &index);
    ui::icon_button(frame, ui::builtin_icons(), index, "##copy", {.tooltip = "Copy the selection"});
    ui::icon_index(ui::builtin_icons(), "trash", &index);
    ui::icon_button(frame, ui::builtin_icons(), index, "##delete", {.kind = ui::button_kind_t::danger, .tooltip = "Delete the selection, with no undo"});
    ui::button(frame, "Publish", {.kind = ui::button_kind_t::primary, .tooltip = "Uploads the build to the release channel, tags the commit and writes the changelog entry"});
    // A composite control's run is a box and only an item is ever hovered, so the option is on
    // each half: either one shows it, centred under the half the pointer is on.
    ui::split_button(frame, "Run", &demo->split_menu, {.kind = ui::button_kind_t::secondary, .tooltip = "Run the current target"});
    ui::end_box(frame);

    ui::heading(frame, "Forced, so a picture can show one");
    _prose(frame, "push_forced_state(hovered) shows a tooltip with no pointer at all - the same escape every other state in the set keeps.");
    ui::begin_box(frame, {.id = "forced", .direction = ui::direction_t::row, .gap = ui::points(260.0f), .align_y = ui::alignment_t::center});
    ui::push_forced_state(frame, ui::control_state_t::hovered);
    ui::button(frame, "Rebuild", {.kind = ui::button_kind_t::secondary, .tooltip = "Rebuild the project"});
    ui::pop_forced_state(frame);
    ui::push_forced_state(frame, ui::control_state_t::hovered);
    ui::button(frame, "Discard", {.kind = ui::button_kind_t::danger, .tooltip = "Throws the changes away. This one is long enough that the sheet wraps it at a readable measure instead of at the window's edge."});
    ui::pop_forced_state(frame);
    ui::end_box(frame);

    ui::spacer(frame, 96.0f); // the room the two sheets above are drawn into

    ui::heading(frame, "Beside its anchor");
    ui::text_wrapped(frame, "tooltip_options_t::side is a preference - the core still flips one that would leave the window. An actionbar rail uses it, since below would put the sheet over the next item down.", {.style = {.text = ui::solid(ui::theme(frame).text_muted)}});
    ui::begin_box(frame, {.id = "beside", .direction = ui::direction_t::row, .gap = ui::points(12.0f), .align_y = ui::alignment_t::center});
    ui::icon_index(ui::builtin_icons(), "folder", &index);
    ui::push_forced_state(frame, ui::control_state_t::hovered);
    ui::icon_button(frame, ui::builtin_icons(), index, "##explorer", {.kind = ui::button_kind_t::secondary});
    ui::tooltip(frame, "Explorer", {.side = ui::side_t::right});
    ui::pop_forced_state(frame);
    ui::end_box(frame);

    ui::heading(frame, "More than a line");
    _prose(frame, "begin_tooltip / end_tooltip takes whatever goes in it: a title over a description, a shortcut, a swatch.");
    ui::begin_box(frame, {.id = "open ended", .direction = ui::direction_t::row, .gap = ui::points(12.0f), .align_y = ui::alignment_t::center});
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
    ui::spacer(frame, 84.0f);
}

// Group 8. A modal is a `modal`-kind layer whose root is the *window*: the sheet is centred in
// it and the dimmed page behind it is an item, which is what makes `dismiss_on_backdrop` an
// ordinary press. Escape and Enter are declared on the sheet and only while nothing is open on
// top of it, so a dropdown or a nested modal inside a dialog takes them first.
static void _entry_dialogs(ui::builder_t frame, demo_t *demo)
{
    ui::heading(frame, "The two ready-made dialogs");
    _prose(frame, "confirm_dialog and prompt_dialog are begin_modal + copy + dialog_buttons: `none` until the question is answered.");
    ui::begin_box(frame, {.id = "dialogs", .direction = ui::direction_t::row, .gap = ui::points(12.0f), .align_y = ui::alignment_t::center});
    if (ui::button(frame, "Confirm", {.kind = ui::button_kind_t::secondary}))
    {
        ui::open_modal(frame, "discard");
    }
    if (ui::button(frame, "Ask for a name", {.kind = ui::button_kind_t::secondary}))
    {
        ui::open_modal(frame, "rename");
    }
    if (ui::button(frame, "A dialog with a menu in it", {.kind = ui::button_kind_t::secondary}))
    {
        ui::open_modal(frame, "export");
    }
    if (demo->answered)
    {
        ui::text_muted(frame, demo->answered);
    }
    ui::end_box(frame);

    // A headless run can never press a button, so --open dialog|prompt|nested asks for the same
    // modal once, from the same place.
    if (demo->stage_open && !demo->staged)
    {
        if (strcmp(demo->stage_open, "dialog") == 0)
        {
            demo->staged = true;
            ui::open_modal(frame, "discard");
        }
        else if (strcmp(demo->stage_open, "prompt") == 0)
        {
            demo->staged = true;
            ui::open_modal(frame, "rename");
        }
        else if (strcmp(demo->stage_open, "nested") == 0)
        {
            demo->staged = true; // the dialog stacked on this one is staged from inside it, below
            ui::open_modal(frame, "export");
        }
    }

    ui::dialog_result_t discard = ui::confirm_dialog(frame, "discard",
                                                     {.title = "Discard changes?",
                                                      .message = "The three edits made since the last save will be thrown away. This cannot be undone.",
                                                      .accept_label = "Discard",
                                                      .accept_kind = ui::button_kind_t::danger});
    if (discard != ui::dialog_result_t::none)
    {
        demo->answered = discard == ui::dialog_result_t::accepted ? "discarded" : "kept";
    }
    ui::dialog_result_t renamed = ui::prompt_dialog(frame, "rename",
                                                    {.title = "Rename the layer", .message = "What should it be called?", .accept_label = "Rename", .accept_kind = ui::button_kind_t::primary},
                                                    demo->new_name, sizeof(demo->new_name));
    if (renamed != ui::dialog_result_t::none)
    {
        demo->answered = renamed == ui::dialog_result_t::accepted ? "renamed" : "left alone";
    }

    // The open-ended form, with a control in it that owns Escape of its own: the dropdown's list
    // takes Escape first, and the dialog only gets it once nothing is open on top of the modal.
    if (ui::begin_modal(frame, "export", {.title = "Export", .dismiss_on_backdrop = true}))
    {
        ui::text_wrapped(frame, "A dialog is ordinary content in a sheet. A press on the dimmed page cancels this one, and the dropdown below takes Escape before the dialog does.");
        ui::dropdown(frame, "Format", COMPRESSIONS, PYCO_COUNT_OF(COMPRESSIONS), &demo->compression, 180.0f);
        ui::dropdown(frame, "Sample rate", SAMPLE_RATES, PYCO_COUNT_OF(SAMPLE_RATES), &demo->sample_rate, 180.0f);
        // Modals nest with nothing declared for it: a dialog opened from inside this one stacks
        // on it, dims it in turn, and owns Escape and Enter until it closes - `is_innermost_layer`
        // is the whole of that - while this one keeps its state and its place underneath.
        if (ui::button(frame, "Overwrite existing files...", {.kind = ui::button_kind_t::secondary}))
        {
            ui::open_modal(frame, "overwrite");
        }
        if (demo->stage_open && !demo->staged_inner && strcmp(demo->stage_open, "nested") == 0)
        {
            demo->staged_inner = true;
            ui::open_modal(frame, "overwrite");
        }
        ui::dialog_result_t overwrite = ui::confirm_dialog(frame, "overwrite",
                                                           {.title = "Overwrite 12 files?",
                                                            .message = "The export directory already holds a render of this scene.",
                                                            .accept_label = "Overwrite",
                                                            .accept_kind = ui::button_kind_t::danger,
                                                            .dismiss_on_backdrop = true}); // the dimmed page is this dialog's own, over the one beneath
        if (overwrite != ui::dialog_result_t::none)
        {
            demo->answered = overwrite == ui::dialog_result_t::accepted ? "overwriting" : "kept the old render";
        }
        ui::dialog_result_t answer = ui::dialog_buttons(frame, "Export", "Cancel", ui::button_kind_t::primary);
        if (answer != ui::dialog_result_t::none)
        {
            demo->answered = answer == ui::dialog_result_t::accepted ? "exported" : "cancelled";
        }
        ui::end_modal(frame);
    }

    ui::heading(frame, "What the kind carries");
    ui::text_wrapped(frame, "The core blocks hit testing beneath a modal, dims the page with `shadow`, gives the keyboard to its first tab stop and traps Tab inside it. The component contributes the sheet, the title and the button row.",
                     {.width = ui::percent(0.8f)});
}

// Group 9. Each strip is a band in `background_recessed` with a `chrome_border` rule along its
// content-facing edge and a padded run of ordinary components inside it. The trailing groups are
// a growing spacer - nothing is measured from last frame - and toolbar_items folds into its
// overflow menu through the solver's collapsing row.
static const char *RAIL_ICONS[] = {"folder", "search", "clipboard", "bug", "settings"};
static const char *RAIL_LABELS[] = {"Explorer", "Search", "Clipboard", "Run and debug", "Settings"};
static const char *ENCODINGS[] = {"UTF-8", "UTF-16 LE", "ISO-8859-1", "Windows-1252"};

static void _chrome_window(ui::builder_t frame, demo_t *demo, bool compact, float32_t height)
{
    const ui::theme_t &tokens = ui::theme(frame);
    uint32_t index = 0;
    ui::begin_box(frame, {.id = compact ? "compact" : "regular",
                          .width = ui::grow(),
                          .height = ui::fixed(height),
                          .style = {.border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(tokens.corner_radius)},
                          .overflow = ui::overflow_t::clip});
    ui::begin_titlebar(frame);
    ui::icon_index(ui::builtin_icons(), "square", &index);
    ui::icon(frame, ui::builtin_icons(), index);
    ui::text(frame, "pyco base - design_system");
    ui::titlebar_right(frame);
    ui::icon_index(ui::builtin_icons(), "minus", &index);
    ui::icon_button(frame, ui::builtin_icons(), index, "##minimise", {.kind = ui::button_kind_t::ghost, .tooltip = "Minimise"});
    ui::icon_index(ui::builtin_icons(), "x", &index);
    ui::icon_button(frame, ui::builtin_icons(), index, "##close", {.kind = ui::button_kind_t::ghost, .tooltip = "Close"});
    ui::end_titlebar(frame);

    if (compact)
    {
        ui::begin_toolbar(frame, ui::toolbar_variant_t::compact);
    }
    else
    {
        ui::begin_toolbar(frame);
    }
    static ui::toolbar_item_t commands[10] = {};
    uint32_t icons[6] = {};
    ui::icon_index(ui::builtin_icons(), "file", &icons[0]);
    ui::icon_index(ui::builtin_icons(), "folder-open", &icons[1]);
    ui::icon_index(ui::builtin_icons(), "copy", &icons[2]);
    ui::icon_index(ui::builtin_icons(), "trash", &icons[3]);
    ui::icon_index(ui::builtin_icons(), "pencil", &icons[4]);
    ui::icon_index(ui::builtin_icons(), "search", &icons[5]);
    commands[0] = {{.label = "New", .shortcut = "Cmd N", .set = &ui::builtin_icons(), .icon = icons[0]}};
    commands[1] = {{.label = "Open", .shortcut = "Cmd O", .set = &ui::builtin_icons(), .icon = icons[1]}};
    commands[2] = {{.label = "", .set = nullptr}, .separator = true};
    commands[3] = {{.label = "Copy", .set = &ui::builtin_icons(), .icon = icons[2]}};
    commands[4] = {{.label = "Delete", .set = &ui::builtin_icons(), .icon = icons[3], .tint = tokens.error}};
    commands[5] = {{.label = "", .set = nullptr}, .separator = true};
    commands[6] = {{.label = "Edit", .set = &ui::builtin_icons(), .icon = icons[4]}, .selected = true};
    commands[7] = {{.label = "Find", .shortcut = "Cmd F", .set = &ui::builtin_icons(), .icon = icons[5], .badge = "3"}};
    commands[8] = {{.label = "Disabled", .set = &ui::builtin_icons(), .icon = icons[0]}, .disabled = true};
    commands[9] = {{.label = "Export", .set = &ui::builtin_icons(), .icon = icons[1], .show_label = true, .menu = true}};
    ui::toolbar_items(frame, commands, PYCO_COUNT_OF(commands), &demo->command);
    ui::toolbar_right(frame);
    ui::begin_toolbar_group(frame);
    ui::icon_index(ui::builtin_icons(), "square", &index);
    ui::toolbar_toggle(frame, {.label = "Grid", .set = &ui::builtin_icons(), .icon = index}, &demo->grid);
    ui::icon_index(ui::builtin_icons(), "pin", &index);
    ui::toolbar_toggle(frame, {.label = "Snap", .set = &ui::builtin_icons(), .icon = index}, &demo->snap);
    ui::icon_index(ui::builtin_icons(), "filter", &index);
    ui::toolbar_toggle(frame, {.label = "Wireframe", .set = &ui::builtin_icons(), .icon = index}, &demo->wire);
    ui::end_toolbar_group(frame);
    ui::end_toolbar(frame);

    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::row});
    ui::begin_actionbar(frame);
    for (uint32_t item = 0; item < PYCO_COUNT_OF(RAIL_ICONS); item++)
    {
        uint32_t glyph = 0;
        ui::icon_index(ui::builtin_icons(), RAIL_ICONS[item], &glyph);
        if (item + 1 == PYCO_COUNT_OF(RAIL_ICONS))
        {
            ui::actionbar_bottom(frame);
        }
        if (ui::actionbar_item(frame, ui::builtin_icons(), glyph, RAIL_LABELS[item], demo->rail == item, {.badge = item == 3 ? "2" : nullptr}))
        {
            demo->rail = item;
        }
        // an item's letters in its figure's place: a place named by its initials, as a rail of spaces shows one,
        // on a tinted tile in its own color
        if (item == 0 && ui::actionbar_item(frame, "TP", "This project", demo->rail == PYCO_COUNT_OF(RAIL_ICONS), {.icon_color = tokens.accent, .tile = ui::actionbar_tile_t::tinted}))
        {
            demo->rail = PYCO_COUNT_OF(RAIL_ICONS);
        }
    }
    ui::end_actionbar(frame);
    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .padding = ui::edges(12.0f), .style = {.fill = ui::solid(tokens.background)}});
    ui::text_muted(frame, demo->rail < PYCO_COUNT_OF(RAIL_ICONS) ? RAIL_LABELS[demo->rail] : "This project");
    ui::end_box(frame);
    ui::end_box(frame);

    // A statusbar item is a button: it reports its press and the app decides what that means.
    // Opening a menu from one is what every editor does with its encoding and its problem count,
    // and it needs nothing of the bar - open_popup anchors to the element before it, so a bar at
    // the bottom of a window gets a menu that flips above itself by the ordinary placement rule.
    ui::begin_statusbar(frame);
    ui::icon_index(ui::builtin_icons(), "grip-vertical", &index);
    ui::statusbar_item(frame, ui::builtin_icons(), index, "main", ui::statusbar_item_kind_t::accent);
    ui::statusbar_item(frame, "Ln 42, Col 7", ui::statusbar_item_kind_t::normal, 110.0f);
    ui::statusbar_separator(frame);
    if (ui::statusbar_item(frame, ENCODINGS[demo->encoding]))
    {
        ui::open_popup(frame, "encoding");
    }
    if (ui::begin_popup(frame, "encoding"))
    {
        for (uint32_t row = 0; row < PYCO_COUNT_OF(ENCODINGS); row++)
        {
            if (ui::menu_item(frame, ENCODINGS[row], nullptr, row == demo->encoding))
            {
                demo->encoding = row;
            }
        }
        ui::end_popup(frame);
    }
    ui::statusbar_right(frame);
    if (ui::statusbar_item(frame, "2 problems", ui::statusbar_item_kind_t::warning))
    {
        ui::open_popup(frame, "problems");
    }
    // A headless run cannot press a statusbar item, so --open statusbar asks for the same layer
    // once, from the same place - the regular window, so that one picture holds one menu.
    if (!compact && demo->stage_open && !demo->staged && strcmp(demo->stage_open, "statusbar") == 0)
    {
        demo->staged = true;
        ui::open_popup(frame, "problems");
    }
    if (ui::begin_popup(frame, "problems"))
    {
        ui::icon_index(ui::builtin_icons(), "alert-triangle", &index);
        ui::menu_item(frame, ui::builtin_icons(), index, "shapes.cpp:184  unused parameter 'tolerance'");
        ui::menu_item(frame, ui::builtin_icons(), index, "ui.cpp:2210  comparison of integer expressions of different signedness");
        ui::end_popup(frame);
    }
    ui::icon_index(ui::builtin_icons(), "message-circle", &index);
    ui::statusbar_item(frame, ui::builtin_icons(), index, nullptr);
    ui::end_statusbar(frame);
    ui::end_box(frame);
}

static void _entry_chrome(ui::builder_t frame, demo_t *demo)
{
    ui::heading(frame, "The four strips");
    _prose(frame, "A titlebar, a toolbar, an actionbar rail and a statusbar, each a band with a chrome_border rule and a padded run inside it.");
    _chrome_window(frame, demo, false, 340.0f);

    ui::heading(frame, "The compact toolbar");
    _prose(frame, "The bar is exactly as tall as its buttons, which fill it; everything else on it draws at control_size_t::small.");
    _chrome_window(frame, demo, true, 340.0f);
}

// Group 10. A pane is a scroll container; a split pane is two of them with a divider item
// between. The clamping is the solver's: the regions are grow children with weights and floors,
// so the sized one takes what it asked for while there is room and gives way to the other's
// minimum when there is not.
static void _pane_filler(ui::builder_t frame, const char *title, uint32_t rows, color_t fill, bool fills)
{
    ui::begin_box(frame, {.id = title, .width = ui::grow(), .height = fills ? ui::grow() : ui::fit(), .gap = ui::points(6.0f), .padding = ui::edges(10.0f), .style = {.fill = ui::solid(fill)}});
    ui::text(frame, title);
    for (uint32_t row = 0; row < rows; row++)
    {
        ui::text_muted(frame, ui::format(frame, "%s row %u", title, row + 1));
    }
    ui::end_box(frame);
}

// The first data component. The rows are the caller's array in depth-first order and the
// state is the caller's struct; the tree is one item that carries the keyboard for all of them,
// and only the rows the viewport shows are declared.
static const ui::tree_node_t TREE_NODES[] = {
    {.id = 1, .depth = 0, .label = "pyco_base", .has_children = true},
    {.id = 2, .depth = 1, .label = "src", .has_children = true},
    {.id = 3, .depth = 2, .label = "ui", .badge = "24", .has_children = true},
    {.id = 4, .depth = 3, .label = "tree.cpp"},
    {.id = 5, .depth = 3, .label = "layout.cpp"},
    {.id = 6, .depth = 3, .label = "render.cpp"},
    {.id = 7, .depth = 2, .label = "text", .has_children = true},
    {.id = 8, .depth = 3, .label = "editor.cpp"},
    {.id = 9, .depth = 3, .label = "face.cpp"},
    {.id = 10, .depth = 2, .label = "core.cpp"},
    {.id = 11, .depth = 1, .label = "shaders", .has_children = true},
    {.id = 12, .depth = 2, .label = "ui.psl"},
    {.id = 13, .depth = 0, .label = "docs", .has_children = true},
    {.id = 14, .depth = 1, .label = "ui.md"},
    {.id = 15, .depth = 1, .label = "api.md"},
    {.id = 16, .depth = 0, .label = "build", .dimmed = true},
};

// ---- the decorated tree: icons before the labels, controls after them ----------------------
// The row callback is handed the row from *inside* it, after the label and before its trailing
// inset, so what it declares lands at the trailing edge and is a nested item: a press on the lock
// or the overflow takes the press, and the row is not selected by it.
static const char *TREE_LOCK_NODES_LABELS[] = {"scene", "camera", "key light", "fill light", "props", "crate", "barrel", "floor"};
static_assert(PYCO_COUNT_OF(TREE_LOCK_NODES_LABELS) == sizeof(demo_t::decorated_names) / sizeof(demo_t::decorated_names[0]), "a name the entry keeps for every row of the decorated tree");
static const uint32_t TREE_LOCK_DEPTHS[] = {0, 1, 1, 1, 0, 1, 1, 0};
static const bool TREE_LOCK_PARENTS[] = {true, false, false, false, true, false, false, false};

struct tree_decorated_t
{
    demo_t *demo;
    const char *icons[8];
};

// ---- the changes panel: a version control's two groups, and the actions a row's hover offers -----------------------
// A source control panel is this tree as it is: "Staged Changes" and "Changes" as two roots, the files under
// them in their status's color with its letter, and each row's action at its trailing edge while it is hovered - "+"
// stages, "-" unstages, and a group's row does it for the whole group. Nothing is new: `row_callback` declares the
// buttons as the row's own items, so a press on one never selects the row.
struct changes_file_t
{
    const char *name;
    const char *letter;     // git's: M, A, D, U
    ui::code_change_t kind; // which of the change bar's colors the row takes
};
static const changes_file_t CHANGES_FILES[] = {
    {"main.cpp", "M", ui::code_change_t::modified},
    {"shapes.cpp", "A", ui::code_change_t::added},
    {"theme.cpp", "M", ui::code_change_t::modified},
    {"old_renderer.cpp", "D", ui::code_change_t::removed},
    {"notes.md", "U", ui::code_change_t::added},
};
constexpr uint64_t CHANGES_STAGED_ROW = 1;
constexpr uint64_t CHANGES_UNSTAGED_ROW = 2;
constexpr uint64_t CHANGES_FILE_ROW = 100; // a file's row is this plus its index, whichever group it stands in

static void _changes_row(void *user_data, ui::builder_t frame, const ui::tree_row_t &row)
{
    demo_t *demo = (demo_t *)user_data;
    if (!row.item.hovered)
    {
        return; // a rail of always-on buttons reads as decoration: they show on the row the pointer is over
    }
    bool group = row.id == CHANGES_STAGED_ROW || row.id == CHANGES_UNSTAGED_ROW;
    uint32_t file = group ? 0 : (uint32_t)(row.id - CHANGES_FILE_ROW);
    bool in_staged = group ? row.id == CHANGES_STAGED_ROW : (demo->changes_staged & (1u << file)) != 0;
    uint32_t every = (1u << PYCO_COUNT_OF(CHANGES_FILES)) - 1;
    uint32_t glyph = 0;
    ui::push_control_size(frame, ui::control_size_t::small);
    if (!in_staged && !group)
    {
        // Discard: what a working tree's change offers beside its stage; the gallery only says it was asked.
        ui::icon_index(ui::builtin_icons(), "arrow-back-up", &glyph);
        if (ui::icon_button(frame, ui::builtin_icons(), glyph, "##discard", {.kind = ui::button_kind_t::ghost, .tooltip = "Discard Changes", .key = row.id}))
        {
            snprintf(demo->changes_said, sizeof(demo->changes_said), "discard asked for %s: a version control's, not the gallery's", CHANGES_FILES[file].name);
        }
    }
    ui::icon_index(ui::builtin_icons(), in_staged ? "minus" : "plus", &glyph);
    const char *tooltip = group ? (in_staged ? "Unstage All Changes" : "Stage All Changes") : (in_staged ? "Unstage Changes" : "Stage Changes");
    if (ui::icon_button(frame, ui::builtin_icons(), glyph, in_staged ? "##unstage" : "##stage", {.kind = ui::button_kind_t::ghost, .tooltip = tooltip, .key = row.id}))
    {
        // The app's own data, changed at once: the nodes are built from it next frame, so the row moves to the other group.
        if (group)
        {
            demo->changes_staged = in_staged ? 0 : every;
        }
        else
        {
            demo->changes_staged ^= 1u << file;
        }
        snprintf(demo->changes_said, sizeof(demo->changes_said), "%s %s", in_staged ? "unstaged" : "staged", group ? "every change" : CHANGES_FILES[file].name);
    }
    ui::pop_control_size(frame);
}

static void _tree_decorated_row(void *user_data, ui::builder_t frame, const ui::tree_row_t &row)
{
    tree_decorated_t *state = (tree_decorated_t *)user_data;
    demo_t *demo = state->demo;
    uint32_t bit = 1u << (row.id - 1);
    bool locked = (demo->locked & bit) != 0;
    uint32_t glyph = 0;

    // The control size is a scope, not an argument: a small pair of controls on a tree row is the
    // same statement a compact toolbar makes about the controls on it.
    ui::push_control_size(frame, ui::control_size_t::small);

    // A toggle drawn as an icon button: it shows while the row is hovered or while it is on, the
    // way a lock in a layer list does - a rail of always-on icons reads as decoration, not control.
    if (locked || row.item.hovered)
    {
        ui::icon_index(ui::builtin_icons(), locked ? "lock" : "lock-open", &glyph);
        if (ui::icon_button(frame, ui::builtin_icons(), glyph, locked ? "##unlock" : "##lock",
                            {.kind = ui::button_kind_t::ghost, .tooltip = locked ? "Unlock" : "Lock", .key = row.id}))
        {
            demo->locked ^= bit;
        }
    }
    ui::icon_index(ui::builtin_icons(), "dots-vertical", &glyph);
    if (ui::icon_button(frame, ui::builtin_icons(), glyph, "##more", {.kind = ui::button_kind_t::ghost, .tooltip = "More", .key = row.id}))
    {
        ui::open_popup(frame, "row menu");
    }
    // Declared under the row's own path, which is where open_popup named it: a menu opened from a
    // row belongs to that row, and two rows never share one.
    if (ui::begin_popup(frame, "row menu"))
    {
        if (ui::menu_item(frame, "Rename", "F2"))
        {
            ui::tree_rename(&demo->decorated, row.id, demo->decorated_names[row.id - 1]);
        }
        if (ui::menu_item(frame, locked ? "Unlock" : "Lock"))
        {
            demo->locked ^= bit;
        }
        ui::menu_separator(frame);
        if (ui::menu_item(frame, "Delete"))
        {
            demo->menu_row = row.id;
        }
        ui::end_popup(frame);
    }
    ui::pop_control_size(frame);
}

// ---- the movable tree: what a drop means is the caller's data question ---------------------
static uint32_t _tree_index_of(const demo_t &demo, uint64_t id)
{
    for (uint32_t index = 0; index < demo.movable_count; index++)
    {
        if (demo.movable_nodes[index].id == id)
        {
            return index;
        }
    }
    return demo.movable_count;
}

static const char *_tree_label_of(const demo_t &demo, uint64_t id)
{
    uint32_t index = _tree_index_of(demo, id);
    return index < demo.movable_count && demo.movable_nodes[index].label ? demo.movable_nodes[index].label : "";
}

// One past the last node of the subtree rooted at `index`: everything deeper that follows it.
static uint32_t _tree_subtree_end(const demo_t &demo, uint32_t index)
{
    uint32_t end = index + 1;
    while (end < demo.movable_count && demo.movable_nodes[end].depth > demo.movable_nodes[index].depth)
    {
        end++;
    }
    return end;
}

// The sibling level an edge drop lands at, read off the pointer's x - one indent step per level,
// so sliding left walks the insertion back out of the nesting. Only the range is the data's: never
// shallower than the node that follows the boundary, which the drop would otherwise adopt, and
// never deeper than the gesture says - a sibling of the target on its after edge, at most a child
// of the row above on its before edge. Without a range at all an edge drop can only ever land at
// the target's own depth, so a tree whose tail is deeply nested has no level 0 left to aim at.
static uint32_t _tree_drop_level(const demo_t &demo, const ui::tree_row_t &row, int32_t zone, float32_t local_x)
{
    uint32_t index = _tree_index_of(demo, row.id);
    uint32_t shallowest = row.depth;
    uint32_t deepest = row.depth;
    if (zone > 0)
    {
        uint32_t slot = _tree_subtree_end(demo, index);
        shallowest = slot < demo.movable_count ? demo.movable_nodes[slot].depth : 0;
    }
    else if (index > 0)
    {
        deepest = demo.movable_nodes[index - 1].depth + 1;
    }
    int32_t chosen = (int32_t)row.depth + (int32_t)floorf((local_x - row.content_x) / row.indent + 0.5f);
    if (chosen > (int32_t)deepest)
    {
        chosen = (int32_t)deepest;
    }
    if (chosen < (int32_t)shallowest)
    {
        chosen = (int32_t)shallowest;
    }
    return (uint32_t)chosen;
}

// Drawn into the row's own buffer: the whole row tinted where the drop lands inside it, or a line
// at the edge it lands on, starting at the chosen level's column - which is the only thing on
// screen that says what depth the release will pick. The line is inset by its own half width so
// it sits inside the row that owns it rather than on the seam it shares with the next one, where
// paint order decides whether a selected neighbour's fill covers half of it.
static void _tree_drop_indicator(ui::builder_t frame, const ui::tree_row_t &row, int32_t zone, uint32_t depth, float32_t width, float32_t height)
{
    const ui::theme_t &tokens = ui::theme(frame);
    ui::render_buffer_t buffer = ui::element_render(frame, row.item.element);
    if (zone == 0)
    {
        color_t tint = tokens.accent;
        tint.a *= 0.25f;
        ui::add_rect(buffer, {0.0f, 0.0f, width, height}, {.fill = ui::solid(tint)});
        return;
    }
    float32_t y = zone < 0 ? 1.0f : height - 1.0f;
    float32_t x = row.content_x + ((float32_t)depth - (float32_t)row.depth) * row.indent;
    vector2_t line[2] = {{x, y}, {width, y}};
    ui::add_stroke(buffer, line, 2, {.paint = ui::solid(tokens.accent), .width = ui::points(2.0f)});
}

// The edge zones reorder - before the target, or after its whole subtree, so "below an open
// folder" does not mean "inside it" - at the level `depth` the pointer chose, which is how
// something deeply nested is dropped back out to level 0. The middle zone drops onto the row: a
// folder takes the node as its last child and opens, a leaf takes it as its next sibling. A node
// cannot be dropped into its own subtree, which is the one move that would lose it.
static bool _tree_move(demo_t *demo, uint64_t source_id, uint64_t target_id, int32_t zone, uint32_t depth)
{
    uint32_t source = _tree_index_of(*demo, source_id);
    uint32_t target = _tree_index_of(*demo, target_id);
    // A row dropped on its own edge is not a rejection: the same boundary at a different level is
    // exactly how the tree's last row un-nests in place. Only "onto itself" means nothing.
    if (source >= demo->movable_count || target >= demo->movable_count || (source == target && zone == 0))
    {
        return false;
    }
    uint32_t end = _tree_subtree_end(*demo, source);
    if (target > source && target < end)
    {
        return false; // into its own subtree
    }
    bool into = zone == 0 && demo->movable_nodes[target].has_children;
    uint32_t insert = 0;
    uint32_t wanted = 0;
    if (zone < 0)
    {
        insert = target;
        wanted = depth;
    }
    else if (zone > 0)
    {
        insert = _tree_subtree_end(*demo, target); // a next sibling sits after the target's whole subtree
        wanted = depth;
    }
    else if (into)
    {
        insert = _tree_subtree_end(*demo, target); // as does a last child
        wanted = demo->movable_nodes[target].depth + 1;
    }
    else
    {
        insert = target + 1;
        wanted = demo->movable_nodes[target].depth;
    }

    ui::tree_node_t moved[PYCO_COUNT_OF(demo->movable_nodes)];
    uint32_t span = end - source;
    memcpy(moved, demo->movable_nodes + source, span * sizeof(ui::tree_node_t));
    memmove(demo->movable_nodes + source, demo->movable_nodes + end, (demo->movable_count - end) * sizeof(ui::tree_node_t));
    if (insert > source)
    {
        insert -= span;
    }
    // The level was chosen against the tree with the source still in it; the slot's neighbours are
    // different now that it is out - which is the whole difference when the source was itself the
    // boundary's neighbour. No deeper than a child of the node above the slot, no shallower than
    // the node now at it, and the depth-first order holds however the subtree came out.
    uint32_t remaining = demo->movable_count - span;
    uint32_t deepest = insert > 0 ? demo->movable_nodes[insert - 1].depth + 1 : 0;
    uint32_t shallowest = insert < remaining ? demo->movable_nodes[insert].depth : 0;
    if (wanted > deepest)
    {
        wanted = deepest;
    }
    if (wanted < shallowest)
    {
        wanted = shallowest;
    }
    int32_t delta = (int32_t)wanted - (int32_t)moved[0].depth;
    for (uint32_t index = 0; index < span; index++)
    {
        moved[index].depth = (uint32_t)((int32_t)moved[index].depth + delta);
    }
    memmove(demo->movable_nodes + insert + span, demo->movable_nodes + insert, (demo->movable_count - span - insert) * sizeof(ui::tree_node_t));
    memcpy(demo->movable_nodes + insert, moved, span * sizeof(ui::tree_node_t));
    if (into)
    {
        ui::tree_expand(&demo->movable, target_id, true);
    }
    // `has_children` is the caller's word about its own data, so a move that empties a folder has
    // to take it back - a row left with an expander that opens nothing reads as a fault in the
    // tree rather than in the array behind it.
    for (uint32_t index = 0; index < demo->movable_count; index++)
    {
        demo->movable_nodes[index].has_children = index + 1 < demo->movable_count && demo->movable_nodes[index + 1].depth > demo->movable_nodes[index].depth;
    }
    return true;
}

// What the pointer is saying about this row while a drag is in flight: which of the three zones it
// is in, what level an edge zone would land at, and the indicator that says so.
static void _tree_movable_row(void *user_data, ui::builder_t frame, const ui::tree_row_t &row)
{
    demo_t *demo = (demo_t *)user_data;
    float32_t scale = ui::scale(frame);
    float32_t width = row.item.rectangle.width / scale;
    float32_t height = row.item.rectangle.height / scale;
    vector2_t local = {row.item.pointer.x / scale, row.item.pointer.y / scale};
    if (row.drop_source)
    {
        int32_t zone = local.y < height * 0.25f ? -1 : (local.y > height * 0.75f ? 1 : 0);
        uint32_t depth = zone != 0 ? _tree_drop_level(*demo, row, zone, local.x) : row.depth;
        _tree_drop_indicator(frame, row, zone, depth, width, height);
        if (row.item.dropped)
        {
            // Recorded, not applied: the nodes array is being read by the tree this very frame.
            demo->drop_source = row.drop_source;
            demo->drop_target = row.id;
            demo->drop_zone = zone;
            demo->drop_depth = depth;
        }
        return;
    }
    // The core never offers a drag's own source as a drop target - right for the middle zone,
    // since dropping a row onto itself means nothing - but the row's after edge is still a real
    // boundary, and on the tree's LAST row it is the only handle on "below everything": there is
    // no row beneath whose before edge could offer the same levels. So the source works that edge
    // itself, out of the pointer it goes on reading wherever the drag has gone (an item holds the
    // pointer for as long as it is active), and on the last row the zone reaches on into the empty
    // space below - where a hand pointing past the end of the tree naturally sits. The level is
    // remembered rather than read at the release: the drag has let the pointer go by the frame
    // `drag_ended` is reported on. And **`released` is what says the row was let go**: a payload
    // drag also ends - `drag_ended`, with nothing taking it - when Escape or lost input cancels
    // it, and a cancelled drag moves nothing.
    if (row.item.dragging)
    {
        uint32_t index = _tree_index_of(*demo, row.id);
        float32_t below = _tree_subtree_end(*demo, index) >= demo->movable_count ? height : 0.0f;
        bool inside = local.x >= 0.0f && local.x < width && local.y >= height * 0.75f && local.y < height + below;
        if (inside)
        {
            demo->self_drop_row = row.id;
            demo->self_drop_depth = _tree_drop_level(*demo, row, 1, local.x);
            _tree_drop_indicator(frame, row, 1, demo->self_drop_depth, width, height);
        }
        else if (demo->self_drop_row == row.id)
        {
            demo->self_drop_row = 0;
        }
    }
    else if (row.item.drag_ended && row.item.released && demo->self_drop_row == row.id)
    {
        demo->drop_source = row.id;
        demo->drop_target = row.id;
        demo->drop_zone = 1;
        demo->drop_depth = demo->self_drop_depth;
    }
}

// ---- the table: rows are the caller's ids, cells are pulled --------------------------------
struct table_row_data_t
{
    uint64_t id;
    const char *name;
    const char *kind;
    const char *size;
    const char *modified;
    bool dimmed;
};

// Deliberately unsorted: the caller answers `sorted` by reordering its own array, which is the
// whole contract - the table never copies, sorts or stores the data.
static table_row_data_t TABLE_ROWS[] = {
    {1, "pyco_base.h", "Header", "412 KB", "2026-09-07"},
    {2, "core.cpp", "Source", "88 KB", "2026-09-06"},
    {3, "shapes.cpp", "Source", "141 KB", "2026-09-02"},
    {4, "ui.psl", "Shader", "3 KB", "2026-09-05"},
    {5, "scene.pdoc", "Document", "22 MB", "2026-08-30"},
    {6, "notes.md", "Markdown", "6 KB", "2026-09-01"},
    {7, "todo.txt", "Text", "1 KB", "2026-08-28", true},
    {8, "atlas.png", "Image", "2 MB", "2026-09-04"},
    {9, "theme.pdoc", "Document", "9 KB", "2026-09-03"},
    {10, "cube.psl", "Shader", "4 KB", "2026-09-05"},
    {11, "readme.md", "Markdown", "12 KB", "2026-08-27"},
    {12, "layout.cpp", "Source", "96 KB", "2026-09-07"},
};

// Not const: a header dragged to another place is answered by moving it here, which is the whole
// contract - the column array is the caller's and the table never touches it.
static ui::table_column_t TABLE_COLUMNS[] = {
    {.id = 1, .label = "Name", .minimum_width = 120.0f, .sortable = true}, // no width: it takes the room the others leave
    {.id = 2, .label = "Kind", .width = 110.0f, .minimum_width = 60.0f, .sortable = true},
    {.id = 3, .label = "Size", .width = 90.0f, .minimum_width = 60.0f, .sortable = true, .right_aligned = true},
    {.id = 4, .label = "Modified", .width = 120.0f, .minimum_width = 80.0f, .sortable = true},
};

// The pull: one cell at a time, only for what the viewport shows. Nothing is copied into the
// component, so a database cursor or a streamed document backs this the same way an array does.
static void _table_cell(void *user_data, uint32_t row_index, uint64_t row_id, uint64_t column_id, ui::table_cell_t *out_cell)
{
    PYCO_UNUSED(user_data);
    PYCO_UNUSED(row_id);
    const table_row_data_t &row = TABLE_ROWS[row_index];
    out_cell->dimmed = row.dimmed;
    if (column_id == 1)
    {
        out_cell->text = row.name;
        out_cell->figures = &ui::builtin_icons();
        uint32_t glyph = 0;
        ui::icon_index(ui::builtin_icons(), "file", &glyph);
        out_cell->icon = glyph;
    }
    else if (column_id == 2)
    {
        out_cell->text = row.kind;
    }
    else if (column_id == 3)
    {
        out_cell->text = row.size;
    }
    else
    {
        out_cell->text = row.modified;
    }
}

static int32_t _table_compare(const table_row_data_t &left, const table_row_data_t &right, uint64_t column)
{
    const char *a = column == 2 ? left.kind : (column == 3 ? left.size : (column == 4 ? left.modified : left.name));
    const char *b = column == 2 ? right.kind : (column == 3 ? right.size : (column == 4 ? right.modified : right.name));
    return strcmp(a, b);
}

// Answering `sorted` is a reorder of the caller's own array - an insertion sort here, because
// twelve rows is twelve rows and the point is where the work lives, not how fast it is.
static void _table_sort(uint64_t column, bool descending)
{
    for (uint32_t index = 1; index < PYCO_COUNT_OF(TABLE_ROWS); index++)
    {
        table_row_data_t moving = TABLE_ROWS[index];
        uint32_t slot = index;
        while (slot > 0)
        {
            int32_t order = _table_compare(TABLE_ROWS[slot - 1], moving, column);
            if (descending ? order >= 0 : order <= 0)
            {
                break;
            }
            TABLE_ROWS[slot] = TABLE_ROWS[slot - 1];
            slot--;
        }
        TABLE_ROWS[slot] = moving;
    }
}

static void _entry_table(ui::builder_t frame, demo_t *demo)
{
    const ui::theme_t &tokens = ui::theme(frame);
    ui::heading(frame, "Rows in, cells pulled");
    _prose(frame, "Rows are the caller's ids in display order; a cell is asked for only when it is about to be drawn. Sorting is an event the caller answers by reordering its own array - the table never copies, sorts or stores data.");

    ui::begin_box(frame, {.id = "table body", .width = ui::grow(), .height = ui::fixed(360.0f), .direction = ui::direction_t::row, .gap = ui::points(12.0f)});
    ui::begin_box(frame, {.id = "table well",
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(tokens.corner_radius)},
                          .overflow = ui::overflow_t::clip});
    uint64_t ids[PYCO_COUNT_OF(TABLE_ROWS)];
    for (uint32_t index = 0; index < PYCO_COUNT_OF(TABLE_ROWS); index++)
    {
        ids[index] = TABLE_ROWS[index].id;
    }
    ui::table_event_t answered = ui::table_view(frame, &demo->files, TABLE_COLUMNS, PYCO_COUNT_OF(TABLE_COLUMNS), ids, PYCO_COUNT_OF(ids),
                                                {.multiple_selection = true, .striped = true, .reorder_columns = true, .cell = _table_cell});
    ui::end_box(frame);
    if (answered.reordered)
    {
        // Take it out, then put it in: the slot the table reports already counts the array with
        // the column removed, which is what makes this two memmoves and no arithmetic.
        uint32_t from = 0;
        for (uint32_t index = 0; index < PYCO_COUNT_OF(TABLE_COLUMNS); index++)
        {
            if (TABLE_COLUMNS[index].id == answered.reordered)
            {
                from = index;
                break;
            }
        }
        ui::table_column_t moved = TABLE_COLUMNS[from];
        memmove(TABLE_COLUMNS + from, TABLE_COLUMNS + from + 1, (PYCO_COUNT_OF(TABLE_COLUMNS) - from - 1) * sizeof(ui::table_column_t));
        uint32_t to = answered.reordered_to < PYCO_COUNT_OF(TABLE_COLUMNS) ? answered.reordered_to : PYCO_COUNT_OF(TABLE_COLUMNS) - 1;
        memmove(TABLE_COLUMNS + to + 1, TABLE_COLUMNS + to, (PYCO_COUNT_OF(TABLE_COLUMNS) - to - 1) * sizeof(ui::table_column_t));
        TABLE_COLUMNS[to] = moved;
        demo->answered_table = "column moved";
    }
    else if (answered.sorted)
    {
        _table_sort(answered.sorted, demo->files.sort_descending);
        demo->answered_table = "sorted";
    }
    else if (answered.resized)
    {
        demo->answered_table = "column resized";
    }
    else if (answered.activated)
    {
        demo->answered_table = "activated";
    }
    else if (answered.selection_changed)
    {
        demo->answered_table = "selection changed";
    }
    ui::begin_box(frame, {.id = "table notes", .width = ui::fixed(280.0f), .gap = ui::points(6.0f)});
    ui::text(frame, "What it reports");
    ui::text_muted(frame, ui::format(frame, "%u selected, active %llu", (unsigned)demo->files.selection.length, (unsigned long long)demo->files.active));
    if (demo->answered_table)
    {
        ui::text_muted(frame, demo->answered_table);
    }
    ui::text_wrapped(frame, "A header click sorts and reports which column; the caller reorders. Drag a header to move the column - a press that stays put sorts, one that travels reorders, so the two gestures never fight. Drag a column's border to resize it: absolute travel from the press, stopping where a stretch column would go under its floor rather than crushing it.");
    ui::text_wrapped(frame, "The column widths are the table's own state, not the layout's: a prefix sum the header and the body both declare from, so a cell sits under its own heading without either measuring the other.");
    ui::end_box(frame);
    ui::end_box(frame);
}

// The property grid: a label column, a value column, and the gallery's own ordinary fields in it.
// Nothing here is a "property editor" - every value is a control written exactly as it is written
// in its own entry, which is the point of the component.
static const char *SHADING_MODELS[] = {"Lambert", "Blinn-Phong", "Physically based", "Unlit"};

static void _entry_properties(ui::builder_t frame, demo_t *demo)
{
    const ui::theme_t &tokens = ui::theme(frame);
    ui::heading(frame, "Rows of the caller's own fields");
    _prose(frame, "A row is a layout context, not a control: two columns with a divider between them, collapsible groups, a filter and the modified marker. What goes in a value cell is a text_field, a number_field, a color field - the same call as anywhere else.");

    ui::begin_box(frame, {.id = "properties body", .width = ui::grow(), .height = ui::fixed(420.0f), .direction = ui::direction_t::row, .gap = ui::points(12.0f)});
    ui::begin_box(frame, {.id = "properties well", .width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::column, .gap = ui::points(8.0f)});
    ui::search_field(frame, "##property filter", demo->properties_filter, sizeof(demo->properties_filter), {.placeholder = "Filter rows"});
    // The room the pane's own thumb covers is the pane's to hold back: the core draws a track
    // over the far edge of its content rather than beside it, so a grid whose value column runs
    // to that edge would be drawn under it.
    ui::begin_box(frame, {.id = "grid",
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .padding = {.left = ui::points(1.0f), .top = ui::points(1.0f), .right = ui::points(ui::scrollbar_width(frame)), .bottom = ui::points(1.0f)},
                          .overflow = ui::overflow_t::scroll_y,
                          .scrollbars = true,
                          .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(tokens.corner_radius)}});
    if (ui::begin_properties(frame, &demo->properties, {.filter = demo->properties_filter, .striped = true}))
    {
        if (ui::begin_property(frame, &demo->properties, "Name", {.tooltip = "What the object is called in the outliner"}))
        {
            ui::text_field(frame, "##name", demo->object_name, sizeof(demo->object_name));
            ui::end_property(frame, &demo->properties);
        }
        if (ui::begin_property(frame, &demo->properties, "Visible"))
        {
            ui::checkbox(frame, "##visible", &demo->object_visible);
            ui::end_property(frame, &demo->properties);
        }
        if (ui::begin_property_group(frame, &demo->properties, "Transform", {.summary = "world"}))
        {
            if (ui::begin_property(frame, &demo->properties, "Position"))
            {
                ui::vector_field(frame, "##position", &demo->object_position);
                ui::end_property(frame, &demo->properties);
            }
            if (ui::begin_property(frame, &demo->properties, "Mass", {.modified = demo->object_mass != 1.0f}))
            {
                ui::number_field(frame, "##mass", &demo->object_mass, {.minimum = 0.0, .maximum = 1000.0, .step = 0.1, .decimals = 2, .unit = "kg"});
                if (ui::end_property(frame, &demo->properties).reset)
                {
                    demo->object_mass = 1.0f;
                    demo->answered_property = "mass reverted";
                }
            }
            if (ui::begin_property(frame, &demo->properties, "Friction", {.modified = demo->object_friction != 0.5f}))
            {
                ui::slider(frame, "##friction", &demo->object_friction, {.minimum = 0.0, .maximum = 1.0});
                if (ui::end_property(frame, &demo->properties).reset)
                {
                    demo->object_friction = 0.5f;
                    demo->answered_property = "friction reverted";
                }
            }
            if (ui::begin_property(frame, &demo->properties, "Layer", {.read_only = true}))
            {
                ui::number_field(frame, "##layer", &demo->object_layer, {.read_only = true});
                ui::end_property(frame, &demo->properties);
            }
            ui::end_property_group(frame, &demo->properties);
        }
        if (ui::begin_property_group(frame, &demo->properties, "Material"))
        {
            if (ui::begin_property(frame, &demo->properties, "Shading"))
            {
                ui::dropdown(frame, "##shading", SHADING_MODELS, PYCO_COUNT_OF(SHADING_MODELS), &demo->object_shading);
                ui::end_property(frame, &demo->properties);
            }
            if (ui::begin_property(frame, &demo->properties, "Tint"))
            {
                ui::color_field(frame, "##tint", &demo->object_tint);
                ui::end_property(frame, &demo->properties);
            }
            // A row three lines tall, and the code editor's second host inside one: `code_field`
            // is `code_editor` in the frame a text area uses, so a grid holds a snippet the same
            // way it holds a number.
            if (ui::begin_property(frame, &demo->properties, "Shader", {.tooltip = "The fragment body, edited in place"}))
            {
                ui::code_field(frame, "##shader", demo->object_shader, sizeof(demo->object_shader), {.language = pyco::text::language_psl(), .rows = 3});
                ui::end_property(frame, &demo->properties);
            }
            if (ui::begin_property_group(frame, &demo->properties, "Advanced", {.summary = "2"}))
            {
                if (ui::begin_property(frame, &demo->properties, "Cast shadows"))
                {
                    ui::checkbox(frame, "##shadows", &demo->object_shadows);
                    ui::end_property(frame, &demo->properties);
                }
                if (ui::begin_property(frame, &demo->properties, "Static", {.disabled = true}))
                {
                    ui::checkbox(frame, "##static", &demo->object_static);
                    ui::end_property(frame, &demo->properties);
                }
                ui::end_property_group(frame, &demo->properties);
            }
            ui::end_property_group(frame, &demo->properties);
        }
        if (ui::begin_property(frame, &demo->properties, "Notes", {.height = 72.0f}))
        {
            ui::text_area(frame, "##notes", demo->object_notes, sizeof(demo->object_notes), {.rows = 3});
            ui::end_property(frame, &demo->properties);
        }
        ui::end_properties(frame, &demo->properties);
    }
    ui::end_box(frame); // the grid's well
    ui::end_box(frame);

    ui::begin_box(frame, {.id = "properties notes", .width = ui::fixed(300.0f), .gap = ui::points(6.0f)});
    ui::text(frame, "What it reports");
    ui::text_muted(frame, demo->answered_property ? demo->answered_property : "nothing yet");
    ui::text_wrapped(frame, "Drag the boundary between the columns to move it - the width is the caller's, so an app persists it beside the window size. Drag a numeric row's LABEL to scrub its value: the row is a drag source whose deltas the core reports on the field's own element, so the field's scrub runs unchanged and one gesture cannot be started twice.");
    ui::text_wrapped(frame, "A modified row wears an accent strip and a revert arrow that appears with the pointer. Type in the filter above: rows that do not match are skipped whole - the caller never declares them - and a group with nothing left disappears with them.");
    ui::text_wrapped(frame, "A row is a `fit` over its value with the grid's row height as its floor, which is why the Notes row is three lines tall and every other one is a control tall.");
    ui::end_box(frame);
    ui::end_box(frame);
}

// Docking: a dock tree per window - split nodes over leaf nodes, each leaf a tab bar of panels -
// owned by the caller as plain data. The panels here are the entry's own little tools, so the
// picture shows what the component actually is: a workspace, not a diagram of one.
enum class panel_t : uint64_t
{
    explorer = 1,
    editor,
    log,
    inspector,
    timeline,
};

static const char *DOCK_PANEL_LABELS[] = {"Explorer", "Editor", "Log", "Inspector", "Timeline"};
// A tab carries an icon before its label, from the set pyco base ships - the same figures every
// other control here draws, so a dock needs nothing registered to show one.
static const char *DOCK_PANEL_ICONS[] = {"folder", "file", "list", "settings", "clock"};

// The starting layout, built once through the public round trip - an app would read this back out
// of its settings file instead. Explorer on the left, the editor over a log on the right.
static void _dock_stage(demo_t *demo)
{
    if (demo->one_bar)
    {
        ui::dock_layout_node_t one[] = {{.depth = 0, .panel_count = 5, .selected = (uint64_t)panel_t::editor}};
        uint64_t all[] = {(uint64_t)panel_t::explorer, (uint64_t)panel_t::editor, (uint64_t)panel_t::inspector,
                          (uint64_t)panel_t::log, (uint64_t)panel_t::timeline};
        ui::set_dock_layout(&demo->workspace, one, PYCO_COUNT_OF(one), all, PYCO_COUNT_OF(all));
        return;
    }
    ui::dock_layout_node_t nodes[] = {
        {.depth = 0, .axis = ui::split_axis_t::columns, .ratio = 0.33f},
        {.depth = 1, .panel_count = 1, .selected = (uint64_t)panel_t::explorer},
        {.depth = 1, .axis = ui::split_axis_t::rows, .ratio = 0.68f},
        {.depth = 2, .panel_count = 2, .selected = (uint64_t)panel_t::editor},
        {.depth = 2, .panel_count = 2, .selected = (uint64_t)panel_t::log},
    };
    uint64_t panels[] = {(uint64_t)panel_t::explorer, (uint64_t)panel_t::editor, (uint64_t)panel_t::inspector,
                         (uint64_t)panel_t::log, (uint64_t)panel_t::timeline};
    ui::set_dock_layout(&demo->workspace, nodes, PYCO_COUNT_OF(nodes), panels, PYCO_COUNT_OF(panels));
}

static void _dock_panel_body(ui::builder_t frame, demo_t *demo, panel_t which)
{
    const ui::theme_t &tokens = ui::theme(frame);
    ui::begin_box(frame, {.width = ui::grow(), .gap = ui::points(6.0f), .padding = ui::edges(10.0f, 8.0f)});
    switch (which)
    {
    case panel_t::explorer:
        ui::text_wrapped(frame, "A tree, a table or a list - a panel is a scroll container and its content is the app's.");
        for (uint32_t row = 0; row < 4; row++)
        {
            ui::text(frame, ui::format(frame, "chunk_%02u.pdoc", row + 1));
        }
        break;
    case panel_t::editor:
        ui::text_area(frame, "##editor", demo->code, sizeof(demo->code), {.rows = 6});
        break;
    case panel_t::log:
        ui::text_muted(frame, "13:04:21  shader ui.psl compiled");
        ui::text_muted(frame, "13:04:21  atlas page 0 (1024x1024)");
        ui::text_muted(frame, "13:04:22  workspace restored");
        break;
    case panel_t::inspector:
        ui::text_wrapped(frame, "The property grid lives happily inside a panel.");
        ui::text(frame, ui::format(frame, "selected: %s", demo->object_name));
        break;
    case panel_t::timeline:
        ui::text_muted(frame, "Another tab in the same bar.");
        break;
    }
    PYCO_UNUSED(tokens);
    ui::end_box(frame);
}

// What an app puts on a tab bar, per bar. Both callbacks take room from the tabs: the tabs' row is
// the bar's one growing child, so whatever these declare is packed against its edge and the tabs
// fold into the overflow that much sooner - nothing is measured and nothing is a frame late.
static void _dock_bar_leading(void *user_data, ui::builder_t frame, const ui::dock_tab_bar_t &bar)
{
    demo_t *demo = (demo_t *)user_data;
    if (bar.node != 1)
    {
        return; // the workspace's own menu belongs on one bar, not on every one of them
    }
    uint32_t glyph = 0;
    ui::icon_index(ui::builtin_icons(), "menu-2", &glyph);
    // "##name" is an icon-only square: the whole string names the control and nothing of it is
    // drawn, so the tooltip is what says what it is.
    if (ui::icon_button(frame, ui::builtin_icons(), glyph, "##panels", {.key = bar.node, .tooltip = "Panels"}))
    {
        demo->answered_dock = "the bar's leading control";
    }
}

static void _dock_bar_trailing(void *user_data, ui::builder_t frame, const ui::dock_tab_bar_t &bar)
{
    demo_t *demo = (demo_t *)user_data;
    uint32_t more = 0;
    ui::icon_index(ui::builtin_icons(), "dots-vertical", &more);
    if (ui::icon_button(frame, ui::builtin_icons(), more, "##panel options", {.key = bar.node, .tooltip = "Panel options"}))
    {
        demo->answered_dock = "the bar's trailing control";
    }
}

// The code editor: the one control here whose subject is a whole document. What a screenshot
// can show of it is the parts a person would otherwise have to type to see - the colors of a
// real language, the gutter with its marks, a folded block, a selection and several carets -
// and the three treatments beside it. The documents are the app's, made once and edited by the
// gallery like any other tool.
static const ui::code_marker_t GALLERY_MARKERS[] = {
    {.kind = ui::code_marker_kind_t::breakpoint, .line = 2},
    {.kind = ui::code_marker_kind_t::bookmark, .line = 9},
};

static void _seed_code(demo_t *demo)
{
    if (demo->code_ready)
    {
        return;
    }
    demo->code_ready = true;
    ui::set_code_language(&demo->document, pyco::text::language_psl());
    ui::set_code_text(&demo->document,
                      string("// every token kind the theme names\n"
                             "@fragment\n"
                             "float4 main(float2 uv, texture2d<float> albedo)\n"
                             "{\n"
                             "    float3 color = sample(albedo, uv).rgb;\n"
                             "    if (uv.x > 0.5)\n"
                             "    {\n"
                             "        color = pow(color, float3(2.2, 2.2, 2.2));\n"
                             "    }\n"
                             "    return float4(color, 1.0);\n"
                             "}\n"
                             "\n"
                             "#define PI 3.14159265\n"),
                      nullptr);
    ui::fold_code(&demo->document, &demo->document_view, 6, true);
    // The change bar's ranges, as a diff hands them over: bytes of the version the source took, a
    // line added or modified as the whole of its bytes and a removal as an empty range at the start
    // of the line the removed lines were above. A real diff takes a snapshot (`take_code_snapshot`)
    // and runs on a worker over its text; the gallery's is a table of lines, said in the bytes of the
    // version it takes alone, since it reads the text as it is.
    struct gallery_change_t
    {
        uint32_t line;
        ui::code_change_t kind;
    };
    static const gallery_change_t GALLERY_CHANGES[] = {
        {1, ui::code_change_t::added},
        {2, ui::code_change_t::added},
        {5, ui::code_change_t::modified},
        {8, ui::code_change_t::removed},
    };
    demo->document_changes = ui::add_code_source(&demo->document);
    uint64_t version = 0;
    ui::take_code_version(&demo->document, demo->document_changes, &version);
    for (uint32_t index = 0; index < PYCO_COUNT_OF(GALLERY_CHANGES); index++)
    {
        uint32_t begin = pyco::text::buffer_line_offset(demo->document.editor.buffer, GALLERY_CHANGES[index].line);
        uint32_t end = GALLERY_CHANGES[index].kind == ui::code_change_t::removed ? begin : pyco::text::buffer_line_offset(demo->document.editor.buffer, GALLERY_CHANGES[index].line + 1);
        demo->document_change_ranges[index] = {begin, end, GALLERY_CHANGES[index].kind, {}};
    }
    ui::publish_code_changes(&demo->document, demo->document_changes, version, demo->document_change_ranges, PYCO_COUNT_OF(GALLERY_CHANGES));
    pyco::text::caret_t carets[3] = {};
    carets[0] = {pyco::text::buffer_line_offset(demo->document.editor.buffer, 4) + 4, pyco::text::buffer_line_offset(demo->document.editor.buffer, 4) + 16, 0.0f};
    carets[1] = {pyco::text::buffer_line_offset(demo->document.editor.buffer, 9) + 11, pyco::text::buffer_line_offset(demo->document.editor.buffer, 9) + 11, 0.0f};
    carets[2] = {pyco::text::buffer_line_offset(demo->document.editor.buffer, 12) + 8, pyco::text::buffer_line_offset(demo->document.editor.buffer, 12) + 8, 0.0f};
    ui::attach_code_view(&demo->document, &demo->document_view); // its carets are placed before it is first drawn
    pyco::text::editor_set_carets(&demo->document.editor, demo->document_view.carets, carets, PYCO_COUNT_OF(carets));
    ui::set_code_language(&demo->code_wrapped, pyco::text::language_psl());
    ui::set_code_text(&demo->code_wrapped, string("float3 lighting = ambient + diffuse * shadow + specular * fresnel * roughness;\nfloat2 uv = coordinates;\n"), nullptr);
    ui::set_code_language(&demo->code_readonly, pyco::text::language_psl());
    ui::set_code_text(&demo->code_readonly, string("// generated - do not edit\nconst int count = 12;\nfloat weights[4];\n"), nullptr);
    ui::set_code_language(&demo->code_disabled, pyco::text::language_psl());
    ui::set_code_text(&demo->code_disabled, string("// unavailable\nfloat x = 0.0;\n"), nullptr);

    // The provider's document: a schema built in code, the `.pdoc` provider over it, and a file
    // with two mistakes in it. Nothing here is staged - `document::validate` is what reports
    // them, exactly as it does for the `document` example.
    document::schema_init(nullptr, &demo->code_schema);
    document::schema_type_t *node = document::schema_add_type(&demo->code_schema, {.name = "node", .name_rule = document::name_rule_t::required});
    document::schema_add_field(node, {.key = "position", .kind = document::field_kind_t::vector3, .default_value = "0, 0, 0"});
    document::schema_add_field(node, {.key = "label", .kind = document::field_kind_t::text, .optional = true});
    document::schema_add_field(node, {.key = "visible", .kind = document::field_kind_t::boolean, .default_value = "true"});
    document::editor_provider(&demo->code_language, &demo->code_schema, nullptr);
    ui::set_code_language(&demo->code_checked, pyco::text::language_pdoc());
    ui::set_code_text(&demo->code_checked,
                      string("node camera\n"
                             "- position: 0, 1.5, -6\n"
                             "- label: \"Main camera\"\n"
                             "\n"
                             "node light\n"
                             "- positon: 1, 2, 0\n"
                             "- visible: maybe\n"),
                      nullptr);
    ui::set_code_provider(&demo->code_checked, &demo->code_language.provider);
    // The caret parked on the typo, which is where the completion list has the most to say - the
    // schema's `position` against the `positon` that was typed. `--open hover` moves it to a key
    // the schema knows instead, since a hover about a key that is not a field is no hover at all.
    uint32_t key = pyco::text::buffer_line_offset(demo->code_checked.editor.buffer, 5) + 9;
    ui::attach_code_view(&demo->code_checked, &demo->checked_view); // its caret is placed before it is first drawn
    pyco::text::editor_set_selection(&demo->code_checked.editor, demo->checked_view.carets, key, key);
    // Asked once here rather than left to the delay: a screenshot run draws six frames in no time
    // at all and would never reach it. A person editing in the window gets the delay.
    ui::analyse_code(&demo->code_checked, 0.0, 0.0);
    ui::analyse_code(&demo->code_checked, 1000.0, 0.0);
}

// The gutter's lanes, with the data a gallery is allowed to invent: a change bar against the text
// and a blame column left of the numbers. The lane hands over a string and the view lays it out in
// its own face and truncates it to the width, so an app writing one touches no text API at all.

// What the gallery's text held where each change is - a version control's base, here a table: the lines a modified
// line replaced and the lines a removal took, by the change's first line. An added line had nothing there.
static const char *_gallery_base_lines(uint32_t first_line)
{
    switch (first_line)
    {
    case 5:
        return "    float3 color = albedo.sample(uv).rgb;";
    case 8:
        return "        color = saturate(color);";
    default:
        return nullptr;
    }
}

// The hunk under the change a press on the bar named: what was there, on the removed color's wash, in the code's own
// face and colors (`code_block`), and the actions a version control offers on it - here "Close" alone.
static void _gallery_peek(void *user_data, ui::builder_t builder, const ui::code_section_t &section, rectangle_t area)
{
    PYCO_UNUSED(section);
    demo_t *demo = (demo_t *)user_data;
    const ui::theme_t &tokens = ui::theme(builder);
    color_t wash = tokens.editor.change_removed;
    wash.a *= 0.14f;
    ui::begin_box(builder, {.id = "peek", .width = ui::fixed(area.width), .height = ui::fixed(area.height), .padding = ui::edges(8.0f, 4.0f), .gap = ui::points(4.0f), .style = {.fill = ui::solid(wash)}});
    const char *base = _gallery_base_lines(demo->peek.first_line);
    if (base)
    {
        ui::code_block(builder, string(base), {.language = pyco::text::language_psl(), .id = "base lines"});
    }
    else
    {
        ui::text_muted(builder, demo->peek.last_line > demo->peek.first_line ? "these lines were added: nothing was here" : "this line was added: nothing was here");
    }
    ui::begin_box(builder, {.id = "peek actions", .direction = ui::direction_t::row, .gap = ui::points(6.0f)});
    if (ui::button(builder, "Close"))
    {
        demo->peek_close = true; // acted on at the top of the next frame: the section is declared inside the view's solve
    }
    ui::text_muted(builder, "a version control's Stage and Unstage stand here");
    ui::end_box(builder);
    ui::end_box(builder);
}

static const char *_gallery_blame(void *user_data, uint32_t line)
{
    PYCO_UNUSED(user_data);
    static const char *WHO[] = {"ada 2d", "grace 3w", "ada 2d", "edin 1y", "grace 3w", "edin 1y"};
    return WHO[line % PYCO_COUNT_OF(WHO)];
}

static void _entry_code_editor(ui::builder_t frame, demo_t *demo)
{
    const ui::theme_t &tokens = ui::theme(frame);
    _seed_code(demo);
    ui::heading(frame, "A document, a view of it, and a language");
    _prose(frame, "The document is the app's struct - the buffer, the carets, the undo, the anchors and the folds; the view is the component's. Nothing per frame is "
                  "proportional to the file: the visible lines are laid out, the visible lines are colored, and the highlighter's frontier moves by a budget.");
    _prose(frame, "The gutter is a row of lanes: the marker column, the numbers with their fold chevrons, a blame column of the app's, and the change bar against the text.");
    _prose(frame, "Find floats over the text's top right, clear of the minimap, and the text does not move when it opens. Typing selects the nearest match from where "
                  "the caret stood; the chevron shows the replace row; with it shut, Cmd+G on macOS and F3 elsewhere search the whole file from the caret.");
    ui::begin_box(frame, {.id = "editor", .width = ui::grow(), .height = ui::fixed(300.0f), .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f)}, .overflow = ui::overflow_t::clip});
    ui::code_gutter_lane_t blame = {};
    blame.id = "blame";
    blame.width = 116.0f;
    blame.side = ui::code_lane_side_t::text; // outside everything the view owns, the change bar included
    blame.text = _gallery_blame;
    // Quieter than the code beside it: an annotation column is standing next to the thing it
    // annotates all day, so it reads as texture at a glance and as text when looked at - and it
    // stands on a ground of its own, a shade off the editor's, which is what says where the
    // gutter ends and the code begins without a rule between them.
    color_t annotation = tokens.text_muted;
    annotation.a *= 0.55f;
    blame.text_paint = ui::solid(annotation);
    // The editor's own background, which is what makes the column read as a margin of the code
    // rather than as one more column of the gutter - the change bar left of it is then the edge
    // of the gutter, and the names stand in the text's own ground. `editor.background` is unset
    // in most presets and falls back to the page's, exactly as the view's own fill does.
    blame.fill = ui::solid(tokens.editor.background.a > 0.0f ? tokens.editor.background : tokens.background);
    // The change bar takes presses (`changes_interactive`): a press on a mark asks `code_change_at` which change it is,
    // and opens a section under it - over the line, for a removal, which is where what is gone sat.
    if (demo->peek_close)
    {
        demo->peek_open = false;
        demo->peek_close = false;
    }
    ui::code_section_t peek_section = {};
    if (demo->peek_open)
    {
        bool removal = demo->peek.kind == ui::code_change_t::removed;
        peek_section.id = "hunk";
        peek_section.line = removal ? demo->peek.first_line : demo->peek.last_line;
        peek_section.side = removal ? ui::code_section_side_t::above : ui::code_section_side_t::below;
        peek_section.height = ui::code_row_height(frame) * 3.0f + 16.0f;
        peek_section.declare = _gallery_peek;
        peek_section.user_data = demo;
    }
    ui::code_editor_event_t event = ui::code_editor(frame, "source", &demo->document, &demo->document_view,
                                                    {.folding = true,
                                                     .indent_guides = true,
                                                     .whitespace = true,
                                                     .markers = GALLERY_MARKERS,
                                                     .marker_count = PYCO_COUNT_OF(GALLERY_MARKERS),
                                                     .change_sources = &demo->document_changes,
                                                     .change_source_count = 1,
                                                     .changes_interactive = true,
                                                     .lanes = &blame,
                                                     .lane_count = 1,
                                                     .sections = demo->peek_open ? &peek_section : nullptr,
                                                     .section_count = demo->peek_open ? 1u : 0u});
    if (event.gutter_clicked && event.gutter_lane && strcmp(event.gutter_lane, ui::CODE_CHANGES_LANE) == 0)
    {
        demo->peek_open = ui::code_change_at(demo->document, &demo->document_changes, 1, event.gutter_clicked - 1, &demo->peek);
    }
    // A headless run cannot press Command+F, so --open find|replace|goto asks the view for the
    // same thing through the same door a Find item in a menu would use.
    if (demo->stage_open && !demo->staged)
    {
        if (strcmp(demo->stage_open, "find") == 0 || strcmp(demo->stage_open, "replace") == 0)
        {
            demo->staged = true;
            ui::run_code_command(&demo->document_view, strcmp(demo->stage_open, "replace") == 0 ? ui::code_command_t::replace : ui::code_command_t::find);
        }
        else if (strcmp(demo->stage_open, "goto") == 0)
        {
            demo->staged = true;
            ui::run_code_command(&demo->document_view, ui::code_command_t::go_to_line);
        }
    }
    ui::end_box(frame);
    ui::text_muted(frame, ui::format(frame, "line %u, column %u   %u caret(s)   %s", event.line, event.column, event.caret_count, ui::code_modified(demo->document) ? "modified" : "saved"));

    ui::heading(frame, "Wrapped, read-only, disabled");
    _prose(frame, "Wrapping is the view's, not the document's: the same document in two views wraps in one and scrolls in the other. A read-only view keeps its "
                  "selection and its clipboard and draws no caret; a disabled one takes no press at all.");
    ui::begin_box(frame, {.id = "treatments", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(10.0f)});
    ui::begin_box(frame, {.id = "wrapped", .width = ui::grow(), .height = ui::fixed(110.0f), .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f)}, .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, "wrapped", &demo->code_wrapped, &demo->wrapped_view, {.wrap = true, .no_line_numbers = true});
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "readonly", .width = ui::grow(), .height = ui::fixed(110.0f), .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f)}, .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, "readonly", &demo->code_readonly, &demo->readonly_view, {.read_only = true});
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "disabled", .width = ui::grow(), .height = ui::fixed(110.0f), .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f)}, .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, "disabled", &demo->code_disabled, &demo->disabled_view, {.disabled = true});
    ui::end_box(frame);
    ui::end_box(frame);

    ui::heading(frame, "What a language brings");
    _prose(frame, "A provider answers what a lexer cannot know, and every answer names the version it was computed at - so the editor maps it through the buffer's "
                  "edit journal rather than asking the provider to be current. This one is document::editor_provider over a schema built in code: the squiggles and "
                  "the gutter marks below are document::validate's own problems, and they move with the text as it is edited.");
    ui::begin_box(frame, {.id = "checked", .width = ui::grow(), .height = ui::fixed(150.0f), .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f)}, .overflow = ui::overflow_t::clip});
    ui::code_editor(frame, "checked", &demo->code_checked, &demo->checked_view, {.indent_guides = true, .folding = true});
    // The three the provider answers, opened through the door an app's own menu items use - and
    // the only way a screenshot run opens any of them, since it can neither hold a chord nor rest
    // a pointer on a word. The hover this shows is the keyboard's, anchored at the caret.
    if (demo->stage_open && !demo->staged)
    {
        if (strcmp(demo->stage_open, "completion") == 0)
        {
            demo->staged = true;
            // A list over a view that does not have the keyboard would be a list nothing typed
            // into, so the view takes it first - which a person does by clicking in it and a
            // headless run has to ask for.
            ui::focus(frame, ui::child_id(ui::id(frame, "checked"), "view"));
            ui::run_code_command(&demo->checked_view, ui::code_command_t::trigger_completion);
        }
        else if (strcmp(demo->stage_open, "signature") == 0)
        {
            demo->staged = true;
            ui::run_code_command(&demo->checked_view, ui::code_command_t::trigger_signature);
        }
        else if (strcmp(demo->stage_open, "hover") == 0)
        {
            demo->staged = true;
            // Onto a key the schema does know: what the provider has to say about `position` is
            // its kind and its default, and about a key that is not a field it has nothing.
            uint32_t at = pyco::text::buffer_line_offset(demo->code_checked.editor.buffer, 1) + 4;
            pyco::text::editor_set_selection(&demo->code_checked.editor, demo->checked_view.carets, at, at);
            ui::run_code_command(&demo->checked_view, ui::code_command_t::show_hover);
        }
    }
    ui::end_box(frame);
    const pyco::text::diagnostic_t *problems = nullptr;
    uint32_t problem_count = ui::code_document_diagnostics(demo->code_checked, &problems);
    const pyco::text::buffer_t &checked = demo->code_checked.editor.buffer;
    for (uint32_t index = 0; index < problem_count; index++)
    {
        // Bytes of the text as it is now: the line and the column are the buffer's to say.
        uint32_t line = pyco::text::buffer_line_of(checked, problems[index].begin);
        uint32_t column = problems[index].begin - pyco::text::buffer_line_offset(checked, line);
        ui::text_muted(frame, ui::format(frame, "%u:%u  %.*s", line + 1, column + 1, (int)problems[index].message.length, problems[index].message.data), {.key = index + 1});
    }
}

static void _entry_docking(ui::builder_t frame, demo_t *demo)
{
    ui::heading(frame, "A workspace of panels");
    _prose(frame, "Split nodes over leaf nodes, each leaf a tab bar. The tree is the caller's plain data and round-trips through dock_layout / set_dock_layout - the library never touches a file.");

    if (!demo->workspace_staged)
    {
        _dock_stage(demo);
        demo->workspace_staged = true;
    }

    ui::begin_box(frame, {.id = "dock body", .width = ui::grow(), .height = ui::fixed(420.0f), .direction = ui::direction_t::row, .gap = ui::points(12.0f)});
    // --tabs narrows the dockspace itself rather than the window: five tabs in one bar with
    // 320 points to put them in is what folds the rest into the overflow menu.
    // The bar's own shape: a taller strip than the tabs standing in it, so the top of the bar is
    // clear (and draggable, with `titlebar`); rounded top corners; and a gap between the tabs, so
    // a rounded tab reads as a button rather than as one long run.
    ui::dock_event_t docked = ui::dockspace(frame, "workspace", &demo->workspace,
                                            {.width = demo->one_bar ? 320.0f : 0.0f,
                                             .tab_bar_height = demo->tab_bar_size,
                                             .tab_height = demo->tab_size,
                                             .tab_shape = demo->tab_shape,
                                             .tab_corner_radius = demo->tab_radius,
                                             .tab_gap = demo->tab_gap,
                                             .tab_accent_line = demo->tab_accent,
                                             .tabs_offset = 10.0f,
                                             .tabs_offset_trailing = 10.0f,
                                             .tab_bar_leading = _dock_bar_leading,
                                             .tab_bar_trailing = _dock_bar_trailing,
                                             .user_data = demo});
    for (uint32_t index = 0; index < PYCO_COUNT_OF(DOCK_PANEL_LABELS); index++)
    {
        uint64_t id = (uint64_t)index + 1;
        uint32_t glyph = 0;
        ui::icon_index(ui::builtin_icons(), DOCK_PANEL_ICONS[index], &glyph);
        if (ui::begin_panel(frame, &demo->workspace, id, DOCK_PANEL_LABELS[index], {.figures = &ui::builtin_icons(), .icon = glyph}))
        {
            _dock_panel_body(frame, demo, (panel_t)id);
            ui::end_panel(frame, &demo->workspace);
        }
    }
    ui::end_dockspace(frame, &demo->workspace);
    if (docked.closed)
    {
        demo->answered_dock = "panel closed";
    }
    else if (docked.selected)
    {
        demo->answered_dock = "tab selected";
    }
    else if (docked.layout_changed)
    {
        demo->answered_dock = "layout changed - save it";
    }

    ui::begin_box(frame, {.id = "dock notes", .width = ui::fixed(280.0f), .gap = ui::points(6.0f)});
    // The bar's shape is every one of the dockspace's options, driven live: a tab strip shorter
    // than the bar it stands in leaves the top clear (and draggable, with `titlebar`), the radius
    // rounds its two top corners, the gap sets a rounded tab apart from the next one, and the
    // accent line along the selected tab's top edge is opt-in.
    ui::text(frame, "The bar's shape");
    ui::checkbox(frame, "Accent line on the selected tab", &demo->tab_accent);
    ui::slider(frame, "Gap between tabs", &demo->tab_gap, {.minimum = 0.0, .maximum = 16.0, .step = 1.0, .show_value = true});
    ui::slider(frame, "Corner radius", &demo->tab_radius, {.minimum = 0.0, .maximum = 14.0, .step = 1.0, .show_value = true});
    ui::slider(frame, "Tab height", &demo->tab_size, {.minimum = 20.0, .maximum = 44.0, .step = 1.0, .show_value = true});
    ui::slider(frame, "Bar height", &demo->tab_bar_size, {.minimum = 24.0, .maximum = 56.0, .step = 1.0, .show_value = true});
    ui::separator(frame);
    ui::text(frame, "What it reports");
    ui::text_muted(frame, demo->answered_dock ? demo->answered_dock : "nothing yet");
    ui::text_wrapped(frame, "Drag a tab: onto another bar to join its tabs, onto a region's edge to split it, onto the dockspace's own edge to split the root. The drop is the core's drag and drop and the ghost is an overlay layer.");
    ui::text_wrapped(frame, "Drag a divider to move the split - the ratio changes on the frame the pointer moves, because declaration comes before the solve. A tab bar is the solver's collapsing row: narrow the window and what does not fit folds into the overflow menu.");
    ui::text_wrapped(frame, "A panel that stops being submitted keeps its place in the tree and only its tab goes, which is what makes a conditional panel come back where it was.");
    ui::text_wrapped(frame, "The controls at either end of a bar are the app's, declared through tab_bar_leading and tab_bar_trailing. They take their room from the tabs - the tabs' row is the bar's one growing child - so the tabs fold into the overflow that much sooner and nothing has to be measured.");
    ui::text_wrapped(frame, "The selected tab's outline is the theme's rather than an option: where a preset sets chrome_border - the two light ones and Tiniri Dark - the silhouette is stroked in it, open at the bottom into the content. Try --theme light: there the tab's fill and the bar are a handful of values apart, so it is what says which tab is selected.");
    for (uint32_t index = 0; index < PYCO_COUNT_OF(DOCK_PANEL_LABELS); index++)
    {
        uint64_t id = (uint64_t)index + 1;
        if (!ui::panel_shown(demo->workspace, id) && ui::button(frame, ui::format(frame, "Show %s", DOCK_PANEL_LABELS[index]), {.key = id}))
        {
            ui::show_panel(&demo->workspace, id);
        }
    }
    ui::end_box(frame);
    ui::end_box(frame);
}

static void _entry_tree(ui::builder_t frame, demo_t *demo)
{
    const ui::theme_t &tokens = ui::theme(frame);
    ui::heading(frame, "A tree of the caller's rows");
    _prose(frame, "Depth-first nodes in, a tree_t of two sorted id lists out. The tree is one item: it carries the keyboard, so the arrows, Home / End, Page Up / Down and Enter are its chords and no row is a tab stop.");

    ui::begin_box(frame, {.id = "tree body", .width = ui::grow(), .height = ui::fixed(320.0f), .direction = ui::direction_t::row, .gap = ui::points(12.0f)});
    ui::begin_box(frame, {.id = "well",
                          .width = ui::fixed(280.0f),
                          .height = ui::grow(),
                          .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(tokens.corner_radius)},
                          .overflow = ui::overflow_t::clip});
    ui::tree_event_t event = ui::tree_view(frame, &demo->tree, TREE_NODES, PYCO_COUNT_OF(TREE_NODES), {.multiple_selection = true});
    ui::end_box(frame);
    if (event.activated)
    {
        demo->answered_tree = "activated";
    }
    else if (event.toggled)
    {
        demo->answered_tree = "toggled";
    }
    else if (event.context_menu)
    {
        demo->answered_tree = "context menu";
    }
    else if (event.selection_changed)
    {
        demo->answered_tree = "selection changed";
    }

    ui::begin_box(frame, {.id = "notes", .width = ui::grow(), .gap = ui::points(6.0f)});
    ui::text(frame, "What it reports");
    ui::text_muted(frame, ui::format(frame, "%u selected, active %llu", demo->tree.selection.length, (unsigned long long)demo->tree.active));
    if (demo->answered_tree)
    {
        ui::text_muted(frame, demo->answered_tree);
    }
    ui::separator(frame);
    ui::text_wrapped(frame, "A press on the expander toggles and never selects - it is its own item inside the row, so the innermost one takes the press. Ctrl or Cmd adds to the selection, Shift takes a range from the anchor, and the anchor does not move on a range press, which is what lets a second one grow the same range.");
    ui::text_wrapped(frame, "The guides are drawn into each row's own buffer: through-lines for the levels whose subtree continues below, and a branch into this row that stops at the elbow on a last child.");
    ui::end_box(frame);
    ui::end_box(frame);

    // ---- icons, and controls at the trailing edge ----
    ui::heading(frame, "Icons before the label, controls after it");
    _prose(frame, "The row callback is handed the row from inside it: what it declares lands at the trailing edge and is a nested item, so a press on the lock or the overflow never selects the row.");
    ui::begin_box(frame, {.id = "decorated body", .width = ui::grow(), .height = ui::fixed(260.0f), .direction = ui::direction_t::row, .gap = ui::points(12.0f)});
    ui::begin_box(frame, {.id = "decorated well",
                          .width = ui::fixed(280.0f),
                          .height = ui::grow(),
                          .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(tokens.corner_radius)},
                          .overflow = ui::overflow_t::clip});
    ui::tree_node_t decorated_nodes[PYCO_COUNT_OF(TREE_LOCK_NODES_LABELS)] = {};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(TREE_LOCK_NODES_LABELS); index++)
    {
        uint32_t glyph = 0;
        ui::icon_index(ui::builtin_icons(), TREE_LOCK_PARENTS[index] ? "folder" : "file", &glyph);
        decorated_nodes[index] = {.id = index + 1,
                                  .depth = TREE_LOCK_DEPTHS[index],
                                  .label = demo->decorated_names[index],
                                  .figures = &ui::builtin_icons(),
                                  .icon = glyph,
                                  .has_children = TREE_LOCK_PARENTS[index]};
    }
    tree_decorated_t decorated_state = {demo, {}};
    ui::tree_event_t decorated_event = ui::tree_view(frame, &demo->decorated, decorated_nodes, PYCO_COUNT_OF(decorated_nodes),
                                                     {.multiple_selection = true, .row_callback = _tree_decorated_row, .user_data = &decorated_state});
    // `renamed` is told where the name is another than the field was given - Enter, or a press
    // somewhere else, after a change - and the tree has only reported it: the name is the app's
    // to take or to refuse. This entry refuses an empty one.
    if (decorated_event.renamed >= 1 && decorated_event.renamed <= PYCO_COUNT_OF(demo->decorated_names))
    {
        char *name = demo->decorated_names[decorated_event.renamed - 1];
        if (demo->decorated.rename_text[0])
        {
            snprintf(demo->renamed_tree, sizeof(demo->renamed_tree), "renamed %s to %s", name, demo->decorated.rename_text);
            snprintf(name, sizeof(demo->decorated_names[0]), "%s", demo->decorated.rename_text);
        }
        else
        {
            snprintf(demo->renamed_tree, sizeof(demo->renamed_tree), "%s kept its name: an empty one is refused here", name);
        }
    }
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "decorated notes", .width = ui::grow(), .gap = ui::points(6.0f)});
    ui::text(frame, "What the callback is for");
    ui::text_wrapped(frame, "A lock that shows while the row is hovered or while it is on - a rail of always-on icons reads as decoration rather than control - and an overflow button whose menu is named under the row's own id, so two rows never share one.");
    ui::text_wrapped(frame, "F2, or Rename in a row's menu, makes the name a field. Enter or a press somewhere else takes a changed name; Escape puts it back, whether or not anything was typed; a name left as it was is no rename and nothing is told.");
    if (demo->renamed_tree[0])
    {
        ui::text_muted(frame, demo->renamed_tree);
    }
    if (demo->menu_row)
    {
        ui::text_muted(frame, ui::format(frame, "delete chosen on row %llu", (unsigned long long)demo->menu_row));
    }
    ui::end_box(frame);
    ui::end_box(frame);

    // ---- a version control's marks ----
    // An editor's file tree says what changed against the last commit: the name and a status letter in the change's
    // color, a folder that holds changes a dot in it, and an ignored file dimmed. The tree holds no status model: the
    // app fills `label_color`, `badge` and `badge_color` per row every frame from whatever its version control answered.
    ui::heading(frame, "Rows that carry a status");
    _prose(frame, "`label_color` and `badge_color` color a row's name and its trailing text; {} is the core's own, and a dimmed row keeps either at half its alpha. Here the change bar's own tokens mark what changed against the last commit.");
    {
        const color_t modified = tokens.editor.change_modified;
        const color_t added = tokens.editor.change_added;
        uint32_t folder = 0;
        uint32_t file = 0;
        ui::icon_index(ui::builtin_icons(), "folder", &folder);
        ui::icon_index(ui::builtin_icons(), "file", &file);
        const ui::tree_node_t status_nodes[] = {
            {.id = 1, .depth = 0, .label = "src", .figures = &ui::builtin_icons(), .icon = folder, .badge = "\u2022", .badge_color = modified, .has_children = true},
            {.id = 2, .depth = 1, .label = "main.cpp", .figures = &ui::builtin_icons(), .icon = file, .badge = "M", .label_color = modified, .badge_color = modified},
            {.id = 3, .depth = 1, .label = "shapes.cpp", .figures = &ui::builtin_icons(), .icon = file, .badge = "A", .label_color = added, .badge_color = added},
            {.id = 4, .depth = 1, .label = "notes.md", .figures = &ui::builtin_icons(), .icon = file, .badge = "U", .label_color = added, .badge_color = added},
            {.id = 5, .depth = 1, .label = "util.cpp", .figures = &ui::builtin_icons(), .icon = file},
            {.id = 6, .depth = 0, .label = "build", .figures = &ui::builtin_icons(), .icon = folder, .has_children = true, .dimmed = true},
            {.id = 7, .depth = 0, .label = "README.md", .figures = &ui::builtin_icons(), .icon = file},
        };
        ui::begin_box(frame, {.id = "status well",
                              .width = ui::fixed(280.0f),
                              .height = ui::fixed(200.0f),
                              .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(tokens.corner_radius)},
                              .overflow = ui::overflow_t::clip});
        demo->status.default_expanded = true; // the folders open, so the changes are seen
        ui::tree_view(frame, &demo->status, status_nodes, PYCO_COUNT_OF(status_nodes));
        ui::end_box(frame);
    }

    // ---- a version control's changes panel ----
    ui::heading(frame, "A changes panel");
    _prose(frame, "Two roots, Staged Changes and Changes, and the files under the one each is in, in their status's color with "
                  "its letter. Hover a row for its actions: + stages, - unstages, and a group's row does it for the group. "
                  "Double-click or Enter on a file is where its diff opens.");
    {
        uint32_t folder = 0;
        uint32_t file = 0;
        ui::icon_index(ui::builtin_icons(), "folder", &folder);
        ui::icon_index(ui::builtin_icons(), "file", &file);
        // Built every frame from the app's own answer - here `staged`, a version control's status elsewhere - so a row
        // that was staged in the frame before stands under the other root now.
        ui::tree_node_t nodes[2 + PYCO_COUNT_OF(CHANGES_FILES)] = {};
        uint32_t node_count = 0;
        static const char *const COUNTS[] = {"0", "1", "2", "3", "4", "5"};
        for (uint32_t pass = 0; pass < 2; pass++)
        {
            bool staged_group = pass == 0;
            uint32_t root = node_count++;
            uint32_t members = 0;
            for (uint32_t index = 0; index < PYCO_COUNT_OF(CHANGES_FILES); index++)
            {
                if (((demo->changes_staged & (1u << index)) != 0) != staged_group)
                {
                    continue;
                }
                const changes_file_t &entry = CHANGES_FILES[index];
                color_t color = entry.kind == ui::code_change_t::added     ? tokens.editor.change_added
                                : entry.kind == ui::code_change_t::removed ? tokens.editor.change_removed
                                                                           : tokens.editor.change_modified;
                nodes[node_count++] = {.id = CHANGES_FILE_ROW + index,
                                       .depth = 1,
                                       .label = entry.name,
                                       .figures = &ui::builtin_icons(),
                                       .icon = file,
                                       .badge = entry.letter,
                                       .label_color = color,
                                       .badge_color = color};
                members++;
            }
            nodes[root] = {.id = staged_group ? CHANGES_STAGED_ROW : CHANGES_UNSTAGED_ROW,
                           .depth = 0,
                           .label = staged_group ? "Staged Changes" : "Changes",
                           .badge = COUNTS[members],
                           .has_children = members > 0};
            if (staged_group && members == 0)
            {
                node_count--; // git's own panel shows no staged group while nothing is staged
            }
        }
        ui::begin_box(frame, {.id = "changes body", .width = ui::grow(), .direction = ui::direction_t::row, .gap = ui::points(12.0f)});
        ui::begin_box(frame, {.id = "changes well",
                              .width = ui::fixed(280.0f),
                              .height = ui::fixed(220.0f),
                              .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(tokens.corner_radius)},
                              .overflow = ui::overflow_t::clip});
        demo->changes.default_expanded = true;
        ui::tree_event_t changes_event = ui::tree_view(frame, &demo->changes, nodes, node_count, {.multiple_selection = true, .row_callback = _changes_row, .user_data = demo});
        if (changes_event.activated >= CHANGES_FILE_ROW && changes_event.activated < CHANGES_FILE_ROW + PYCO_COUNT_OF(CHANGES_FILES))
        {
            const changes_file_t &opened = CHANGES_FILES[changes_event.activated - CHANGES_FILE_ROW];
            snprintf(demo->changes_said, sizeof(demo->changes_said), "open %s's diff: the File diff entry's page, over its two bases", opened.name);
        }
        ui::end_box(frame);
        ui::begin_box(frame, {.id = "changes notes", .width = ui::grow(), .gap = ui::points(6.0f)});
        ui::text_wrapped(frame, "The buttons are the row's own items, declared by `row_callback` at its trailing edge: a press on one never selects the row, and they show on the row the pointer is over.");
        ui::text_muted(frame, demo->changes_said[0] ? demo->changes_said : "Nothing done yet.");
        ui::end_box(frame);
        ui::end_box(frame);
    }

    // ---- drag and drop ----
    ui::heading(frame, "Rows that move");
    _prose(frame, "`drag_rows` makes every row a drag source and a drop target. The component does the gesture; what a drop *means* is the caller's data question, so the caller answers it - here by moving the subtree in its own array.");
    ui::begin_box(frame, {.id = "movable body", .width = ui::grow(), .height = ui::fixed(360.0f), .direction = ui::direction_t::row, .gap = ui::points(12.0f)});
    ui::begin_box(frame, {.id = "movable well",
                          .width = ui::fixed(280.0f),
                          .height = ui::grow(),
                          .style = {.fill = ui::solid(tokens.surface), .border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f), .corner_radius = ui::corners(tokens.corner_radius)},
                          .overflow = ui::overflow_t::clip});
    ui::tree_view(frame, &demo->movable, demo->movable_nodes, demo->movable_count, {.drag_rows = true, .row_callback = _tree_movable_row, .user_data = demo});
    ui::end_box(frame);
    // The dragged row's own edge belongs to the drag: with none in flight there is none, however
    // the drag ended - let go, cancelled, or with its row scrolled out of the window and not there
    // to hear the end, since a payload drag outlives the row it began on.
    if (!ui::drag_payload(frame))
    {
        demo->self_drop_row = 0;
    }
    // Applied *after* the tree: the nodes array it was handed is read for the whole call, and
    // reordering it underneath would be reading one tree and drawing another.
    if (demo->drop_source && demo->drop_target)
    {
        const char *what = _tree_label_of(*demo, demo->drop_source);
        bool self = demo->drop_source == demo->drop_target;
        if (_tree_move(demo, demo->drop_source, demo->drop_target, demo->drop_zone, demo->drop_depth))
        {
            if (self)
            {
                snprintf(demo->moved_tree, sizeof(demo->moved_tree), "moved \"%s\" out to level %u", what, demo->drop_depth);
            }
            else
            {
                const char *how = demo->drop_zone < 0 ? "before" : (demo->drop_zone > 0 ? "after" : "onto");
                snprintf(demo->moved_tree, sizeof(demo->moved_tree), "moved \"%s\" %s \"%s\"", what, how, _tree_label_of(*demo, demo->drop_target));
            }
        }
        else
        {
            snprintf(demo->moved_tree, sizeof(demo->moved_tree), "refused: a node cannot be dropped into its own subtree");
        }
        demo->drop_source = 0;
        demo->drop_target = 0;
    }
    ui::begin_box(frame, {.id = "movable notes", .width = ui::grow(), .gap = ui::points(6.0f)});
    ui::text(frame, "Where a drop lands");
    ui::text_wrapped(frame, "The edge zones reorder - before the target, or after its whole subtree, so \"below an open folder\" does not mean \"inside it\" - and the middle zone drops onto it: a folder takes the node as its last child and opens, a leaf takes it as its next sibling.");
    ui::text_wrapped(frame, "On an edge, the pointer's x picks the level: one indent step each, so sliding left across the tail's nesting drops the row back out at any level down to 0. The dragged row works its own after edge the same way - on the last row that is the only handle on \"below everything\", and dropping a row on its own edge un-nests it in place.");
    if (demo->moved_tree[0])
    {
        ui::text_muted(frame, demo->moved_tree);
    }
    ui::end_box(frame);
    ui::end_box(frame);
}

static void _entry_panes(ui::builder_t frame, demo_t *demo)
{
    const ui::theme_t &tokens = ui::theme(frame);
    ui::heading(frame, "A sidebar beside an editor, over a log");
    _prose(frame, "Drag either sash. The size is the caller's float, so the app persists it; the window resizing never writes it - only a drag does.");
    ui::begin_box(frame, {.id = "split", .width = ui::grow(), .height = ui::fixed(300.0f), .style = {.border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f)}});
    const ui::pane_options_t workspace = {.split = ui::split_axis_t::columns, .size = &demo->sidebar, .minimum_first = 120.0f};
    ui::begin_pane(frame, "workspace", workspace);
    _pane_filler(frame, "Sidebar", 12, tokens.background_recessed, false);
    ui::split_next(frame, workspace);
    const ui::pane_options_t editor = {.split = ui::split_axis_t::rows, .size = &demo->log_height, .track_second = true, .minimum_second = 60.0f};
    ui::begin_pane(frame, "editor", editor);
    _pane_filler(frame, "Editor", 14, tokens.background, false);
    ui::split_next(frame, editor); // the options again: the log is declared here, at this frame's size and floor
    _pane_filler(frame, "Log", 8, tokens.background_recessed, false);
    ui::end_pane(frame);
    ui::end_pane(frame);
    ui::end_box(frame);

    ui::heading(frame, "Proportional: both halves scale with the window");
    _prose(frame, "`proportional` makes the size a fraction of the region, which the solve resolves exactly - equal thirds are 1/3 outside and 1/2 inside.");
    ui::begin_box(frame, {.id = "thirds", .width = ui::grow(), .height = ui::fixed(160.0f), .style = {.border = ui::solid(tokens.border), .border_width = ui::pixels(1.0f)}});
    const ui::pane_options_t thirds = {.split = ui::split_axis_t::columns, .size = &demo->thirds, .proportional = true};
    ui::begin_pane(frame, "thirds", thirds);
    _pane_filler(frame, "One", 3, tokens.background_recessed, true);
    ui::split_next(frame, thirds);
    const ui::pane_options_t rest = {.split = ui::split_axis_t::columns, .proportional = true};
    ui::begin_pane(frame, "rest", rest);
    _pane_filler(frame, "Two", 3, tokens.background, true);
    ui::split_next(frame, rest);
    _pane_filler(frame, "Three", 3, tokens.background_recessed, true);
    ui::end_pane(frame);
    ui::end_pane(frame);
    ui::end_box(frame);
}

static void _sliders_cell(ui::builder_t frame, demo_t *demo, uint32_t row, uint32_t column)
{
    PYCO_UNUSED(row);
    ui::slider(frame, ui::format(frame, "##state%u", column), &demo->states_number[column], {.minimum = 0.0, .maximum = 4.0, .step = 0.1, .width = 100.0f});
}

static void _entry_sliders(ui::builder_t frame, demo_t *demo)
{
    static const char *rows[] = {"slider"};
    _state_grid(frame, demo, "Every state", nullptr, rows, PYCO_COUNT_OF(rows), _sliders_cell);

    ui::heading(frame, "A value on a track");
    _prose(frame, "Pressing the track jumps the handle there; pressing the handle picks it up where it was grabbed. The arrows move it too.");
    ui::begin_box(frame, {.id = "sliders", .width = ui::percent(0.6f), .gap = ui::points(10.0f)});
    ui::slider(frame, "Volume", &demo->volume, {.minimum = 0.0, .maximum = 1.0, .step = 0.01, .show_value = true});
    ui::slider(frame, "Balance", &demo->balance, {.minimum = -1.0, .maximum = 1.0, .step = 0.05});
    ui::slider(frame, "Quality", &demo->quality, {.minimum = 1.0, .maximum = 8.0, .show_value = true});
    ui::end_box(frame);

    ui::heading(frame, "Two handles: a span");
    _prose(frame, "A handle dragged past the other stops against it, so the one you grabbed is still the one you are holding.");
    ui::begin_box(frame, {.id = "ranges", .width = ui::percent(0.6f), .gap = ui::points(10.0f)});
    ui::range_slider(frame, "Exposure", &demo->range_low, &demo->range_high, {.minimum = -4.0, .maximum = 4.0, .step = 0.25, .show_value = true});
    ui::end_box(frame);

    ui::heading(frame, "States that are not the pointer's");
    ui::begin_box(frame, {.id = "states", .width = ui::percent(0.6f), .gap = ui::points(10.0f)});
    ui::slider(frame, "Read only", &demo->volume, {.minimum = 0.0, .maximum = 1.0, .step = 0.01, .read_only = true});
    ui::slider(frame, "Invalid", &demo->volume, {.minimum = 0.0, .maximum = 1.0, .step = 0.01, .invalid = true});
    ui::slider(frame, "Disabled##slider", &demo->volume, {.minimum = 0.0, .maximum = 1.0, .step = 0.01, .disabled = true});
    ui::end_box(frame);
}

// **Leader keys**: Command tapped alone, then Space, then the keys of a row - the hint panel is the context's own, shown
// once the leader is open and the keys have rested; nothing of it is declared here but the table.
static void _entry_leader(ui::builder_t frame, demo_t *demo)
{
    using application::key_t;
    ui::context_t context = ui::context(frame);
    if (!demo->leader_set)
    {
        static const ui::leader_row_t rows[] = {
            {{key_t::f}, 0, 1, "Find"},
            {{key_t::b}, 0, 2, "Blame"},
            {{key_t::g}, 0, 0, "Git"},
            {{key_t::g, key_t::s}, 0, 3, "Status"},
            {{key_t::g, key_t::c}, 0, 4, "Commit"},
            {{key_t::t}, 0, 5, "Terminal"},
        };
        demo->leader_set = ui::set_leader(context, {.modifier = application::MODIFIER_COMMAND, .key = key_t::space}) && ui::set_leader_rows(context, rows, PYCO_COUNT_OF(rows));
    }
    ui::leader_state_t state = ui::leader(context);
    if (state.command)
    {
        demo->leader_last = state.command;
        demo->leader_count++;
    }
    ui::heading(frame, "Leader keys");
    _prose(frame, "Tap Command alone (Control elsewhere), then press Space within a moment: the leader opens. Type f, b or t, or g then "
                  "s or c. Rest a moment and the panel lists the next keys; Backspace steps back, Escape closes, and a key with no "
                  "row is said and swallowed.");
    static const char *const NAMES[] = {"none yet", "Find", "Blame", "Status", "Commit", "Terminal"};
    char line[96];
    snprintf(line, sizeof(line), "Last command: %s (%u so far)%s", demo->leader_last < PYCO_COUNT_OF(NAMES) ? NAMES[demo->leader_last] : "?", demo->leader_count, state.open ? " - the leader is open" : "");
    ui::text(frame, line);
}

static void _entry_tags(ui::builder_t frame, demo_t *demo)
{
    ui::heading(frame, "Tag input");
    _prose(frame, "Type and press Enter, or paste a comma-separated list. Backspace in an empty entry takes the last chip back; "
                  "the x on a chip removes that one.");
    ui::begin_box(frame, {.id = "wide", .width = ui::percent(0.7f), .gap = ui::points(10.0f)});
    ui::tag_input(frame, "Keywords", &demo->tags);
    ui::end_box(frame);

    ui::heading(frame, "Empty");
    _prose(frame, "The entry's placeholder shows while there is neither a tag nor typed text.");
    ui::begin_box(frame, {.id = "empty", .width = ui::percent(0.7f)});
    ui::tag_input(frame, "Empty##tags", &demo->tags_empty);
    ui::end_box(frame);

    ui::heading(frame, "Wrapping");
    _prose(frame, "The frame is a wrapping row: chips flow onto the next line, and the entry drops to a line of its own "
                  "rather than being squeezed below the width a word needs.");
    ui::begin_box(frame, {.id = "narrow", .width = ui::fixed(260.0f)});
    ui::tag_input(frame, "Narrow##tags", &demo->tags_narrow);
    ui::end_box(frame);

    ui::heading(frame, "Focused and disabled");
    _prose(frame, "The frame carries the look: its border turns to focus_ring when the entry inside it has the keyboard. "
                  "A forced state shows it here, where a headless run has no keyboard to focus with.");
    ui::begin_box(frame, {.id = "focused", .width = ui::percent(0.7f)});
    ui::push_forced_state(frame, ui::control_state_t::focused);
    ui::tag_input(frame, "Focused##tags", &demo->tags_focused);
    ui::pop_forced_state(frame);
    ui::end_box(frame);
    ui::begin_box(frame, {.id = "disabled", .width = ui::percent(0.7f)});
    ui::tag_input(frame, "Disabled##tags", &demo->tags_disabled, {.disabled = true});
    ui::end_box(frame);
}

// ---- the shell --------------------------------------------------------------------------

// **Every entry comes to rest**: `--rest` walks the gallery on a hidden window,
// an entry at a time, until the context asks for nothing within the walk's window of two seconds -
// the one place every component is drawn in every state, so the one place a clock that never stops
// asking shows up wherever it is. At rest is nothing asked at all (`ui::next_frame` infinity), or a
// deadline the walk cannot see arrive: a frame asked for further off than its window - the
// calendar's midnight, where the clock's today is drawn - said with its time, so it is seen and not
// passed over. An entry that has not come to rest in two seconds is named and the run exits 1; an
// entry that animates by design is named with its reason and passes. The verdict is
// `application::rest_judge`'s, the loop's own asking beside the context's; which ui asker
// asked is `--inspect --item <label>`'s, in its Timing pane.
struct rest_walk_t
{
    bool active;
    application::rest_t state; // the entry judged, from the loop's time it was first drawn
    uint32_t rested;
    uint32_t designed;
    uint32_t failed;
};

static const char *_rest_reason(const char *label)
{
    if (strcmp(label, "Game controls") == 0)
    {
        return "its health bar is under the pulse threshold, and a pulse drawn asks for every frame";
    }
    return nullptr;
}

struct shell_t
{
    uint32_t selected;
    entry_t *entries;
    uint32_t entry_count;
    ui::theme_preset_t preset; // what the picker over the navigation column is showing
    demo_t demo;               // the values the entries' controls edit
    float32_t stage_scroll;    // --scroll <points>: where the page starts, since a headless run has no wheel
    uint32_t stage_scroll_frames;
};

static void _declare(ui::builder_t frame, shell_t *shell)
{
    const ui::theme_t &theme = ui::theme(frame);

    ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .direction = ui::direction_t::row, .style = {.fill = ui::solid(theme.background)}});

    // The navigation column. Its rows are text in a padded box, and the selection is the shell's
    // own index.
    ui::begin_box(frame, {.id = "navigation",
                          .width = ui::fixed(240.0f),
                          .height = ui::grow(),
                          .gap = ui::points(2.0f),
                          .padding = ui::edges(12.0f),
                          .overflow = ui::overflow_t::scroll,
                          .scrollbars = true,
                          .style = {.fill = ui::solid(theme.background_recessed)}});
    // The theme picker, over the entries: a dropdown is the component for "one of these", and a
    // gallery is the one place every preset has to be reachable without restarting the process.
    uint32_t picked = (uint32_t)shell->preset;
    if (ui::dropdown(frame, "##theme", PRESET_LABELS, PYCO_COUNT_OF(PRESET_LABELS), &picked))
    {
        shell->preset = (ui::theme_preset_t)picked;
        _apply_theme(ui::context(frame), shell->preset, shell->demo.tooltip_arrow);
    }
    ui::tooltip(frame, "The theme preset every entry is drawn in");
    ui::separator(frame);
    for (uint32_t index = 0; index < shell->entry_count; index++)
    {
        bool selected = index == shell->selected;
        // The navigation rows are items, so the gallery can be walked with the mouse. A selected row is
        // filled with `accent`: in the Default theme `surface_active` and `background_recessed`
        // are the same value, so a highlight in it would be invisible on this strip.
        ui::item_t row = ui::begin_item(
            frame,
            {.key = index + 1,
             .width = ui::grow(),
             .padding = ui::edges(8.0f, 5.0f),
             .style = {.fill = selected ? ui::solid(theme.accent) : (ui::interaction(frame, ui::id(frame, index + 1)).hovered ? ui::solid(theme.surface_hovered) : ui::paint_t{}),
                       .corner_radius = ui::corners(theme.corner_radius),
                       .text = selected ? ui::solid(theme.text_on_accent) : ui::paint_t{}}},
            {.role = ui::role_t::list_item});
        ui::text(frame, shell->entries[index].label);
        ui::end_box(frame);
        if (row.activated)
        {
            shell->selected = index;
        }
    }
    ui::end_box(frame);

    // The page.
    uint64_t page_id = ui::id(frame, "page");
    ui::begin_box(frame, {.id = "page",
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .gap = ui::points(8.0f),
                          .padding = ui::edges(20.0f, 16.0f),
                          .overflow = ui::overflow_t::scroll,
                          .scrollbars = true});
    if (shell->stage_scroll_frames > 0)
    {
        // A headless run has no wheel, so anything below the fold is asked for - for the first
        // few frames and then left alone, so a person in a window started this way can scroll on.
        // The solve clamps it: a value past the end settles at the last screenful.
        ui::set_scroll_offset(frame, page_id, {0.0, (float64_t)shell->stage_scroll});
        shell->stage_scroll_frames--;
    }
    if (shell->selected < shell->entry_count)
    {
        shell->entries[shell->selected].declare(frame, &shell->demo);
    }
    ui::end_box(frame);

    ui::end_box(frame);
}

// ---- --benchmark -------------------------------------------------------------------------
// The one measurement that can be made while both engines are in the tree: the same entry drawn
// by each, headless, for N frames. A **median and a 99th percentile**, never a mean - a frame
// budget is about the worst frames, and one 4 ms hitch in six hundred disappears into an average.
// The first `--warmup` frames are thrown away: the atlas is empty on the first, every layout is
// new, and a control's state does not exist until it has been declared once.
//
// The `frame` series is the wall clock around the core's own calls and nothing else - not the
// swapchain, not the present - so the number is the ui's own cost and nothing the window charges
// for. Everything below it is the core's own phase record, which it keeps whether or not the
// inspector is shown.
constexpr uint32_t BENCHMARK_MAXIMUM_FRAMES = 2048;

enum class series_t : uint32_t
{
    frame = 0,
    input,
    declaration,
    measure,
    layout,
    emit,
    upload,
    draw,
    count,
};

static const char *SERIES_LABELS[] = {"frame (ui calls)", "  input", "  declaration", "  measure", "  layout", "  emit", "  upload", "  draw"};

struct benchmark_t
{
    bool active;
    uint32_t warmup;
    uint32_t frames;
    uint32_t collected;
    ui::frame_statistics_t last;
    float64_t samples[(uint32_t)series_t::count][BENCHMARK_MAXIMUM_FRAMES];
};

// Static on purpose: a run under --track-memory has to measure the gallery and not the benchmark's
// own hundred kilobytes of samples.
static benchmark_t BENCHMARK;
static float64_t SORTED[BENCHMARK_MAXIMUM_FRAMES];

static int _compare_samples(const void *left, const void *right)
{
    float64_t first = *(const float64_t *)left;
    float64_t second = *(const float64_t *)right;
    return first < second ? -1 : (first > second ? 1 : 0);
}

static float64_t _percentile(const float64_t *sorted, uint32_t count, float64_t fraction)
{
    if (count == 0)
    {
        return 0.0;
    }
    uint32_t index = (uint32_t)(fraction * (float64_t)(count - 1) + 0.5);
    return sorted[index < count ? index : count - 1];
}

static void _benchmark_record(float64_t frame_microseconds, const ui::frame_statistics_t &statistics)
{
    if (BENCHMARK.collected >= BENCHMARK.frames)
    {
        return;
    }
    uint32_t slot = BENCHMARK.collected++;
    BENCHMARK.samples[(uint32_t)series_t::frame][slot] = frame_microseconds;
    BENCHMARK.samples[(uint32_t)series_t::input][slot] = statistics.input;
    BENCHMARK.samples[(uint32_t)series_t::declaration][slot] = statistics.declaration + statistics.inspector;
    BENCHMARK.samples[(uint32_t)series_t::measure][slot] = statistics.measure;
    BENCHMARK.samples[(uint32_t)series_t::layout][slot] = statistics.layout;
    BENCHMARK.samples[(uint32_t)series_t::emit][slot] = statistics.emit;
    BENCHMARK.samples[(uint32_t)series_t::upload][slot] = statistics.upload;
    BENCHMARK.samples[(uint32_t)series_t::draw][slot] = statistics.draw;
    BENCHMARK.last = statistics;
}

static void _benchmark_report(const char *entry, bool software, const tracking_allocator_t *tracking)
{
    printf("\n");
    printf("benchmark: design_system (pyco base ui core, %s backend), entry \"%s\"\n", software ? "software" : "gpu", entry);
    printf("  %u frame(s) measured after %u warm-up frame(s), microseconds\n\n", BENCHMARK.collected, BENCHMARK.warmup);
    // The median says what a frame costs; the tail says whether the thing is smooth. A mean would
    // hide both.
    printf("  %-18s %10s %10s %10s %10s\n", "", "median", "p90", "p99", "worst");
    for (uint32_t series = 0; series < (uint32_t)series_t::count; series++)
    {
        memcpy(SORTED, BENCHMARK.samples[series], BENCHMARK.collected * sizeof(float64_t));
        qsort(SORTED, BENCHMARK.collected, sizeof(float64_t), _compare_samples);
        printf("  %-18s %10.1f %10.1f %10.1f %10.1f\n", SERIES_LABELS[series], _percentile(SORTED, BENCHMARK.collected, 0.5),
               _percentile(SORTED, BENCHMARK.collected, 0.9), _percentile(SORTED, BENCHMARK.collected, 0.99), _percentile(SORTED, BENCHMARK.collected, 1.0));
    }
    printf("\n  %u element(s), %u primitive(s), %u text leaf/leaves measured (%u on workers)\n",
           BENCHMARK.last.elements, BENCHMARK.last.primitives, BENCHMARK.last.texts, BENCHMARK.last.parallel_texts);
    if (tracking)
    {
        tracking_stats_t stats = tracking_stats(tracking);
        printf("  memory: peak %llu byte(s) in %llu block(s), live %llu in %llu, %llu allocation(s) total\n",
               (unsigned long long)stats.peak_bytes, (unsigned long long)stats.peak_count, (unsigned long long)stats.live_bytes,
               (unsigned long long)stats.live_count, (unsigned long long)stats.total_count);
        printf("  NOTE: --track-memory routes every allocation through the tracking allocator, so the times above are not comparable with a run without it.\n");
    }
    // A number without these is worse than no number: the caveats are the ones about this number
    // itself.
    printf("\n  caveats\n");
    printf("    - CPU only. `draw` is the cost of recording the draw, never the GPU's own time.\n");
    printf("    - one entry, not the whole gallery, and the navigation column around it is drawn every frame too.\n");
    printf("    - the core shapes its own text and rasterises its own glyphs: a cold run pays for the atlas, --warmup is why.\n\n");
}

// What the frame reads besides the gallery's own state: the frame is a function `run` calls, so
// what was `main`'s is a struct's.
struct loop_t
{
    shell_t *shell;
    application::window_t window;
    ui::context_t panel;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::context_t gpu;
#endif
    bool software;
    const char *screenshot_path;
    uint64_t screenshot_frame;
    uint64_t frame_index;
    rest_walk_t rest_walk;
};

static void _frame(void *user_data)
{
    loop_t *loop = (loop_t *)user_data;
    shell_t &shell = *loop->shell;
    application::window_t window = loop->window;
    ui::context_t panel = loop->panel;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::context_t gpu = loop->gpu;
    bool software = loop->software;
#endif
    const char *screenshot_path = loop->screenshot_path;
    uint64_t screenshot_frame = loop->screenshot_frame;
    uint64_t &frame_index = loop->frame_index;
    rest_walk_t &rest_walk = loop->rest_walk;
    if (application::key_pressed(window, application::key_t::escape) && !ui::wants_keyboard(panel))
    {
        application::request_quit();
    }

    // The clock around the core's own calls and nothing else: the swapchain and the present
    // are the window's cost, not the ui's. `render` / `present` is added to it below.
    float64_t ui_started = now();
    ui::builder_t frame = ui::begin(panel);
    _declare(frame, &shell);
    ui::end(frame);
    float64_t ui_elapsed = (now() - ui_started) * 1000000.0;

    // A frame's mistakes are diagnostics, not errors: an unbalanced box, an anonymous item,
    // a duplicate id. Printing them is what keeps the gallery honest as entries land.
    uint32_t diagnostic_count = 0;
    const ui::diagnostic_t *diagnostics = ui::diagnostics(panel, &diagnostic_count);
    for (uint32_t index = 0; index < diagnostic_count; index++)
    {
        log_warn("design_system: %s", diagnostics[index].message);
    }

#if defined(PYCO_NO_GRAPHICS)
    if (screenshot_path && frame_index + 1 == screenshot_frame)
    {
        ui::screenshot(panel, screenshot_path);
    }
    float64_t present_started = now();
    ui::present(panel);
    ui_elapsed += (now() - present_started) * 1000000.0;
#else
    if (software)
    {
        if (screenshot_path && frame_index + 1 == screenshot_frame)
        {
            ui::screenshot(panel, screenshot_path);
        }
        float64_t present_started = now();
        ui::present(panel);
        ui_elapsed += (now() - present_started) * 1000000.0;
    }
    else
    {
        graphics::commands_t commands = graphics::begin_frame(gpu);
        graphics::begin_window(commands, window);
        graphics::pass_description_t background = {};
        background.color_targets[0].load = graphics::load_action_t::clear;
        background.color_targets[0].clear = ui::theme(panel).background;
        graphics::begin_pass(commands, background);
        graphics::end_pass(commands);
        float64_t render_started = now();
        ui::render(panel, commands);
        ui_elapsed += (now() - render_started) * 1000000.0;
        if (screenshot_path && frame_index + 1 == screenshot_frame)
        {
            graphics::screenshot(gpu, screenshot_path);
        }
        graphics::end_window(commands);
        graphics::end_frame(commands);
    }
#endif
    frame_index++;
    if (rest_walk.active)
    {
        application::rest_verdict_t verdict = application::rest_judge(&rest_walk.state, ui::next_frame(panel));
        if (verdict != application::rest_verdict_t::waiting)
        {
            const char *label = GALLERY[shell.selected].label;
            const char *reason = _rest_reason(label);
            const char *said = application::rest_describe(rest_walk.state, allocator_temporary());
            if (verdict == application::rest_verdict_t::at_rest)
            {
                printf("at rest: %s, %.3f s - %s\n", label, rest_walk.state.held, said);
                rest_walk.rested++;
            }
            else if (reason)
            {
                printf("animates by design: %s - %s\n", label, reason);
                rest_walk.designed++;
            }
            else
            {
                printf("NOT AT REST: %s - still asking after %.1f s: %s; --inspect --item \"%s\" says which ui asker\n", label, rest_walk.state.held, said, label);
                rest_walk.failed++;
            }
            if (shell.selected + 1 < shell.entry_count)
            {
                shell.selected++;
                application::rest_begin(&rest_walk.state);
            }
            else
            {
                printf("design_system --rest: %u of %u entries at rest, %u animating by design, %u not at rest\n", rest_walk.rested, shell.entry_count, rest_walk.designed, rest_walk.failed);
                application::request_quit();
            }
        }
    }
    if (BENCHMARK.active)
    {
        // The core's phase record is complete only once render / present has charged its own
        // two to it, which is why this is read here and not after end().
        if (frame_index > BENCHMARK.warmup)
        {
            _benchmark_record(ui_elapsed, ui::statistics(panel));
        }
        if (BENCHMARK.collected >= BENCHMARK.frames)
        {
            application::request_quit();
        }
    }
    if (screenshot_path && frame_index >= screenshot_frame)
    {
        application::request_quit();
    }
}

int main(int argument_count, char **arguments)
{
    bool software = false;
    bool inspect = false;
    const char *screenshot_path = nullptr;
    uint64_t screenshot_frame = 10;
    const char *item_argument = nullptr;
    bool angled_tabs = false;             // --tab-shape angled: the trapezoid silhouette
    bool one_bar = false;                 // --tabs: every panel in one leaf, so the bar overflows
    bool histogram_log = false;           // --histogram-log: the Levels entry's switch starts on
    bool levels_auto = false;             // --levels-auto: the Levels entry opens with Auto applied
    float32_t scroll_argument = 0.0f;     // --scroll <points>: the page starts scrolled down
    float32_t zoom_argument = 0.0f;       // --zoom <percent>: the Canvas entry's zoom; 0 fits the picture
    const char *open_argument = nullptr;  // --open <layer>: a headless run cannot press a menu open
    const char *sheet_argument = nullptr; // --sheet <path>: a sprite sheet document the Game entry is skinned from
    const char *theme_document = nullptr; // --theme <path>: a theme file rather than a preset name
    int32_t window_width = 1280;
    int32_t window_height = 900;
    bool benchmark = false;
    bool rest = false; // --rest: every entry, until it asks for no frame
    bool track_memory = false;
    uint32_t benchmark_warmup = 60;
    uint32_t benchmark_frames = 600;
    ui::theme_preset_t preset = ui::theme_preset_t::default_theme;
    for (int argument_index = 1; argument_index < argument_count; argument_index++)
    {
        if (strcmp(arguments[argument_index], "--software") == 0)
        {
            software = true;
        }
        else if (strcmp(arguments[argument_index], "--inspect") == 0)
        {
            inspect = true;
        }
        else if (strcmp(arguments[argument_index], "--theme") == 0 && argument_index + 1 < argument_count)
        {
            // A preset's name, or a **theme document**: the two halves of such a file are its
            // `theme` records (the tokens) and its `style` records (the skin), read by the two
            // loaders, so the gallery pictures a file's skin exactly as a game would wear it.
            const char *name = arguments[++argument_index];
            bool named_preset = false;
            for (uint32_t theme_index = 0; theme_index < PYCO_COUNT_OF(PRESET_NAMES); theme_index++)
            {
                if (strcmp(name, PRESET_NAMES[theme_index]) == 0)
                {
                    preset = (ui::theme_preset_t)theme_index;
                    named_preset = true;
                }
            }
            if (!named_preset)
            {
                theme_document = name;
            }
        }
        else if (strcmp(arguments[argument_index], "--screenshot") == 0 && argument_index + 1 < argument_count)
        {
            screenshot_path = arguments[++argument_index];
        }
        else if (strcmp(arguments[argument_index], "--frames") == 0 && argument_index + 1 < argument_count)
        {
            screenshot_frame = (uint64_t)atoi(arguments[++argument_index]);
            benchmark_frames = (uint32_t)atoi(arguments[argument_index]); // the same number means the measured frames under --benchmark
        }
        else if (strcmp(arguments[argument_index], "--width") == 0 && argument_index + 1 < argument_count)
        {
            window_width = atoi(arguments[++argument_index]);
        }
        else if (strcmp(arguments[argument_index], "--height") == 0 && argument_index + 1 < argument_count)
        {
            window_height = atoi(arguments[++argument_index]);
        }
        else if (strcmp(arguments[argument_index], "--item") == 0 && argument_index + 1 < argument_count)
        {
            item_argument = arguments[++argument_index];
        }
        else if (strcmp(arguments[argument_index], "--open") == 0 && argument_index + 1 < argument_count)
        {
            open_argument = arguments[++argument_index];
        }
        else if (strcmp(arguments[argument_index], "--sheet") == 0 && argument_index + 1 < argument_count)
        {
            sheet_argument = arguments[++argument_index];
        }
        else if (strcmp(arguments[argument_index], "--tab-shape") == 0 && argument_index + 1 < argument_count)
        {
            angled_tabs = strcmp(arguments[++argument_index], "angled") == 0;
        }
        else if (strcmp(arguments[argument_index], "--benchmark") == 0)
        {
            benchmark = true;
        }
        else if (strcmp(arguments[argument_index], "--rest") == 0)
        {
            rest = true;
        }
        else if (strcmp(arguments[argument_index], "--track-memory") == 0)
        {
            track_memory = true;
        }
        else if (strcmp(arguments[argument_index], "--warmup") == 0 && argument_index + 1 < argument_count)
        {
            benchmark_warmup = (uint32_t)atoi(arguments[++argument_index]);
        }
        else if (strcmp(arguments[argument_index], "--scroll") == 0 && argument_index + 1 < argument_count)
        {
            scroll_argument = (float32_t)atof(arguments[++argument_index]);
        }
        else if (strcmp(arguments[argument_index], "--zoom") == 0 && argument_index + 1 < argument_count)
        {
            // The Canvas entry's zoom in percent - a headless run has no wheel to zoom with, and
            // the picture of a canvas at 400 % is the one with the pixel grid on it.
            zoom_argument = (float32_t)atof(arguments[++argument_index]);
        }
        else if (strcmp(arguments[argument_index], "--levels-auto") == 0)
        {
            // Auto pressed before the first frame, through the same function the button calls -
            // a headless run has no hand to press it with, and the picture after it is the check.
            levels_auto = true;
        }
        else if (strcmp(arguments[argument_index], "--histogram-log") == 0)
        {
            // The Levels entry's logarithmic axis: a switch on the page, and this is what a
            // headless run has in place of a hand to turn it on with.
            histogram_log = true;
        }
        else if (strcmp(arguments[argument_index], "--tabs") == 0)
        {
            // Every panel in one bar: more than a narrow dockspace fits, which is the only way a
            // headless run can picture the overflow the collapsing row folds them into.
            one_bar = true;
        }
    }

    // --track-memory: every context allocates through the tracking allocator, so the report says
    // what the gallery costs. The benchmark's own samples are static and never reach it.
    tracking_allocator_t tracking = {};
    allocator_t tracking_adapter = {};
    allocator_t *allocator = nullptr;
    if (track_memory)
    {
        tracking_init(&tracking);
        tracking_set_scope(&tracking, "design_system");
        tracking_adapter = tracking_allocator(&tracking);
        allocator = &tracking_adapter;
    }
    if (!application::init({.allocator = allocator})) // the gamepads kept, as the header says
    {
        log_error("%s", error());
        return 1;
    }
    // A benchmark run is headless: a hidden window is not composited, and nothing else on the
    // machine is asked to redraw because of it. So is the rest's walk - with sixty a second said on
    // every row, since a process whose only window it hid is held to no rate at all otherwise, and
    // the walk's two seconds are to be a known number of frames.
    application::window_t window =
        application::make_window({.title = "pyco base - design system", .width = window_width, .height = window_height, .hidden = benchmark || rest});
    if (rest)
    {
        application::set_pacing({.foreground = application::pacing_capped(60.0f), .background = application::pacing_capped(60.0f), .unseen = application::pacing_capped(60.0f)});
    }
    if (!application::is_valid(window))
    {
        log_error("%s", error());
        return 1;
    }

#if defined(PYCO_NO_GRAPHICS)
    PYCO_UNUSED(software); // the software backend is the only one in this build
    ui::context_t panel = ui::create({.allocator = allocator, .window = window, .theme = preset});
#else
    graphics::context_t gpu = {};
    if (!software)
    {
        // Validation off for a measured run: it is the same cost on both engines, but it is not
        // the cost either of them ships with.
        gpu = graphics::create({.debug = !benchmark, .allocator = allocator});
        // A benchmark is not paced by the display: the frames are timed one by one and the run
        // should take as long as the work does.
        if (!graphics::is_valid(gpu) || !graphics::claim(gpu, window, {.no_vertical_sync = benchmark}))
        {
            log_error("%s", error());
            return 1;
        }
    }
    ui::context_t panel = ui::create({.allocator = allocator, .graphics = gpu, .window = window, .theme = preset});
#endif
    if (!ui::is_valid(panel))
    {
        log_error("%s", error());
        return 1;
    }
    ui::show_inspector(panel, inspect);
    if (screenshot_path)
    {
        // A golden image must never read the clock, and an animation is a clock by another name.
        // A gallery entry forces its states, so the first frame is already settled anyway - this
        // is about the guarantee, not about what the picture happens to show.
        //
        // The **benchmark** keeps motion on. Every control
        // calls animated_state every frame and pays a map lookup under the context's motion lock
        // even when it is settled, which is exactly what an app pays and exactly what the number
        // is for; turning it off measured a library nobody ships. Nothing is mid-ramp in a
        // headless run, so what this reports is the settled cost - the floor, paid always.
        ui::set_motion_scale(panel, 0.0f);
    }

    shell_t shell = {.entries = GALLERY, .entry_count = PYCO_COUNT_OF(GALLERY), .preset = preset};
    // Arrows on, because a gallery is where the option is looked at; the Tooltips entry turns
    // them off again. The preset picker puts this back after every change, since set_theme(preset)
    // replaces every token.
    shell.demo.tooltip_arrow = true;
    _apply_theme(panel, preset, shell.demo.tooltip_arrow);
    shell.demo.segment = 1;
    shell.demo.shadows = true;
    shell.demo.fog = true;
    shell.demo.game_volume = 60.0f;
    shell.demo.game_health = 0.22f; // under the pulse threshold, so the Game entry's bar is pulsing
    shell.demo.game_tab = 1;
    shell.demo.game_belt[0] = 1; // a key, twelve scrolls, a star, an empty slot, and one that takes nothing
    shell.demo.game_belt_count[0] = 1;
    shell.demo.game_belt[1] = 2;
    shell.demo.game_belt_count[1] = 12;
    shell.demo.game_belt[2] = 3;
    shell.demo.game_belt_count[2] = 3;
    shell.demo.game_sound = true;
    // The Curves entry's three values, and every one of them is the app's: a tone curve of
    // `automatic` points, an easing the preset dropdown replaces, and the field's own.
    shell.demo.curve_tone.allocator = allocator;
    shell.demo.curve_shaped.allocator = allocator;
    shell.demo.curve_field_value.allocator = allocator;
    ui::curve_add(&shell.demo.curve_tone, {.position = {0.0f, 0.0f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&shell.demo.curve_tone, {.position = {0.35f, 0.2f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&shell.demo.curve_tone, {.position = {0.72f, 0.85f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&shell.demo.curve_tone, {.position = {1.0f, 1.0f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    shell.demo.curve_preset = 4; // out back, whose overshoot is the thing worth looking at
    ui::curve_set_easing(&shell.demo.curve_shaped, CURVE_PRESET_KINDS[shell.demo.curve_preset], &shell.demo.curve_fitted);
    shell.demo.curve_shaped.minimum_y = -0.25f;
    shell.demo.curve_shaped.maximum_y = 1.25f;
    ui::curve_set_easing(&shell.demo.curve_field_value, ui::easing_kind_t::in_out_cubic);
    // The Gradients entry's: the presets registered from code into this context's pool, and three
    // values of the app's own - the editor's starting from the first preset.
    for (uint32_t preset_index = 0; preset_index < PYCO_COUNT_OF(GRADIENT_PRESETS); preset_index++)
    {
        ui::register_gradient(panel, GRADIENT_PRESETS[preset_index], _gradient_preset(preset_index));
    }
    shell.demo.gradient_value = _gradient_preset(0);
    shell.demo.gradient_geometry = {.kind = gradient_kind_t::radial};
    shell.demo.gradient_states = _gradient_preset(1);
    shell.demo.gradient_field_value = _gradient_preset(2);
    // The Levels entry's: a histogram measured once, a value with its black and white already in
    // from the ends so the handles are somewhere worth looking at, and the tone curve over the
    // backdrop - a point below the diagonal, which is a darkened midtone.
    shell.demo.levels.master = {.input_black = 0.1f, .input_gamma = 1.25f, .input_white = 0.9f};
    shell.demo.levels_software = software;
#if !defined(PYCO_NO_GRAPHICS)
    shell.demo.levels_gpu = gpu;
#endif
    _levels_picture(&shell.demo, allocator);
    _tiles_generate(&shell.demo, allocator); // after the backend is known: a picture is a texture on one and a surface on the other
    if (levels_auto)
    {
        ui::levels_auto(&shell.demo.levels.master, shell.demo.histogram, (uint32_t)ui::histogram_channel_t::luminance);
        _levels_apply(&shell.demo);
    }
    shell.demo.levels_locked.master = {.input_black = 0.12f, .input_white = 0.8f};
    _diagram_build(&shell.demo, allocator);
    // The Canvas entry's: its picture, a guide on the horizon and one down the middle, and every
    // switch on - a zoom of 0 fits the picture on its first frame.
    _canvas_picture(&shell.demo, allocator);
    shell.demo.canvas.guides.allocator = allocator;
    list_push(&shell.demo.canvas.guides, {ui::canvas_axis_t::horizontal, 40.0f});
    list_push(&shell.demo.canvas.guides, {ui::canvas_axis_t::vertical, 48.0f});
    shell.demo.canvas.zoom = zoom_argument > 0.0f ? zoom_argument / 100.0f : 0.0f;
    shell.demo.canvas_checkerboard = true;
    shell.demo.canvas_grid = true;
    shell.demo.canvas_rulers = true;
    shell.demo.canvas_snap = true;
    // The Waveform entry's: its sound, a selection over the swell and the playhead pinned short of
    // it - paused, so a screenshot is the same picture on every machine.
    _waveform_sound(&shell.demo, allocator ? allocator : allocator_default());
    shell.demo.waveform.has_selection = true;
    shell.demo.waveform.selection_start = 0.9;
    shell.demo.waveform.selection_end = 1.35;
    shell.demo.waveform.playhead = 0.6;
    shell.demo.waveform_rms = true;
    shell.demo.histogram_logarithmic = histogram_log;
    shell.demo.curve_backdrop.allocator = allocator;
    ui::curve_add(&shell.demo.curve_backdrop, {.position = {0.0f, 0.0f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&shell.demo.curve_backdrop, {.position = {0.5f, 0.38f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    ui::curve_add(&shell.demo.curve_backdrop, {.position = {1.0f, 1.0f}, .in_mode = ui::curve_tangent_t::automatic, .out_mode = ui::curve_tangent_t::automatic});
    if (sheet_argument)
    {
        // A sheet is a document and its image is the artist's: the app loads both, registers the
        // pair under a name, and every sprite is "sheet/name" from then on. One call per backend,
        // because a paint carries a texture and a surface and a sheet registered both ways serves
        // either renderer.
        // `allocator` is null unless --track-memory, and the surface and the image both want a
        // real one: null means "the default" to a context and nothing at all to these.
        allocator_t *sheet_allocator = allocator ? allocator : allocator_default();
        image_t sheet_picture = {};
        if (!ui::sheet_load(sheet_argument, &shell.demo.game_sheet, sheet_allocator))
        {
            log_error("%s", error());
        }
        else if (!shell.demo.game_sheet.image_path || !image_load(&sheet_picture, sheet_allocator, shell.demo.game_sheet.image_path))
        {
            log_error("%s", error());
            ui::sheet_free(&shell.demo.game_sheet);
        }
        else if (shapes::surface_init(&shell.demo.game_image, sheet_allocator, sheet_picture.width, sheet_picture.height))
        {
            memcpy(shell.demo.game_image.pixels, sheet_picture.pixels, (size_t)sheet_picture.width * sheet_picture.height * 4);
            const char *sheet_name = shell.demo.game_sheet.name ? shell.demo.game_sheet.name : "sheet";
#if !defined(PYCO_NO_GRAPHICS)
            if (!software)
            {
                shell.demo.game_texture = graphics::make_texture(gpu, {.width = shell.demo.game_image.width, .height = shell.demo.game_image.height, .data = shell.demo.game_image.pixels, .data_size = shell.demo.game_image.width * shell.demo.game_image.height * 4, .label = "game sheet"});
                ui::register_sheet(panel, sheet_name, &shell.demo.game_sheet, shell.demo.game_texture);
            }
            else
#endif
            {
                ui::register_sheet(panel, sheet_name, &shell.demo.game_sheet, &shell.demo.game_image);
            }
            shell.demo.game_skinned = true;
            _apply_game_skin(panel, &shell.demo);
        }
        image_free(&sheet_picture);
    }
    if (theme_document)
    {
        // **After** the sheet, because a `style` record's `sprite` resolves against what
        // `register_sheet` recorded - and after `_apply_game_skin`, so a file that names a style
        // wins over the code that set it, which is what "a designer writes the skin" means.
        if (!ui::theme_load(panel, theme_document))
        {
            log_error("%s", error());
        }
        if (!ui::styles_load(panel, theme_document))
        {
            log_error("%s", error());
        }
        shell.demo.game_skinned = true; // the entry says which of the two it is drawing
    }
    shell.demo.filtering = 1;
    snprintf(shell.demo.name, sizeof(shell.demo.name), "Ada Lovelace");
    snprintf(shell.demo.search, sizeof(shell.demo.search), "normal map");
    snprintf(shell.demo.url, sizeof(shell.demo.url), "pyco.dev");
    snprintf(shell.demo.weight, sizeof(shell.demo.weight), "72.5");
    snprintf(shell.demo.secret, sizeof(shell.demo.secret), "correct horse");
    snprintf(shell.demo.notes, sizeof(shell.demo.notes), "Roughness stays low on the rims.\nThe normal map is 8 bit and banding shows at grazing angles.");
    snprintf(shell.demo.wrapped, sizeof(shell.demo.wrapped),
             "A wrapped area breaks its long lines at the width it is given, so the rows it grows by are the rows it draws and nothing scrolls sideways.");
    snprintf(shell.demo.growing, sizeof(shell.demo.growing), "Two rows to start with.");
    snprintf(shell.demo.scrolling, sizeof(shell.demo.scrolling),
             "The first line of six.\nA value taller than the rows it is given keeps its own offset, which the wheel and the thumb move.\n"
             "The caret is put back in view when it moves, and left alone when it does not.\nThe fourth line.\nThe fifth.\nThe last.");
    snprintf(shell.demo.code, sizeof(shell.demo.code), "if (rough < 0.04)\n\treturn specular;");
    shell.demo.exposure = 1.5f;
    shell.demo.roughness = 0.35f;
    shell.demo.samples = 256;
    shell.demo.frequency = 440.0;
    shell.demo.bounded = 8.0f;
    shell.demo.position = {1.0f, 0.0f, -2.5f};
    shell.demo.scaling = {1.0f, 1.0f, 1.0f};
    shell.demo.tiling = {4.0f, 4.0f};
    snprintf(shell.demo.path, sizeof(shell.demo.path), "textures/brass");
    shell.demo.volume = 0.72f;
    shell.demo.balance = -0.25f;
    shell.demo.quality = 6;
    shell.demo.thirds = 1.0f / 3.0f; // equal thirds: a third outside, a half inside
    // A source tree opens open, the way a scene hierarchy does; a file browser would leave this
    // off, and either way the list holds only what the person changed.
    shell.demo.tree.default_expanded = true;
    ui::tree_select(&shell.demo.tree, 4);
    shell.demo.tree.active = 4;
    shell.demo.decorated.default_expanded = true;
    for (uint32_t index = 0; index < PYCO_COUNT_OF(TREE_LOCK_NODES_LABELS); index++)
    {
        snprintf(shell.demo.decorated_names[index], sizeof(shell.demo.decorated_names[index]), "%s", TREE_LOCK_NODES_LABELS[index]);
    }
    shell.demo.locked = 1u << 2; // the key light starts locked, so the toggle has both states on screen
    shell.demo.movable.default_expanded = true;
    {
        const ui::tree_node_t movable[] = {
            {.id = 1, .depth = 0, .label = "Scene", .has_children = true},
            {.id = 2, .depth = 1, .label = "Terrain"},
            {.id = 3, .depth = 1, .label = "Water"},
            {.id = 4, .depth = 0, .label = "Lighting", .has_children = true},
            {.id = 5, .depth = 1, .label = "Sun"},
            {.id = 6, .depth = 1, .label = "Ambient"},
            {.id = 7, .depth = 0, .label = "Cameras", .has_children = true},
            {.id = 8, .depth = 1, .label = "Main", .has_children = true},
            {.id = 9, .depth = 2, .label = "Lens"},
        };
        memcpy(shell.demo.movable_nodes, movable, sizeof(movable));
        shell.demo.movable_count = PYCO_COUNT_OF(movable);
    }
    shell.demo.stage_open = open_argument;
    shell.stage_scroll = scroll_argument;
    shell.stage_scroll_frames = scroll_argument > 0.0f ? 4 : 0;
    shell.demo.tab_shape = angled_tabs ? ui::dock_tab_shape_t::angled : ui::dock_tab_shape_t::rectangle;
    shell.demo.tab_bar_size = 40.0f;
    shell.demo.tab_size = 30.0f;
    shell.demo.tab_radius = 6.0f;
    shell.demo.tab_gap = 4.0f;
    shell.demo.tab_accent = true;
    shell.demo.one_bar = one_bar;
    shell.demo.due = pyco::date(2026, 9, 18);
    shell.demo.reminder = pyco::date_time(2026, 9, 18, 9, 30);
    shell.demo.drag_list_row = -1;
    shell.demo.span_start = pyco::date(2026, 9, 7);
    shell.demo.span_end = pyco::date(2026, 9, 21);
    shell.demo.inline_day = pyco::date(2026, 9, 14);
    snprintf(shell.demo.material, sizeof(shell.demo.material), "Brushed brass");
    snprintf(shell.demo.engine, sizeof(shell.demo.engine), "Vulkan");
    shell.demo.tint = pyco::color_rgb8(0x4c, 0x8b, 0xf5);
    shell.demo.glow = pyco::color_rgb8(0xff, 0x9d, 0x2e, 0xb0);
    shell.demo.inline_color = pyco::color_rgb8(0x7b, 0xd3, 0x89);
    shell.demo.projection = 1;
    shell.demo.compression = 1;
    shell.demo.sample_rate = 1;
    shell.demo.word_wrap = true;
    shell.demo.range_low = -1.5f;
    shell.demo.range_high = 2.25f;
    snprintf(shell.demo.object_name, sizeof(shell.demo.object_name), "Terrain chunk");
    snprintf(shell.demo.object_shader, sizeof(shell.demo.object_shader), "float3 albedo = base * tint;\nreturn float4(albedo, 1.0);");
    shell.demo.object_visible = true;
    shell.demo.object_position = {12.5f, 0.0f, -4.0f};
    shell.demo.object_mass = 2.4f; // off its default, so the modified marker and its revert show
    shell.demo.object_friction = 0.5f;
    shell.demo.object_layer = 3;
    shell.demo.object_tint = pyco::color_rgb8(0x8f, 0xc7, 0x5e);
    shell.demo.object_shading = 2;
    shell.demo.object_shadows = true;
    snprintf(shell.demo.object_notes, sizeof(shell.demo.object_notes), "Chunk 14 of the heightfield.\nRebuilt when the terrain is saved.");
    for (uint32_t index = 0; index < PYCO_COUNT_OF(shell.demo.states_number); index++)
    {
        shell.demo.states_number[index] = 1.5f;
    }
    static const char *const SEEDED_TAGS[] = {"metal", "roughness", "normal map"};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(SEEDED_TAGS); index++)
    {
        ui::add_tag(&shell.demo.tags, SEEDED_TAGS[index]);
        ui::add_tag(&shell.demo.tags_narrow, SEEDED_TAGS[index]);
        ui::add_tag(&shell.demo.tags_focused, SEEDED_TAGS[index]);
        ui::add_tag(&shell.demo.tags_disabled, SEEDED_TAGS[index]);
    }
    if (item_argument)
    {
        for (uint32_t index = 0; index < shell.entry_count; index++)
        {
            if (_matches(GALLERY[index].label, item_argument))
            {
                shell.selected = index;
                break;
            }
        }
    }

    rest_walk_t rest_walk = {};
    rest_walk.active = rest;
    if (rest)
    {
        shell.selected = 0;
        application::rest_begin(&rest_walk.state);
    }
    BENCHMARK.active = benchmark;
    BENCHMARK.warmup = benchmark_warmup;
    BENCHMARK.frames = benchmark_frames < BENCHMARK_MAXIMUM_FRAMES ? benchmark_frames : BENCHMARK_MAXIMUM_FRAMES;

    static loop_t loop = {};
    loop.shell = &shell;
    loop.window = window;
    loop.panel = panel;
#if !defined(PYCO_NO_GRAPHICS)
    loop.gpu = gpu;
#endif
    loop.software = software;
    loop.screenshot_path = screenshot_path;
    loop.screenshot_frame = screenshot_frame;
    loop.rest_walk = rest_walk;
    // At rest until there is a reason to draw, at every level. A run that counts
    // frames - a screenshot, the benchmark - states none of its own and runs continuously
    // (decision 9); the rest's walk said its sixty a second above.
    if (!rest && !screenshot_path && !benchmark)
    {
        application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand(), .unseen = application::pacing_on_demand()});
    }
    application::run(_frame, &loop);
    rest_walk = loop.rest_walk;
    if (BENCHMARK.active)
    {
        _benchmark_report(GALLERY[shell.selected].label, software, track_memory ? &tracking : nullptr);
    }

    ui::destroy(panel);
    ui::clear_properties(&shell.demo.properties);
    ui::clear_dock(&shell.demo.workspace);
    ui::curve_free(&shell.demo.curve_tone);
    ui::curve_free(&shell.demo.curve_shaped);
    ui::curve_free(&shell.demo.curve_field_value);
    ui::curve_free(&shell.demo.curve_backdrop);
    ui::histogram_free(&shell.demo.histogram);
    ui::histogram_free(&shell.demo.levels_result);
    shapes::surface_free(&shell.demo.levels_before);
    shapes::surface_free(&shell.demo.levels_after);
    ui::canvas_free(&shell.demo.canvas);
    diagram::graph_free(&shell.demo.diagram);
    shapes::surface_free(&shell.demo.canvas_image);
    ui::clear_tile_view(&shell.demo.tiles);
    for (uint32_t index = 0; index < TILE_DEMO_PICTURES; index++)
    {
        shapes::surface_free(&shell.demo.tile_pictures[index]);
    }
    free(shell.demo.waveform_allocator, shell.demo.waveform_sound, sizeof(float32_t) * WAVEFORM_DEMO_FRAMES * 2);
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(gpu))
    {
        graphics::destroy(gpu, shell.demo.levels_before_texture);
        graphics::destroy(gpu, shell.demo.levels_after_texture);
        graphics::destroy(gpu, shell.demo.canvas_texture);
        for (uint32_t index = 0; index < TILE_DEMO_PICTURES; index++)
        {
            graphics::destroy(gpu, shell.demo.tile_textures[index]);
        }
    }
#endif
    ui::free_code_view(&shell.demo.document, &shell.demo.document_view);
    ui::free_code(&shell.demo.document);
    ui::free_code_view(&shell.demo.code_wrapped, &shell.demo.wrapped_view);
    ui::free_code(&shell.demo.code_wrapped);
    ui::free_code_view(&shell.demo.code_readonly, &shell.demo.readonly_view);
    ui::free_code(&shell.demo.code_readonly);
    ui::free_code_view(&shell.demo.code_disabled, &shell.demo.disabled_view);
    ui::free_code(&shell.demo.code_disabled);
    ui::free_code_view(&shell.demo.code_sections, &shell.demo.sections_view);
    ui::free_code(&shell.demo.code_sections);
    ui::free_code_view(&shell.demo.code_peek, &shell.demo.peek_view);
    ui::free_code(&shell.demo.code_peek);
    ui::free_code_view(&shell.demo.code_diff, &shell.demo.diff_view);
    ui::free_code(&shell.demo.code_diff);
    ui::free_code_view(&shell.demo.code_hint, &shell.demo.hint_view);
    ui::free_code(&shell.demo.code_hint);
    ui::free_code_view(&shell.demo.file_diff, &shell.demo.file_diff_view);
    ui::free_code(&shell.demo.file_diff);
    list_free(&shell.demo.file_diff_ranges);
    ui::free_code_view(&shell.demo.code_checked, &shell.demo.checked_view);
    ui::free_code(&shell.demo.code_checked); // the provider is told the document is gone first
    document::free_editor_provider(&shell.demo.code_language);
    document::schema_destroy(&shell.demo.code_schema);
    shapes::surface_free(&shell.demo.game_image);
    ui::sheet_free(&shell.demo.game_sheet);
    ui::clear_tags(&shell.demo.tags);
    ui::clear_tags(&shell.demo.tags_empty);
    ui::clear_tags(&shell.demo.tags_narrow);
    ui::clear_tags(&shell.demo.tags_focused);
    ui::clear_tags(&shell.demo.tags_disabled);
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
        tracking_free(&tracking);
    }
    return rest_walk.failed ? 1 : 0;
}
