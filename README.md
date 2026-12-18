# pyco base

A small orthodox-C++ base for building tools and apps on SDL3's GPU API, with a
sokol/raylib-flavoured interface, SDL3_mixer audio and its own immediate-mode UI
engine and component library on top.

## Design system

The `design_system` example is a gallery of every ui component in every state, on any of the
theme presets. A few of its pages:

| | |
|:---:|:---:|
| ![Charts: lines, grouped bars, a calendar axis, bubbles, a donut and a surface in space](docs/images/design-system-charts.png)<br>**Charts** - in the plane and in space | ![Diagram: nodes holding the library's own controls on a canvas that pans and zooms](docs/images/design-system-diagram.png)<br>**Diagram** - nodes, frames and wires on a canvas that pans and zooms |
| ![Code editor: a shader in color with its gutter, a fold, a selection and three carets](docs/images/design-system-code-editor.png)<br>**Code editor** - gutter lanes, folds, multiple carets, a language provider | ![Data grid in the Tiniri Light theme: a million rows, a selection and a cell being typed into](docs/images/design-system-data-grid.png)<br>**Data grid** - virtualised on both axes (Tiniri Light) |
| ![Dates and times: every state of the date and time fields, a span and the calendar](docs/images/design-system-dates-and-times.png)<br>**Dates and times** - typed segment by segment or picked | ![Docking: a workspace of tabbed panels split around an editor](docs/images/design-system-docking.png)<br>**Docking** - split nodes over tab bars, a layout the app keeps |

Each picture is one run of the example:

```
build/debug/bin/design_system --item "<page>" --theme <preset> --screenshot <file>.png --frames 6
```

## Layout

```
pyco_base/pyco_base.h       public API - the only header users include (namespace pyco)
pyco_base/pyco_sdl.h        escape hatches into SDL / SDL_GPU / SDL_mixer (reach through, don't fork)
pyco_base/pyco_shaders.h    shader compiler API (pyco::shaders, libpyco-shaders.a)
pyco_base/pyco_svg.h        SVG front end API (pyco::svg, libpyco-svg.a)
pyco_base/pyco_json.h       JSON for talking to other programs (pyco::json, libpyco-json.a)
pyco_base/pyco_git.h        git through the git program (pyco::git, libpyco-git.a)
pyco_base/icons/            the built-in icon set's names; target pyco-builtin-icons regenerates builtin_icons.h
pyco_base/config/           pyco_base_config.h (constexpr config; override via PYCO_CONFIG_DIR)
pyco_base/src/              internal.h (the cross-module seams), shapes, filesystem, fonts, audio, jobs
pyco_base/src/core/         logging, memory, threads, strings and color, date_time, hashing, math, random, image
pyco_base/src/document/     the .pdoc format, a file per pipeline stage, and its schema and editor provider
pyco_base/src/nodes/        the typed tree with columnar storage
pyco_base/src/diagram/      diagram::graph_t: graph, edits, walks, copies, document, outlines, router, separation, guides
pyco_base/src/application/  the process: the loop, pacing and the wait, windows, events, input, drag, apple.mm
pyco_base/src/graphics/     SDL_GPU behind pyco base's handles
pyco_base/src/ui/           the ui engine; components/ is the component library on the public core alone
                            (game/, editor/, grid/, charts/, authoring/, diagram/ among it)
pyco_base/src/text/         faces, the atlas, layout and boundaries, and the editing core
pyco_base/shaders/          the shader compiler (MSL + HLSL) and its language provider
pyco_base/svg/              the SVG front end
pyco_base/json/             JSON: a message opened whole, a cursor over it
pyco_base/git/              git: the git program's machine forms over the process module
tools/                      pyco-shaderc, pyco-svgc, pyco-sheetc; vscode-pdoc
cmake/                      the static archive rule and its check that no member name appears twice
tests/                      core/ (pyco-base-tests; case.cpp is pyco-base-case), ui/ (golden pages),
                            shaders/, svg/, json/, git/, link/, tsan/, subdirectory/ (pyco base in a parent project)
examples/                   a program per feature, the tools built from the components, and three games
docs/                       reference documentation
thirdparty/                 SDL3, SDL3_mixer, stb, fonts, the Tabler icon set (vendored);
                            THIRD-PARTY-NOTICES.txt at the root ships with a binary
```

## Build

```
cmake --preset debug && cmake --build --preset debug     # -> build/debug/bin/cube
cmake --preset release && cmake --build --preset release
cmake --preset dist && cmake --build --preset dist       # stripped, debug info in cube.dSYM
```

In VS Code, F5 builds the library + example and launches it under lldb
(`cube (Debug)` / `cube (Release)` in the debug dropdown).

Everything is static. `libpyco-base.a` already contains SDL3 and SDL3_mixer, so an
app links `pyco-base` and nothing else; the only remaining dependencies are the OS frameworks
SDL needs, which the `pyco-base` CMake target carries as usage requirements.

An app builds pyco base with `add_subdirectory` and needs nothing else of its own for it - no C++ standard,
no build type, no Objective-C++: `docs/building.md`, "Consuming pyco base from another project".

## Conventions

- Structs only. No classes, virtuals, constructors/destructors, smart pointers, lambdas, exceptions, RTTI.
- Everything in `namespace pyco`; modules are `application`, `filesystem`, `document`, `nodes`,
  `diagram`, `shapes`, `text`, `graphics`, `ui`, `audio`, `jobs` (and `shaders`, `svg`, `json`, `git` in their
  own libraries). No prefixes except on macros (`PYCO_ASSERT`).
- Every enum is `enum class name_t : uint32_t` with lowercase enumerators and a valid zero value.
- Every struct is valid when zero-initialised: `foo_t foo = {};`. Enum value 0 is the default.
- Anything that allocates takes an `allocator_t*`. `allocator_temporary()` is a per-frame arena.
- Resources are `handle_t` (64-bit: index / type / generation, bits set in `pyco_base_config.h`),
  wrapped per type so `graphics::destroy(gpu, buffer)` and `audio::stop(mixer, instance)` are overloads.
- `constexpr` for constants; macros only where the preprocessor is genuinely needed.
- Full words, no abbreviations: `description`, `command_buffer`, `slot_index` - never `desc`, `cmd`, `i`.
- Types are the `<stdint.h>` names plus `float32_t` / `float64_t`. Types end in `_t`.
- Operator overloads exist for the math types only (`position + velocity * delta_time`).
- `pyco_base.h` never includes SDL. `pyco_sdl.h` does, on purpose.
- Math is left-handed, depth 0..1, column-major - SDL_GPU's own convention. Nothing is flipped.

## Frame skeleton

```cpp
using namespace pyco;

struct app_t { application::window_t window; graphics::context_t gpu; ui::context_t panel; };

static void frame(void *user_data)                            // pyco base calls it: after an iteration, and on every tick of a resize
{
    app_t *app = (app_t *)user_data;
    if (application::key_pressed(app->window, application::key_t::escape))
    {
        application::request_quit();
    }
    ui::builder_t panel_frame = ui::begin(app->panel); /* controls */ ui::end(panel_frame);
    graphics::commands_t commands = graphics::begin_frame(app->gpu); // the frame's command buffer
    if (!handle_is_valid(commands.handle))
    {
        return;
    }
    if (graphics::begin_window(commands, app->window))        // per claimed window; false when nobody can see it
    {
        graphics::begin_pass(commands, pass);                 // color_targets[0] unset -> the window's backbuffer
        graphics::apply_pipeline(commands, ...); graphics::apply_bindings(commands, ...); graphics::draw(commands, ...);
        graphics::end_pass(commands);
        ui::render(app->panel, commands);                     // the ui in its own depth-less pass over the backbuffer
        graphics::end_window(commands);                       // blits backbuffer -> swapchain
    }
    graphics::end_frame(commands);                            // submits; a job's own commands (begin_commands / submit) go in submit order
}

int main()
{
    application::init();                                                       // the process: SDL, events, time
    app_t app = {};
    app.window = application::make_window({.title = "tool"});
    app.gpu = graphics::create({.debug = true});                               // one device
    graphics::claim(app.gpu, app.window, {.depth_format = graphics::texture_format_t::depth32f});
    app.panel = ui::create({.graphics = app.gpu, .window = app.window});       // optional, one per window; without a gpu it presents itself (present)
    audio::context_t mixer = audio::create();                                  // optional

    // a tool: at rest until there is a reason to draw - a game says nothing here
    application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand()});
    application::run(frame, &app);                                             // returns when quit is requested

    audio::destroy(mixer); ui::destroy(app.panel); graphics::destroy(app.gpu); application::destroy(app.window); application::shutdown();
}
```

`run` calls the frame after every iteration of the loop a frame follows and, while the OS holds
the loop (a window's edge dragged on macOS; a window resized or moved, or a menu open, on
Windows), on every tick the OS grants: the window is redrawn as it is resized and nothing of the
app stands still. **A tool says it is at rest until there is a reason to draw** - input, a worker's
result, a frame its ui asks for - and sleeps in the OS otherwise; a game says nothing, and draws at
the display's rate in front and thirty a second behind another window. The loop's other form is
`while (application::poll()) { ...the frame's body... }`, where the app calls its own frame, for a
test, a headless tool, a program small enough not to care. `docs/application.md` has the chapter;
every tool and game in `examples/` is on `run`, `examples/minimal` on `poll()`.

Every system is a typed handle (`graphics::context_t`, `audio::context_t`, `ui::context_t`,
`application::window_t`) that its functions take first; resources belong to the context
that created them and a handle used with another context is rejected, not misread.

Frames render into an owned backbuffer texture that is blitted to the swapchain at the end
of the frame (swapchain textures are write-only in SDL_GPU). That is what makes
`graphics::read_texture()` / `graphics::screenshot("shot.png")` possible - PNG via SDL 3.4's
`SDL_SavePNG`, no extra image library needed.

## Examples

| example | shows |
|---------|-------|
| `minimal` | the smallest spinning cube: window, depth buffer, one shader, one uniform |
| `textured` | a texture from CPU pixels, nearest vs trilinear samplers, `generate_mipmaps`, `texture_size()` |
| `render_target` | a 4x multisample offscreen pass resolved into a texture, then a full-screen post-processing pass |
| `texture_types` | a 2D array, a cube map and a 3D texture on three cubes, drawn on a 4x multisample window |
| `compute` | a compute pass integrating 16k particles, compacting the live ones with atomics into an indirect draw, drawn by vertex pulling |
| `audio` | procedural sounds, panning, pitch, positional audio, buses, `set_music` crossfades |
| `ui` | the ui core over pyco base, `wants_mouse` / `wants_keyboard`; `--software` runs the same panel through the CPU backend (`present`) with no graphics context at all |
| `input` | keyboard and mouse state, the event stream, relative mouse, file drops |
| `window` | a custom titlebar (macOS keeps its system buttons) with a drag / resize hit test, minimize / maximize / fullscreen / opacity, the three scales, displays, cursors |
| `files` | the filesystem module: directory browser, reading files, native open / save / folder dialogs, clipboard |
| `document` | the `.pdoc` text format, headless: a scene loaded, read with a custom vertex reader, changed and saved as a one-line diff, validated against its schema; then a sensor log appended one record at a time, streamed, `locate`d, and summed over byte ranges on every core |
| `diagnostics` | tracking allocator under every context, log sinks with an in-app console and a log file, assert handler, random |
| `hot_reload` | file watcher + in-process shader compiler + `shaders::reload` in place: edit the `.psl` while it runs |
| `hot_reload_jobs` | the same with the compile on a jobs worker: the frame never waits for the compiler |
| `jobs` | worker threads: a `parallel_for` blur timed against the serial version, 32 tiles streamed into an atlas through `run_on_main`, jobs per thread |
| `variants` | one `.psl`, a feature set (`PALETTE` x `GRID`) compiled into every variant on a jobs context, a pipeline per variant, switched from a panel |
| `many_draws` | per-draw records: 10 000 cubes from one `append` per frame, one draw each or one instanced draw |
| `picking` | GPU picking: uint ids into an `r32u` target, a raw `read_texture` on click, a selection outline through `load()` |
| `cube` | everything at once, plus `--screenshot` / `--audio-selftest` / `--track-memory` for verification |
| `design_system` | every ui component in every state; the theme presets and `theme.pdoc` hot reload |
| `charts` | the chart frame and every mark, in the plane and in space |
| `motion` | every kind of animation the library draws, on twelve pages behind a Play control |
| `game_ui` | the game ui family in a game: nine pages, two skins from two style files, the HUD over a moving scene |
| `node_ui` | a node tree and a state machine declaring `ui::game` from data |
| `survivors` | a small, complete game on `nodes::tree_t`: jobs over its columns, instanced sprites, `ui::game`, audio |
| `workbook` | a tool application: a custom titlebar, an actionbar rail, a sidebar tree, a dockspace of spreadsheets on the data grid |
| `code_editor` | a tool on the code editor: a folder tree, a dockspace of open files, a problems panel, a settings pane |
| `imaging` | an image tool: the canvas, the curve editor, the histogram and levels, the gradient editor, applied on the workers |
| `assets` | an asset browser and an inspector: a folder tree, the tile view, reference fields, every drag through one provider |
| `node_graph` | a material graph on the diagram view, each node showing the picture it makes |
| `schematic` | an electronics schematic on the diagram view's router: symbols on a grid, orthogonal wires with hops and dots |
| `flowchart` | a flowchart of shaped nodes, wired right-angled by the router, a decision's branches labelled on their wires |

`cmake --preset debug && cmake --build --preset debug`, then `build/debug/bin/<example>`.
VS Code has a launch configuration per example. `-DPYCO_GRAPHICS=OFF` (the `nographics`
preset) builds the library without SDL_GPU and the shader compiler - `application`,
`filesystem`, `document`, `nodes`, `diagram`, `shapes`, `text`, `ui` (software backend), `audio`,
`jobs` - for pure-UI tools; see `docs/building.md`.

## Documents

Data files use pyco base's own text format (`.pdoc`, [docs/document.md](docs/document.md)):
flat records with one attribute per line, blocks for tables, comments, references instead of
nesting - so diffs are always local and a tool's save of a hand-edited file changes one
line. Values are read through cursors, and an app's own types use the same machinery as
`vector3_t`; a streaming cursor reads files that never fit in memory one record at a time.

```
node light_01
- parent: root
- position: 1.0, 2.0, 0.5
- label: "Key light"
```
```cpp
document::document_t scene = {};
document::load(allocator, "scene.pdoc", &scene);
document::record_t *light = document::find(&scene, string("node"), string("light_01"));
vector3_t position = {};
document::read_vector3(*light, string("position"), &position);
document::write_vector3(light, string("position"), position + vector3(0, 1, 0));
document::save(scene, "scene.pdoc");   // that one line differs
```

A schema - types, fields, kinds, defaults - built from code or loaded from its own `.pdoc`
twin says what a document may contain; `document::validate` lists every problem with a line.
`tools/vscode-pdoc/` highlights `.pdoc` files in VS Code (link it into `~/.vscode/extensions/`).

## Shaders

Shaders are written once in pyco base's own HLSL-flavoured language (`.psl`,
[docs/shader-language.md](docs/shader-language.md)) and compiled by the bundled
`pyco-shaders` library to MSL (Metal) and HLSL (D3D12, compiled to DXBC by the
system `d3dcompiler_47`); SPIR-V is planned. No dxc, no SDL_shadercross, no glslang.

```cmake
pyco_add_shaders(my_app SHADERS shaders/cube.psl)     # -> cube_shader.h at build time
```
```cpp
#include "cube_shader.h"
graphics::shader_t shader = graphics::make_shader(gpu, cube_shader::description());
cube_shader::uniforms uniforms = {projection * view * model};   // struct padded to the shader layout
```

The compiler owns binding slots, stage IO, matrix conventions, intrinsic names and the
uniform layout, so app code never branches on the backend. Compute shaders
(`@compute(x, y, z)`, storage buffers / textures, shared memory) go through
`graphics::begin_compute_pass` / `dispatch`. `shaders::compile()` and
`shaders::make_shader()` do the same at runtime (shader variations in an editor).

## License

pyco base is MIT-licensed - see [`LICENSE`](LICENSE). What it vendors keeps its own licence: SDL3
and SDL3_mixer (zlib, with the few parts of SDL3 under licences of their own), stb_truetype (MIT
or public domain), the Inter, JetBrains Mono and Karla fonts (SIL Open Font License 1.1), the
Tabler icons (MIT) and the Kenney art (CC0) under `thirdparty/`, the test fonts in `tests/fonts`,
the Unicode data in `tests/core/data` and JSONTestSuite's inputs in `tests/json` (MIT). Five pieces
of pyco base's own code come from elsewhere: `text::diff`'s histogram is ported from git's
`xdiff/xhistogram.c` under the Eclipse Distribution License 1.0 (BSD-3-Clause); `random_t`'s
generator is PCG32 from pcg-c, which is offered under Apache-2.0 or MIT and is taken under MIT; the
shortest decimal of a float follows Giulietti's Schubfach reference code (MIT); the float nearest a
decimal follows fast_float's Eisel-Lemire (offered under Apache-2.0, MIT or BSL-1.0, taken under
MIT); and five theme presets take their colors from VS Code, Atom's One Dark and Tiniri (each MIT) -
each credited in its file. A binary that links pyco base ships
[`THIRD-PARTY-NOTICES.txt`](THIRD-PARTY-NOTICES.txt): the notices of everything a macOS build
compiles in, pyco base's own included.
