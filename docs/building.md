# Building

## Requirements

- CMake 3.25+
- A C++20 compiler (Apple clang 17 is what it is developed with)
- No other dependencies: SDL3, stb and the built-in fonts are vendored under `thirdparty/` and built from source.

## Presets

```
cmake --preset debug   && cmake --build --preset debug     # build/debug/bin/cube
cmake --preset release && cmake --build --preset release   # build/release/bin/cube
```

```
cmake --preset dist    && cmake --build --preset dist      # build/dist/bin/cube (+ cube.dSYM)
```

| preset    | build type | symbols | use |
|-----------|------------|---------|-----|
| `debug`   | Debug      | in binary, `-O0 -g` | day-to-day development (F5 default) |
| `release` | Release    | in binary | performance checks while still debuggable; crash logs symbolicate directly |
| `dist`    | Release (`-O3 -g`) + `PYCO_STRIP=ON` | DWARF moved to `cube.dSYM` (macOS) / `cube.debug` (Linux), binary stripped | what you hand to other people |
| `tsan`    | Debug at `-O1` + `-fsanitize=thread` (SDL too), through `PYCO_THREAD_SANITIZER` | in binary | `cmake -P tests/tsan/check.cmake` after touching anything that runs on more than one thread: the canary must be reported, then `pyco-base-tests` must report nothing (below) |
| `asan`    | Debug at `-O1` + `-fsanitize=address,undefined` (SDL too), arenas poisoned, through `PYCO_ADDRESS_SANITIZER` | in binary | `cmake -P tests/asan/check.cmake`: a write or read past a block, a use after a free or a rewind - the canary must be reported by each kind, then `pyco-base-tests` must report nothing (below) |
| `nographics` | Debug + `PYCO_GRAPHICS=OFF` | in binary | the library without the graphics module (see below); the fifteen examples that need no device, `pyco-base-tests` and the other suites that need none are what it builds |

**The thread sanitizer is a gate only while it is shown to see.** The `tsan` preset turns on
`PYCO_THREAD_SANITIZER`, which builds everything - SDL included, since a race between pyco base and
SDL's own threads is one only an instrumented SDL can show - with `-fsanitize=thread -O1`, the build
type staying Debug so the assertions stay. **Never `-O0`**: there Apple clang's ThreadSanitizer misses
a race on an object on its owner's stack that **the owner reads by its name** while another thread
writes it through a pointer - which is how a caller waits on its job's `user_data`, a wait group or
`parallel_for`'s context, so for as long as the preset built at `-O0`, "0 reports" said nothing about
any of them. A helper reaching the same struct through a pointer is seen; the read
by name in the owner is not. So the option also builds `pyco-tsan-probe`, a canary that races on
purpose in exactly that shape and on a global, and the gate is one command:

```
cmake --preset tsan                 # once
cmake -P tests/tsan/check.cmake     # builds both, runs the probe, then the suite
```

It requires a report for each of the probe's two shapes - told apart by the sanitizer's own
`Location is` line; how many a shape yields is the sanitizer's deduplication, so they are seen and not
counted - and the sanitizer's exit code, 66, **before** it believes the silence of
`pyco-base-tests`; a toolchain or a flag that blinds the sanitizer fails there first, naming the
shape it stopped seeing. Both runs' output is kept in `build/tsan/` (`tsan-probe.txt`,
`tsan-core-tests.txt`). **A `build/tsan` configured by an older preset is removed once** (`rm -rf
build/tsan`) and configured again: the old preset said `-fsanitize=thread` in `CMAKE_*_FLAGS`, a preset
never unsets a variable it stops setting, and configure warns about a cache that still carries it.

**The address sanitizer is a gate on the same terms**. The `asan` preset turns on
`PYCO_ADDRESS_SANITIZER`: everything, SDL too, with `-fsanitize=address,undefined -O1`, Debug so the
assertions stay, both stopping at their first report. `-fsanitize=unsigned-integer-overflow` names the
`length - 1 - at` class outright, and stops at its first report too. What wraps by design is
named in `pyco_base/sanitizer/unsigned.ignore.in` and nothing else is: a hash or a generator by its function - one that
holds the mixing and nothing more, so the code around it stays checked - and third party and the tests by
path. **A hash or a generator added later is added there by name**, with a word why; a wrap that can be
written without wrapping is written so instead (a loop tests `x > 0` and decrements in its body, never
`x-- > 0`). It cannot share a build with the thread
sanitizer, and configure refuses both. **An arena tells it what it has handed out** (core/memory.cpp):
a block is one allocation of its backing's, so without that every byte inside it would be addressable;
under the sanitizer the room not handed out, a 16-byte redzone after each allocation and whatever a
rewind, a free, a shrink or a grow gave back are poisoned, and each block is unpoisoned before it goes
back to its backing. Every test program of the build has the sanitizers' options compiled in
(`pyco_base/sanitizer/options.cpp`): a report exits instead of aborting, so outside the debugger no crash dialog
is shown, and no environment changes a verdict. LeakSanitizer does not exist on macOS; the suites' own
tracker is the leak check.

```
cmake --preset asan                 # once
cmake -P tests/asan/check.cmake     # builds the probe and the suite, runs each shape, then the suite
```

`pyco-asan-probe` makes one fault a run, by its argument, and each must be reported by **its own kind**:
`heap` (a write past a heap block, through a pointer UndefinedBehaviorSanitizer's object-size check
cannot follow - it answers a block it can see first) as heap-buffer-overflow, `freed` as
heap-use-after-free, `redzone` and `rewound` (pyco base's own arena) as use-after-poison, `unsigned` (zero
less one) as an unsigned integer overflow; `none` must run clean, and since it mixes a value through
`hash_mix` it is clean only while the ignore list is read. Only then is the silence of `pyco-base-tests
--counts` believed. The outputs are kept in `build/asan/` (`asan-probe-<shape>.txt` and
`asan-core-tests.txt`). Under lldb, its own sanitizer plugins stop the process at a report,
with the kind as its stop reason. **A listing is not a verdict**: `cmake --preset asan-listing` and
`cmake -DLISTING=ON -P tests/asan/check.cmake` build with every report going on, so one run lists them all
(`build/asan-listing/asan-listing.txt`, each distinct report once, the suite's FAIL lines beside them) - a
report after a real overflow may be its cascade, so each is read before it is believed, and the gate's
verdict stays the halting build's.

**An app is built under the sanitizer with pyco base, not beside it**. With either option on, a
parent that adds pyco base by `add_subdirectory` gets the same set pyco base is tested with, said once:

- **The flags** are the `pyco-sanitizer` INTERFACE target's, and `pyco-base` links it PUBLIC: every target that links
  pyco base, directly or through an opt-in archive, compiles with them at `-O1` and links the runtime. A target that
  links no archive of pyco base's and should still be instrumented links `pyco-sanitizer` itself. SDL takes the same set
  in thirdparty's own scope. The target always exists - empty with both options off - so a parent names it with no `if`.
- **The options**: a program links `pyco-sanitizer-options` (an OBJECT library of `pyco_base/sanitizer/options.cpp`,
  empty with both off) - no abort and so no crash dialog, no leak check, no symbolizer child, for both sanitizers. It is
  linked into the program itself, as one object whose functions are `used` and of default visibility: the runtime
  finds them at load time among the program's exports, and nothing asks for them at link time, so an archive would
  never give them up, `-dead_strip` would remove them and `-fvisibility=hidden` would hide them - none of the three
  loses them now. The subdirectory check's step 4 links its probe with `-dead_strip` and asks for the options by
  `dlsym`, as the runtime finds them, never by a reference of its own, which would link them in itself. A program with
  options of its own does not link it.
- **The name**: `PYCO_ADDRESS_SANITIZED` and `PYCO_THREAD_SANITIZED` (pyco_base.h) are defined, with no value, where
  the compiler instruments the code, and not defined anywhere else - asked `#if defined(...)`. A timed check skips
  itself under them by the same word as pyco base's own.
- **The ignore list**: pyco base's (`pyco_base/sanitizer/unsigned.ignore.in`) is configured with pyco base's own source
  directory in every path, so it names pyco base's files alone - a glob like `*/tests/core/*` would also have ignored an
  app's own tests. Whole paths match because the generator hands the compiler whole paths: shown in
  `compile_commands.json` under Unix Makefiles, which pyco base's presets use (every compile of
  pyco base's asan build, and of the subdirectory check's parent). Another generator is not run here. An app's own wraps
  by design go in a list of its own: `pyco_sanitizer_ignore(<target> <file>)` adds it beside pyco base's under the
  address sanitizer, and does nothing otherwise.

```cmake
add_subdirectory(pyco-base)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE pyco-base pyco-sanitizer-options)
pyco_sanitizer_ignore(app app_unsigned.ignore)   # only if the app has wraps by design of its own
```

`cmake -P tests/subdirectory/check.cmake` shows it: a parent configured with the option on compiles its own source
with the flags, and a probe of the parent's own reports a fault in the parent's code by its kind, the parent's own list
honoured beside pyco base's.

**Every preset builds with warnings as errors** (`PYCO_WARNINGS_AS_ERRORS`, which
`pyco_configure_target` turns into `-Werror` for every target of pyco base's own), so no warning
outlives the build that introduced it: an incremental build prints a warning once and it scrolls
away, which is how the ones a whole-tree sweep found had lived until a preset was rebuilt from
nothing. A warning is fixed at its cause - a shadowing name renamed to say what it holds, an unused
variable removed once it is clear what it was declared for - never silenced with a pragma or a cast.
The option is **off** by default, so a project building pyco base as a subdirectory, perhaps with a
compiler this tree has never met, is not broken by a newer compiler's new warning in our code. MSVC's
`/W4` set has never been compiled here, so `/WX` is not switched on blind; the first Windows build is
where that set is swept and joins the gate. Vendored code is included as system headers
(`add_subdirectory(thirdparty SYSTEM)` and `SYSTEM` on the vendored include directories): a warning
inside SDL's or stb's headers is not ours to fix, and must not fail our build.

**pyco base's archives hold every member under a name of its own.** `ar` names a member by its object's
file name alone, and in this tree a directory is the namespace - `components/buttons.cpp` beside
`game/buttons.cpp`, three `input.cpp` - so `libpyco-base.a` held one name for two objects, as it did for
SDL3's and SDL_mixer's `SDL_mixer.c`. The linker never minded; the debugger and `dsymutil`, which find
an object's debug information by that name, lost one of each, so a breakpoint in one file of every
pair found "no locations" and a dist `.dSYM` held no line for it. The sources keep
their names: pyco base's archive rule (`CMAKE_<LANG>_ARCHIVE_CREATE` / `_APPEND`, set for pyco base's own
archives after `thirdparty`) runs `cmake/archive.cmake`, which hard-links each object under its target
and path - `pyco-base_pyco_base_src_ui_input.cpp.o`, `SDL3-static_src_audio_SDL_mixer.c.o` - before `ar`,
and `cmake/check_archive.cmake`, a POST_BUILD step on each archive, fails the build if any name appears
twice. Wherever the archiver is `ar`; MSVC's `lib` is left alone until a Windows build has looked at
what it names a member by.

`dist` compiles with `-g` on top of the release flags (same code generation, plus DWARF)
so that the side file has real line information, then strips the executable.

Stripping only removes the symbol table (~0.5 MB here); it has no effect on speed. Keep
the `.dSYM` / `.debug` next to every shipped build - `atos` / `lldb` / Instruments use it to
turn addresses in crash reports back into function names. `pyco_strip_target(<exe>)`
applies the same post-build step to any executable that opts in.

All presets use the Makefiles generator (Ninja is not required) and export
`compile_commands.json`; `.clangd` and `.vscode/settings.json` point at the debug one.
`build/` is git-ignored.

## VS Code

- F5 with `cube (Debug)` or `cube (Release)` selected builds the library and the example
  (via `.vscode/tasks.json`, which configures on first run) and launches under CodeLLDB.
- `Cmd+Shift+B` runs the default build task (`build: debug`).
- The `clean: all` task removes `build/`.

## Targets

| target        | kind            | notes |
|---------------|-----------------|-------|
| `pyco-base`     | static library  | contains pyco base + SDL3 and SDL3_mixer object files |
| `SDL3-static` | static library  | built by SDL's own CMake; its objects are folded into `pyco-base` |
| `SDL3_mixer-static` | static library | built by SDL_mixer's CMake with only its in-tree decoders (WAV, AIFF, VOC, AU, dr_mp3, dr_flac, stb_vorbis); folded into `pyco-base` |
| `pyco-shaders` | static library | the shader compiler (`pyco_shaders.h`); links `pyco-base`; not built without graphics |
| `pyco-shaderc` | executable    | offline shader compiler, run by `pyco_add_shaders()` at build time |
| `pyco-svg` | static library | the SVG front end (`pyco_svg.h`); links `pyco-base` |
| `pyco-svgc` | executable | `.svg` -> icon data; `--check` / `--png` / `--sheet`, run by `pyco_add_icons()` |
| `pyco-sheetc` | executable | sprite sheet documents: `--import kenney` / `--check` / `--sheet` |
| `pyco-base-tests` | executable | the headless core suite, every allocation leak-checked |
| `pyco-base-case` | executable | the core suite's cases by name (`EXCLUDE_FROM_ALL`: built when asked for) |
| `pyco-ui-tests` | executable | the ui core's golden pages through both backends |
| `pyco-shaders-tests` | executable | shader compiler tests (golden files, Metal compile, diagnostics, pixel probes); not built without graphics |
| `pyco-svg-tests` | executable | the SVG front end's cases |
| `pyco-link-tests` | executable | a ui app whose linked binary is checked for the code editor's and the data grid's symbols |
| `pyco-tsan-probe` | executable | the thread sanitizer's canary; built only under `PYCO_THREAD_SANITIZER` |
| `pyco-asan-probe` | executable | the address sanitizer's canary, one fault a run; built only under `PYCO_ADDRESS_SANITIZER` |
| `ui`, `charts`, `motion`, `game_ui`, `node_ui`, `design_system`, `workbook`, `imaging`, `assets`, `node_graph`, `schematic`, `flowchart`, `code_editor`, `document` | executables | the examples that need no device: built in every preset, `nographics` included |
| `survivors`, `cube`, `minimal`, `textured`, `render_target`, `compute`, `audio`, `input`, `window`, `texture_types`, `files`, `diagnostics`, `hot_reload`, `hot_reload_jobs`, `jobs`, `variants`, `many_draws`, `picking` | executables | the examples that need graphics |

Every example links `pyco-base` (`hot_reload`, `hot_reload_jobs`, `variants` and, with graphics,
`code_editor` link `pyco-shaders` too); their `.psl` shaders are compiled at build time
(`examples/CMakeLists.txt`, `pyco_example()`). The examples and the tests are built when
`PYCO_BUILD_EXAMPLES` is on, which it is for this tree and not for a project that adds it as a
subdirectory.

`libpyco-base.a` is the single artefact apps need. SDL's required system libraries and
frameworks are attached to the `pyco-base` target as PUBLIC usage requirements, so a consumer
does `target_link_libraries(app PRIVATE pyco-base)` and is done.

## Consuming pyco base from another project

Add this repository as a subdirectory (submodule or vendored copy):

```cmake
cmake_minimum_required(VERSION 3.25)
project(mytool LANGUAGES C CXX)              # nothing more for pyco base's sake: no OBJCXX, no standard, no build type
add_subdirectory(path/to/pyco_base)          # PYCO_BUILD_EXAMPLES defaults to OFF here; PYCO_GRAPHICS defaults to ON
add_executable(mytool main.cpp)
target_link_libraries(mytool PRIVATE pyco-base)
pyco_add_shaders(mytool SHADERS shaders/mytool.psl)   # -> mytool_shader.h (namespace mytool_shader)
pyco_configure_target(mytool)           # optional: same warnings / -fno-exceptions -fno-rtti
```

Link `pyco-shaders` as well when the app compiles shaders at runtime
(`shaders::compile`, `shaders::make_shader`); build-time shaders need only the header.

What pyco base needs from a parent it says on its own targets, and the parent's build stays the parent's:

- **C++20 is said on `pyco-base`** (`cxx_std_20`, PUBLIC), so a program linking any pyco base archive compiles at
  C++20 or later - `gnu++20` unless the parent turns extensions off; pyco base's own targets are `c++20`. Its include
  directories, `PYCO_NO_GRAPHICS`, SDL's system libraries and frameworks, and `-fsanitize=thread` at every link under
  `PYCO_THREAD_SANITIZER` (an instrumented archive needs the runtime) come the same way, and `-fsanitize=address,undefined`
  under `PYCO_ADDRESS_SANITIZER`.
- **No language to enable.** `application/apple.mm` is Objective-C++ compiled by the C++ compiler
  (`-x objective-c++ -fobjc-arc`). Objective-C is SDL's: on Apple SDL enables it in its own scope for its `.m` files,
  and `libpyco-base.a` carries them as objects. A program linking it is linked by the C++ linker, so the parent's
  `project()` says `C CXX`. A parent that enables OBJCXX for `.mm` files of its own may: pyco base's file is then
  OBJCXX, with the same options.
- **Left to the parent**: the build type (pyco base picks Debug only when it is the main project), where binaries go
  (pyco base's archives stay in its own binary directory), and `CMAKE_EXPORT_COMPILE_COMMANDS`.
- **Built when needed**: `pyco-svg`, `pyco-json`, `pyco-git`, `pyco-shaders` and the tools `pyco-svgc`, `pyco-shaderc`
  and `pyco-sheetc` are outside the parent's `all` - an archive builds when the parent links it, a tool when
  `pyco_add_shaders` or `pyco_add_icons` runs it. The targets that regenerate pyco base's own committed headers
  (`pyco-ui-shader`, `pyco-psl-keywords`, `pyco-builtin-icons`) are not defined in a parent.
- **The house rules stay home.** pyco base's warnings, `-Werror`, `-fno-exceptions` and `-fno-rtti` are PRIVATE to its
  targets; `pyco_configure_target` gives them to a parent's target only when asked. The public headers compile clean
  under `-Wall -Wextra -Wshadow -Werror` (and `-Wpedantic`) with exceptions and RTTI on.
- **SDL's and SDL_mixer's options are forced** in the cache (`thirdparty/CMakeLists.txt`, the table below): pyco base
  folds its own SDL into `libpyco-base.a` and a program cannot link a second one, so a parent's `SDL_*` and
  `SDLMIXER_*` settings are overridden. A subsystem a parent needs is turned on in that file, for every app.
- **Cross-compiling**: `pyco-shaderc` and `pyco-svgc`, which a parent's build runs, are built for the target like
  everything else. A cross-compiling parent needs them built for the host, which nothing provides yet.

`tests/subdirectory/` is such a parent, and `cmake -P tests/subdirectory/check.cmake` checks each point above.

## Building without the graphics module

`-DPYCO_GRAPHICS=OFF` (the `nographics` preset) leaves SDL_GPU out of the library:
`namespace graphics` disappears from `pyco_base.h` (and `pyco_sdl.h`), `src/graphics/`
is not compiled, SDL is built with `SDL_GPU` (and its Vulkan loader) off, the ui core's gpu
renderer (`render_gpu.cpp`) is dropped, and neither `pyco-shaders`, `pyco-shaderc` nor
`pyco_add_shaders()` exist - the shader compiler's output is
`graphics::shader_description_t`, it is part of the module. What remains is
`application`, `filesystem`, `document`, `nodes`, `diagram`, `shapes`, `text`, `ui` (software
backend only: `create({.window})`, `present`; `backend_t::gpu` is an error and `render` is not
declared), `audio` and `jobs` - a pure-UI tool, or a headless service that still wants windows,
dialogs, audio and workers.

The `pyco-base` target defines `PYCO_NO_GRAPHICS` as a PUBLIC compile definition, so an
app compiled against that library sees the same `pyco_base.h`. Code that must build both
ways guards its graphics path with `#if !defined(PYCO_NO_GRAPHICS)` - `tests/core` does, and
so do the examples that need no device: `ui`, `charts`, `motion`, `game_ui`, `node_ui`,
`design_system`, `workbook`, `imaging`, `assets`, `node_graph`, `schematic`, `flowchart`,
`code_editor` and `document`, which the software backend draws (or which draw nothing). The
other examples need graphics and are not built.

## Overriding compile-time configuration

`pyco_base/config/pyco_base_config.h` holds `constexpr` constants (handle bit layout, pool
sizes, binding limits, frames in flight). To change them for a project, copy the file,
edit it, and configure with:

```
-DPYCO_CONFIG_DIR=/path/to/dir/containing/pyco_base_config.h
```

The include path decides which copy is found. No macros are involved. Note that the
handle layout is baked into `libpyco-base.a`, so the library and the app must agree - build
them together, as the CMake setup does.

## SDL subsystems

SDL is built with only what pyco base uses. The switches live in `thirdparty/CMakeLists.txt`
(`set(SDL_xxx OFF CACHE BOOL "" FORCE)` before `add_subdirectory`). A disabled subsystem
still links - SDL compiles stubs that return an error - so a call into one fails at
runtime with `SDL_GetError()` saying it is not supported.

| subsystem | state | reason |
|-----------|-------|--------|
| `SDL_VIDEO`, `SDL_METAL` | on | core (`SDL_METAL` is also the layer the ui software backend presents a window through on Apple - the video subsystem's Metal, not a renderer) |
| `SDL_GPU` | on; off with `PYCO_GRAPHICS=OFF` | the graphics module |
| `SDL_AUDIO` | on | tools may play sound |
| `SDL_JOYSTICK`, `SDL_HIDAPI` | on | gamepad input (HIDAPI = SDL's own drivers for modern controllers) |
| `SDL_DIALOG` | on | native file dialogs |
| offscreen / dummy video drivers | on | headless tests |
| `SDL_RENDER` | off | SDL's own 2D API. pyco base draws through SDL_GPU and, where there is no device, through its own rasteriser; the one thing SDL_Renderer was ever asked for was putting the ui software backend's finished image on a window, and pyco base does that blit itself (`application::_window_surface_*`) |
| `SDL_HAPTIC` | off | legacy force feedback; `SDL_RumbleGamepad` does not need it |
| `SDL_CAMERA`, `SDL_SENSOR`, `SDL_POWER` | off | webcams, device sensors, battery |
| `SDL_OPENGL`, `SDL_OPENGLES` | off | SDL_GPU has no OpenGL backend |
| `SDL_VULKAN` | off on Apple, on elsewhere; off with `PYCO_GRAPHICS=OFF` | on macOS it is only the MoltenVK path; Metal is always used |


## Compiler flags

Graphics constants worth knowing: `POOL_*` capacities, `MAXIMUM_CONTEXTS`, `FRAMES_IN_FLIGHT`,
`STAGING_BUFFER_SIZE` (the per-context upload ring, 8 MB).

`pyco_configure_target()` applies `-Wall -Wextra -Wshadow -Wno-unused-parameter
-Wno-missing-field-initializers -fno-exceptions -fno-rtti`, and `-Werror` under
`PYCO_WARNINGS_AS_ERRORS` (MSVC: `/W4 /GR- /EHs-c- /D_HAS_EXCEPTIONS=0`), to a target. It is
applied to `pyco-base` and the examples. Third
party code is compiled with its own defaults plus `-fno-exceptions -fno-rtti`.
