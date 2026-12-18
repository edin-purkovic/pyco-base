# Each example is one main.cpp (plus .psl shaders compiled at build time) that links
# only `pyco base`. `cube` is the kitchen-sink smoke test used by the verification
# workflow; the others each show one feature.
function(pyco_example name)
    cmake_parse_arguments(ARG "" "" "SHADERS;LINK" ${ARGN})
    add_executable(${name} ${name}/main.cpp)
    if(ARG_LINK)
        target_link_libraries(${name} PRIVATE ${ARG_LINK}) # e.g. pyco-shaders, which brings pyco base along
    else()
        target_link_libraries(${name} PRIVATE pyco-base)
    endif()
    # The sanitizers' default options, as an app's program takes them: empty with neither sanitizer on.
    target_link_libraries(${name} PRIVATE pyco-sanitizer-options)
    if(ARG_SHADERS)
        pyco_add_shaders(${name} SHADERS ${ARG_SHADERS})
    endif()
    pyco_configure_target(${name})
    pyco_strip_target(${name})
endfunction()

# Without the graphics module only `ui` (its software backend) and `document` build; every
# other example renders through graphics or compiles shaders.
pyco_example(ui)                                                  # the ui core over pyco base, gpu or software backend
pyco_example(charts)                                              # the chart frame and its marks; needs no device, so it builds without graphics too
pyco_example(motion)                                              # every kind of animation the library draws, on twelve pages behind a Play control; no device either
# The scene under the HUD is the only thing here that needs a device, so the example takes its
# shader in the graphics build and goes without it in the `nographics` one - where the same nine
# pages are drawn over a gradient through the software backend.
if(PYCO_GRAPHICS)
    pyco_example(game_ui SHADERS game_ui/shaders/scene.psl)       # the game UI family in a game: nine pages, two skins from two doors, the HUD over a moving scene
else()
    pyco_example(game_ui)
endif()
target_compile_definitions(game_ui PRIVATE GAME_UI_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/game_ui" KENNEY_DIRECTORY="${PROJECT_SOURCE_DIR}/thirdparty/kenney")
pyco_example(node_ui)                                             # a node tree and a state machine declaring ui::game from data; needs no device, so it builds without graphics too

# The game on the node tree: needs a device for its instanced sprites, so it is
# absent from the nographics build like cube.
if(PYCO_GRAPHICS)
    pyco_example(survivors SHADERS survivors/shaders/survivors.psl)  # a small, complete Vampire Survivors clone on nodes::tree_t: jobs over its columns, instanced sprites, ui::game, audio
    target_compile_definitions(survivors PRIVATE SURVIVORS_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/survivors" KENNEY_DIRECTORY="${PROJECT_SOURCE_DIR}/thirdparty/kenney")
endif()
target_compile_definitions(node_ui PRIVATE NODE_UI_SHEET="${PROJECT_SOURCE_DIR}/examples/game_ui/assets/adventure.pdoc")
pyco_example(design_system)                                       # every ui component in every state; theme presets, theme.pdoc hot reload
target_compile_definitions(design_system PRIVATE DESIGN_SYSTEM_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/design_system")
# The gallery's icons, named one by one out of the vendored Tabler set and baked into one
# generated header. Only these are compiled in: that is the point of pyco_add_icons, and
# why nothing pays for the 6184 icons sitting in thirdparty/.
set(gallery_icons home settings search folder file trash user bell calendar
                  chevron-right chevron-down chevron-left chevron-up x plus minus check
                  dots-vertical pencil copy clipboard download upload refresh
                  alert-triangle info-circle star heart eye lock menu-2 layout-sidebar
                  device-floppy player-play player-pause zoom-in zoom-out arrow-left
                  arrow-right filter code terminal-2 bug palette)
list(TRANSFORM gallery_icons PREPEND ${PROJECT_SOURCE_DIR}/thirdparty/tabler-icons-main/icons/outline/)
list(TRANSFORM gallery_icons APPEND .svg)
pyco_add_icons(design_system NAME gallery ICONS ${gallery_icons})

# A tool application built out of the components: a custom titlebar, an actionbar rail, a sidebar
# tree of workbooks and their sheets, a dockspace filling the window from the very top and, in each
# panel, a compact toolbar over the table drawn as a spreadsheet. design_system shows every control
# on its own; this shows what they are for.
pyco_example(workbook)
# The example's own icons, named one by one out of the vendored Tabler set: only these are compiled
# in. The chrome's glyphs come from pyco base's built-in set, so the two are drawn side by side.
set(workbook_icons books table row-insert-bottom trash copy sum math-avg hash
                   border-all layout-rows list-numbers chart-bar search settings plus)
list(TRANSFORM workbook_icons PREPEND ${PROJECT_SOURCE_DIR}/thirdparty/tabler-icons-main/icons/outline/)
list(TRANSFORM workbook_icons APPEND .svg)
pyco_add_icons(workbook NAME workbook ICONS ${workbook_icons})

# A small image tool: the canvas, the curve editor, the histogram and the levels,
# and the gradient editor over one picture - the stack baked into tables and applied on the workers.
# Needs no device: without the graphics module the software backend draws the working surface.
pyco_example(imaging)
set(imaging_icons photo zoom-in zoom-out zoom-reset arrows-maximize chess grid-dots ruler-2 magnet)
list(TRANSFORM imaging_icons PREPEND ${PROJECT_SOURCE_DIR}/thirdparty/tabler-icons-main/icons/outline/)
list(TRANSFORM imaging_icons APPEND .svg)
pyco_add_icons(imaging NAME imaging ICONS ${imaging_icons})

# An asset browser and an inspector: a folder tree, the tile view (or a table)
# over a project it generates under the preferences directory, and a material of reference fields -
# every drag between them through one provider, checked on disk by a selftest of real SDL events.
# Needs no device: without the graphics module a thumbnail is a surface and the software backend
# draws it.
pyco_example(assets)
set(assets_icons photo music box home folder-plus dots)
list(TRANSFORM assets_icons PREPEND ${PROJECT_SOURCE_DIR}/thirdparty/tabler-icons-main/icons/outline/)
list(TRANSFORM assets_icons APPEND .svg)
pyco_add_icons(assets NAME assets ICONS ${assets_icons})

# A material graph in Substance Designer's manner: the diagram view over the app's
# graph, each node showing the picture it makes and holding the authoring family's controls, the pictures
# worked out on the workers in the frame something changed. Needs no device: without the graphics module a
# picture is a surface and the software backend draws it. Its look is its own style file.
pyco_example(node_graph)
target_compile_definitions(node_graph PRIVATE NODE_GRAPH_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/node_graph")

# An electronics schematic on the diagram view's router: a dozen IEC symbols of its own,
# drawn on a grid of 10 and baked whole from its symbols/ directory, wired orthogonally with hops and dots,
# turned and mirrored, and a probe that rides a wire naming its net. Needs no device: without the graphics
# module the software backend draws it. Its look is its own style file.
pyco_example(schematic)
pyco_add_icons(schematic NAME schematic DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/schematic/symbols)
target_compile_definitions(schematic PRIVATE SCHEMATIC_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/schematic")

# A flowchart of an order through a shop: the diagram view's shaped nodes, each an ISO
# 5807 outline round its words, wired right-angled by the router with hops and arrows, a decision's branches
# words of the app's riding their wires. Needs no device: without the graphics module the software backend
# draws it. Its look is its own style file.
pyco_example(flowchart)
target_compile_definitions(flowchart PRIVATE FLOWCHART_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/flowchart")

# A tool built on the code editor: a rail, a sidebar tree of a folder, a dockspace of
# open files with a code_editor in each, a problems panel over every document's diagnostics, a
# settings pane with a code_field, and a statusbar. The document layer is the example's own, which
# is the editor's shape: the library owns the view, the app owns the file.
if(PYCO_GRAPHICS)
    pyco_example(code_editor LINK pyco-shaders) # the .psl provider is the compiler's, so the example links it as hot_reload does
else()
    pyco_example(code_editor)                      # without the graphics module there is no shader compiler; the .pdoc provider is in libpyco-base
endif()
target_compile_definitions(code_editor PRIVATE CODE_EDITOR_DEFAULT_FOLDER="${CMAKE_CURRENT_SOURCE_DIR}")
set(editor_icons files file-code folder alert-triangle alert-circle settings device-floppy search
                 chevron-right chevron-down x code refresh
                 replace hash fold-down text-wrap space indent-increase arrow-left arrow-right
                 layout-sidebar-right)
list(TRANSFORM editor_icons PREPEND ${PROJECT_SOURCE_DIR}/thirdparty/tabler-icons-main/icons/outline/)
list(TRANSFORM editor_icons APPEND .svg)
pyco_add_icons(code_editor NAME editor ICONS ${editor_icons})

pyco_example(document)                                            # the .pdoc text format: DOM round trip, custom readers, then a streamed sensor log with locate / seek / parallel_for; headless
target_compile_definitions(document PRIVATE DOCUMENT_EXAMPLE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/document")
pyco_example(menu_bar)                                            # an app's own menu bar: File, Edit's roles over a note, Window and Help; the software backend, so it builds without graphics too
if(NOT PYCO_GRAPHICS)
    return()
endif()

pyco_example(cube SHADERS cube/shaders/cube.psl)                 # everything at once: graphics, ui, audio, screenshot, selftest
pyco_example(minimal SHADERS minimal/shaders/minimal.psl)        # the smallest spinning cube: window, depth, one shader
pyco_example(textured SHADERS textured/shaders/textured.psl)     # textures, samplers, texture_size()
pyco_example(render_target SHADERS render_target/shaders/render_target_scene.psl render_target/shaders/render_target_screen.psl) # offscreen pass, post-processing
pyco_example(compute SHADERS compute/shaders/compute_particles.psl) # compute pass driving a storage buffer, vertex pulling
pyco_example(audio)                                               # sounds, positional audio, buses, music
pyco_example(input SHADERS input/shaders/input.psl)               # keyboard, mouse, events, file drop
pyco_example(window)                                              # windowing: custom titlebar + hit test, window state, scales and displays, cursors
pyco_example(texture_types SHADERS texture_types/shaders/texture_types.psl) # 2D array, cube map and 3D textures on a 4x multisample window
pyco_example(files)                                               # filesystem: directories, reading, dialogs, clipboard
pyco_example(diagnostics)                                         # log sinks + console, tracking allocator, assert handler, random
pyco_example(hot_reload LINK pyco-shaders)                     # file watcher + runtime shader compile + reload in place, on the main thread
target_compile_definitions(hot_reload PRIVATE HOT_RELOAD_SHADER_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/hot_reload/shaders")
pyco_example(hot_reload_jobs LINK pyco-shaders)                # the same with the compile on a jobs worker; watches hot_reload's shader
target_compile_definitions(hot_reload_jobs PRIVATE HOT_RELOAD_SHADER_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/hot_reload/shaders")
pyco_example(jobs SHADERS jobs/shaders/jobs.psl)                  # worker threads: parallel_for blur, streamed loads through run_on_main, per-worker counters
pyco_example(variants LINK pyco-shaders)                       # a feature set compiled into every variant on a jobs context, one pipeline each
pyco_example(many_draws SHADERS many_draws/shaders/many_draws.psl) # per-draw records: 10 000 cubes from one append per frame, one draw each or one instanced draw
pyco_example(picking SHADERS picking/shaders/picking_scene.psl picking/shaders/picking_id.psl picking/shaders/picking_outline.psl) # GPU picking: uint IDs into an r32u target, raw read_texture on click, selection outline via load()
pyco_example(visibility SHADERS visibility/shaders/visibility_scene.psl visibility/shaders/visibility_ids.psl visibility/shaders/visibility_count.psl) # what is seen, counted on the GPU: ids into an r32u target, a compute pass counts each id's texels with atomics, a read request brings them back
pyco_example(occlusion SHADERS occlusion/shaders/occlusion_scene.psl occlusion/shaders/occlusion_depth.psl occlusion/shaders/occlusion_ids.psl occlusion/shaders/occlusion_reduce_depth.psl occlusion/shaders/occlusion_reduce_level.psl occlusion/shaders/occlusion_cull.psl) # culling by a depth pyramid: the walls' depth alone, a pyramid in compute, a cull writing indirect records, one draw_indexed_indirect
target_compile_definitions(variants PRIVATE VARIANTS_SHADER_PATH="${CMAKE_CURRENT_SOURCE_DIR}/variants/shaders/variants.psl")
