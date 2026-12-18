# Overview

pyco base is a small base for building tools and apps on top of SDL3's GPU API. It takes the
shape of sokol / raylib - a flat API of free functions, plain structs, handles instead of
pointers - but uses SDL3 for windowing, input, GPU and audio, and carries its own
immediate-mode UI engine and component library.

## Modules

Everything is in `namespace pyco`; modules are nested namespaces.

| namespace              | file                    | responsibility |
|------------------------|-------------------------|----------------|
| `pyco::`             | `src/core/` + header | assert/log/error, log sinks, allocators (arena, tracking), strings, hashing, containers, random, math, image |
| `pyco::application` | `src/application/` (+ `apple.mm`) | the process: windows and their state, displays and scaling, event pump, per-window input state, time, cursors, clipboard |
| `pyco::filesystem`  | `src/filesystem.cpp`    | whole-file IO and `file_t` handles (append, seek, streaming), directories, path strings, native dialogs, polling file watcher |
| `pyco::document`    | `src/document/`         | the `.pdoc` text format: DOM with exact round trip, reader / writer cursors that app types extend, a streaming cursor (`next` / `seek` / `locate` / `append`) for files that never fit in memory |
| `pyco::nodes`       | `src/nodes/`            | a typed tree with columnar storage: types of columns, packed per-type pools with views, an ordered hierarchy, names and paths, subtree clone and destroy, aspects (compacted column sets across types, depth-ordered on request) and the transform as the first one; a value the app owns, single writer |
| `pyco::diagram`     | `src/diagram/`          | nodes, ports and wires as a value the app owns: edits and their events, undo, walks, copies, outlines, the router, the separation, the guides' geometry, a graph in any format |
| `pyco::shapes`      | `src/shapes.cpp`        | 2D paths, the stroker, the scanline rasteriser, masks, figures, the baked format |
| `pyco::graphics`    | `src/graphics/`         | resources behind handles, frame/pass model, uploads, readback |
| `pyco::text`        | `src/text/`             | faces, the glyph atlas, shaping, measurement, line breaking, and the editing core (piece table, carets, undo, IME) |
| `pyco::ui`          | `src/ui/`               | the element tree, the layout solver, style and the render buffer, interaction, the inspector, and the component library on them; drawn through `graphics` (`render`) or through `shapes` (`present`) |
| `pyco::ui::game`    | `src/ui/components/game/` | the game ui family: written on the public core as an app would, skinned from style files |
| `pyco::audio`       | `src/audio.cpp`         | sounds, sound instances, buses, listener over SDL3_mixer (optional) |
| `pyco::jobs`        | `src/jobs.cpp`          | the worker pool: jobs, wait groups, `parallel_for`, `run_on_main` (a context, optional) |

Containers (`list_t`, `map_t`, `pool_t`) and math live entirely in `pyco_base.h` because
they are templates / inline.

## One header, one library

- `pyco_base/pyco_base.h` is the only header apps include. It never includes SDL.
- `pyco_base/pyco_sdl.h` exposes the underlying SDL objects for the cases the thin layer
  does not cover. Reach through it rather than forking the library.
- `libpyco-base.a` contains pyco base, SDL3 and SDL3_mixer. An app links `pyco-base` and nothing
  else. The OS frameworks SDL needs are carried by the CMake target as usage requirements.
- Two more static libraries are separate because an app need not pay for them:
  `libpyco-shaders.a` (the `.psl` compiler) and `libpyco-svg.a` (the SVG front end).

## Frame model

```cpp
using namespace pyco;

static void frame(void *user_data)                              // after an iteration: events, input, time, temporary-allocator reset
{
    app_t *app = (app_t *)user_data;
    ui::builder_t ui_frame = ui::begin(app->panel); ...controls... ui::end(ui_frame);
    graphics::commands_t commands = graphics::begin_frame(app->gpu); // the frame's command buffer
    if (handle_is_valid(commands.handle)) {
        if (graphics::begin_window(commands, app->window)) {    // acquire the swapchain; false when nobody can see it
            graphics::begin_pass(commands, pass);               // color_targets[0] unset -> backbuffer
            ...apply pipeline / bindings / uniforms, draw... (commands, ...)
            graphics::end_pass(commands);
            ui::render(app->panel, commands);                   // the ui, own depth-less pass over the backbuffer
            graphics::end_window(commands);                     // blit backbuffer -> swapchain
        }
        graphics::end_frame(commands);                          // submit
    }
}

application::run(frame, &app);                                  // returns when quit is requested
```

That is the loop's `run` form: the frame is a function pyco base calls, which is what lets a window
be redrawn while the OS holds the loop for a resize, and lets a tool that says so sleep until
there is a reason to draw. Its other form is `while (application::poll()) { ... }`, the app
calling its own frame; `docs/application.md` says which form is for what.

Frames render into a backbuffer texture owned by graphics and are blitted to the swapchain
at the end of the frame. This costs one full-screen blit and buys: readback and
screenshots (swapchain textures are write-only in SDL_GPU), a stable target format, and a
place for post-processing later.

## Lifetimes

Nothing has a destructor. Every struct is valid after `= {}` and is torn down by an explicit
`*_free` / `destroy` / `shutdown` call. Systems are contexts you create and destroy
yourself (`graphics::create` / `destroy(gpu)`, `audio::create` / `destroy(mixer)`,
`ui::create` / `destroy(panel)`, `application::make_window` / `destroy(window)`);
`graphics::destroy(gpu)` releases every resource still alive on that device, and
`application::shutdown()` closes windows that are still open (and warns). Tear down in the
reverse order of creation: ui, audio, graphics, windows, application.

Per-frame scratch memory comes from `allocator_temporary()`, an arena that every iteration
of application's loop rewinds. Event strings (`event_t::text`) live there.

## Coordinate conventions

SDL_GPU is left-handed with clip-space depth in [0, 1], NDC y-up, viewport and texture
coordinates y-down. SDL flips internally for Vulkan/OpenGL. pyco base's math follows this
exactly (`matrix4_perspective`, `matrix4_orthographic`, `matrix4_look_at`), so nothing in
user code or shaders needs flipping. Matrices are column-major, matching HLSL's default
constant-buffer packing. Audio positions use the same space; the SDL_mixer conversion is
internal.
