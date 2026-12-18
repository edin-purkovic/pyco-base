cmake_minimum_required(VERSION 3.25)
# C and C++ alone, on every platform and whether pyco base is the main project or a parent's
# subdirectory, so its own build is the configuration a parent gets: application/apple.mm is
# Objective-C++ compiled by the C++ compiler (below). Objective-C is SDL's: on Apple SDL enables it in
# its own scope for its .m files (its cmake/macros.cmake), and libpyco-base.a carries them as objects.
# A parent links libpyco-base.a with the C++ linker and no language of its own enabled for either.
project(pyco-base LANGUAGES C CXX)

# Every app on pyco base builds it with add_subdirectory. A parent's build is the parent's:
# its build type, where its binaries go, what its `all` builds. What a parent needs from pyco base is
# said on pyco base's targets, never in a variable of this scope; tests/subdirectory/ is such a parent.
set(PYCO_MAIN_PROJECT ${PROJECT_IS_TOP_LEVEL})

option(PYCO_BUILD_EXAMPLES "Build the example apps" ${PYCO_MAIN_PROJECT})
option(PYCO_GRAPHICS "Build the graphics module (SDL_GPU): namespace graphics, the shader compiler and everything that renders. OFF leaves application / filesystem / ui (software backend) / audio / jobs, defines PYCO_NO_GRAPHICS and builds SDL without SDL_GPU" ON)
option(PYCO_STRIP "Strip executables after linking, keeping debug info in a side file (dist preset)" OFF)
option(PYCO_THREAD_SANITIZER "Build everything, SDL included, with ThreadSanitizer at -O1, and the pyco-tsan-probe canary (tsan preset)" OFF)
option(PYCO_ADDRESS_SANITIZER "Build everything, SDL included, with AddressSanitizer and UndefinedBehaviorSanitizer at -O1, arenas poisoned, and the pyco-asan-probe canary (asan preset)" OFF)
option(PYCO_ADDRESS_SANITIZER_LISTING "With PYCO_ADDRESS_SANITIZER: every report goes on instead of stopping, so one run lists them all - a listing, never a verdict (asan-listing preset)" OFF)
# Off unless asked for, and every preset asks: a project building pyco base as a subdirectory may use a
# compiler this tree has never met, and a newer compiler's new warning in our code must break our
# build, not someone else's. Here it keeps every warning from outliving the build that introduced it -
# an incremental build prints one once and it scrolls away, which is how the warnings the sweep found
# lived until a whole preset was rebuilt.
option(PYCO_WARNINGS_AS_ERRORS "Fail the build on any warning in pyco base's own code (every preset turns it on)" OFF)
set(PYCO_CONFIG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/pyco_base/config" CACHE PATH
    "Directory containing pyco_base_config.h (point at your own copy to override constants)")

# The language level is said once, on pyco-base (target_compile_features below), PUBLIC, so every
# target that links an archive of pyco base's - ours and a parent's - compiles at C++20; a target of
# ours that links none says its own. Standard C++, not GNU's, for pyco base's own targets: a parent
# chooses its own extensions.
set(CMAKE_CXX_EXTENSIONS OFF)
if(PYCO_MAIN_PROJECT)
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
    if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
        set(CMAKE_BUILD_TYPE Debug CACHE STRING "" FORCE)
    endif()
endif()

# The opt-in archives and the tools, outside a parent's `all`: a parent builds the archives it links,
# and a tool when its pyco_add_shaders or pyco_add_icons runs one. Pyco base's own build makes them all.
if(PYCO_MAIN_PROJECT)
    set(PYCO_OPT_IN "")
else()
    set(PYCO_OPT_IN EXCLUDE_FROM_ALL)
endif()

# ---- The sanitizers: one set of flags, said once, reaching every compile that links pyco-base --------
# PYCO_SANITIZER_COMPILE_OPTIONS and PYCO_SANITIZER_LINK_OPTIONS are the set of whichever sanitizer is on, empty with
# neither. Two places take them, and nothing else says a sanitizer's flag:
#  - `pyco-sanitizer` (below, an INTERFACE target pyco-base links PUBLIC): pyco base's own sources and every target
#    that links pyco-base, directly or through an opt-in archive - pyco base's programs and an app's alike. Before (g)
#    the flags were this directory's, so an app's own code linked the instrumented archive uninstrumented, and nothing
#    said so;
#  - thirdparty/CMakeLists.txt's own scope: SDL and SDL_mixer, which link no target of ours.
# **-O1** with each, after the build type's level on the command line, so a parent's Release or Debug runs at -O1 too.
# OBJC for SDL's .m files, always on Apple; OBJCXX for a parent that enables it, where apple.mm is compiled as that.
set(PYCO_SANITIZER_COMPILE_OPTIONS "")
set(PYCO_SANITIZER_LINK_OPTIONS "")
# The thread sanitizer - SDL too: a race between pyco base and SDL's own threads is one only an instrumented SDL can
# show. **-O1, never -O0**: at -O0 Apple clang's ThreadSanitizer does not see a race on an object on its owner's stack
# that the owner reads by name while another thread writes it through a pointer, which is pyco base's job and
# wait-group shape. The build type stays Debug, so the assertions stay.
# tests/tsan/ holds the canary that proves the gate sees, and the check that runs it before the suite.
if(PYCO_THREAD_SANITIZER)
    if(MSVC)
        message(FATAL_ERROR "PYCO_THREAD_SANITIZER: ThreadSanitizer is clang's and gcc's; MSVC has none")
    endif()
    set(PYCO_SANITIZER_COMPILE_OPTIONS -fsanitize=thread -O1)
    set(PYCO_SANITIZER_LINK_OPTIONS -fsanitize=thread)
endif()
# **The address sanitizer**, said the same way and for the same reason - SDL too, so a read past what we
# hand SDL is seen where it happens. UndefinedBehaviorSanitizer rides in it, and unsigned-integer-overflow, which names
# the `length - 1 - at` class outright: all three stop at their first report. What wraps by design in pyco base - the
# hashes, the generator, third party and the tests - is named in pyco_base/sanitizer/unsigned.ignore.in, by function or
# by path, and nothing else is. It is configured with this source directory written into its paths, so
# they are pyco base's alone; clang lists the configured file among each object's dependencies, so an
# edit to it rebuilds. The arenas poison what they have not handed out (core/memory.cpp). tests/asan/ holds the canary
# and the gate.
if(PYCO_ADDRESS_SANITIZER)
    if(MSVC)
        message(FATAL_ERROR "PYCO_ADDRESS_SANITIZER: this build's sanitizers are clang's and gcc's")
    endif()
    if(PYCO_THREAD_SANITIZER)
        message(FATAL_ERROR "PYCO_ADDRESS_SANITIZER and PYCO_THREAD_SANITIZER: the two sanitizers cannot share a build - one preset each (asan, tsan)")
    endif()
    set(PYCO_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    set(PYCO_ASAN_IGNORE "${CMAKE_CURRENT_BINARY_DIR}/sanitizer/unsigned.ignore")
    configure_file(pyco_base/sanitizer/unsigned.ignore.in "${PYCO_ASAN_IGNORE}" @ONLY)
    # The listing build: every report goes on, so one run gives the whole list - the same list
    # ignored, so it lists what the verdict would stop at. A report after a real overflow may be its cascade, so each is
    # read before it is believed; the gate's verdict is the halting build's.
    if(PYCO_ADDRESS_SANITIZER_LISTING)
        set(PYCO_ASAN_RECOVER -fsanitize-recover=address,undefined,unsigned-integer-overflow)
    else()
        set(PYCO_ASAN_RECOVER -fno-sanitize-recover=address,undefined,unsigned-integer-overflow)
    endif()
    set(PYCO_SANITIZER_COMPILE_OPTIONS -fsanitize=address,undefined -fsanitize=unsigned-integer-overflow
                                       -fsanitize-ignorelist=${PYCO_ASAN_IGNORE} ${PYCO_ASAN_RECOVER} -fno-omit-frame-pointer -O1)
    set(PYCO_SANITIZER_LINK_OPTIONS -fsanitize=address,undefined -fsanitize=unsigned-integer-overflow)
endif()
# The sanitizer said in a flags string as well is a stale tree, not a second way to ask: the tsan
# preset once said it in CMAKE_*_FLAGS, and a preset never unsets a variable it stops
# setting, so a build directory configured then keeps it in its cache. With the option on that is
# only said twice; with it off it is a sanitizer at the build type's optimisation - -O0 in Debug -
# with no canary, which is the configuration the option exists to replace. A project building
# pyco base as a subdirectory says its flags for its own reasons, so only pyco base's own build is told.
if(PYCO_MAIN_PROJECT)
    set(PYCO_SANITIZER_IN_FLAGS "")
    foreach(flags_variable CMAKE_C_FLAGS CMAKE_CXX_FLAGS CMAKE_OBJC_FLAGS CMAKE_EXE_LINKER_FLAGS)
        if("${${flags_variable}}" MATCHES "-fsanitize=thread")
            list(APPEND PYCO_SANITIZER_IN_FLAGS ${flags_variable})
        endif()
    endforeach()
    if(PYCO_SANITIZER_IN_FLAGS)
        list(JOIN PYCO_SANITIZER_IN_FLAGS ", " PYCO_SANITIZER_IN_FLAGS)
        if(PYCO_THREAD_SANITIZER)
            message(WARNING "${PYCO_SANITIZER_IN_FLAGS} carry -fsanitize=thread, which PYCO_THREAD_SANITIZER now says itself "
                            "with -O1 and the canary: this is a build directory the old tsan preset configured. It is only said twice "
                            "here; remove the directory once (rm -rf build/tsan) and configure it again.")
        else()
            message(WARNING "${PYCO_SANITIZER_IN_FLAGS} carry -fsanitize=thread with PYCO_THREAD_SANITIZER off: a thread sanitizer "
                            "at the build type's optimisation - -O0 in Debug, where it misses a race on a struct its owner reads by name - "
                            "with no canary to show it sees. Say it with -DPYCO_THREAD_SANITIZER=ON (the tsan preset does), and remove "
                            "a build directory the old tsan preset configured once (rm -rf build/tsan).")
        endif()
    endif()
endif()
# The address sanitizer said in a flags string is the same mistake: a sanitizer with no canary and no poisoned arenas,
# at the build type's optimisation. Said with -DPYCO_ADDRESS_SANITIZER=ON (the asan preset does) it is both.
if(PYCO_MAIN_PROJECT AND NOT PYCO_ADDRESS_SANITIZER)
    foreach(flags_variable CMAKE_C_FLAGS CMAKE_CXX_FLAGS CMAKE_OBJC_FLAGS CMAKE_EXE_LINKER_FLAGS)
        if("${${flags_variable}}" MATCHES "-fsanitize=[a-z,]*address")
            message(WARNING "${flags_variable} carries -fsanitize=address with PYCO_ADDRESS_SANITIZER off: no canary shows it sees, and "
                            "the arenas are not poisoned, so a write inside one is unseen. Say it with -DPYCO_ADDRESS_SANITIZER=ON (the asan "
                            "preset does).")
        endif()
    endforeach()
endif()

# **pyco-sanitizer**: the sanitizer's flags as an INTERFACE target, so they reach whatever links it -
# pyco-base links it PUBLIC, so that is pyco base and everything that links pyco base. A target of an app's that links
# no archive of pyco base's and should still be instrumented links it itself. It always exists, empty with neither
# sanitizer on, so an app's CMake names it with no `if`.
add_library(pyco-sanitizer INTERFACE)
if(PYCO_SANITIZER_COMPILE_OPTIONS)
    target_compile_options(pyco-sanitizer INTERFACE "$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:${PYCO_SANITIZER_COMPILE_OPTIONS}>")
    target_link_options(pyco-sanitizer INTERFACE ${PYCO_SANITIZER_LINK_OPTIONS})
endif()

# **pyco_sanitizer_ignore(target file)**: an app's own unsigned wraps by design, named in a list of its
# own beside pyco base's - clang takes -fsanitize-ignorelist= more than once and honours every file, so nothing of pyco
# base's list is copied. Under PYCO_ADDRESS_SANITIZER the file is given to `target`'s compiles (PRIVATE: an app's list
# is its own sources'); otherwise nothing is done. clang names the file among each object's dependencies, so an edit to
# it rebuilds what it covers. Write it as pyco base's is written (pyco_base/sanitizer/unsigned.ignore.in): functions by
# their mangled names, paths whole.
function(pyco_sanitizer_ignore target file)
    if(PYCO_ADDRESS_SANITIZER)
        get_filename_component(list_path "${file}" ABSOLUTE)
        target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-fsanitize-ignorelist=${list_path}>")
    endif()
endfunction()

# SYSTEM: what thirdparty's targets hand their consumers - SDL's headers above all - is included as a
# system header, which is how a compiler is told "not ours". Under PYCO_WARNINGS_AS_ERRORS a newer
# compiler's warning inside a vendored header would otherwise fail our build over code that is not
# ours to fix. The vendored include directories pyco base names itself are marked the same way below.
add_subdirectory(thirdparty SYSTEM)

# pyco base's static archives: **every member under a name of its own** (cmake/archive.cmake says why).
# `ar` names a member by its object's file name alone, and a directory is this tree's namespace -
# components/buttons.cpp beside game/buttons.cpp, three input.cpp - so the archive held one name for
# two objects, and the debugger and dsymutil, which find an object's debug information by that name,
# lost one of each: no breakpoint in one file of every pair, no line in a dist .dSYM.
# The sources keep their names; the rule
# below hands each object to `ar` under its target and path, for a batch of objects or several, and
# pyco_check_archive refuses an archive that holds a name twice. Set after thirdparty, so SDL's own
# archives keep CMake's rule: only what pyco base ships goes through this one. Wherever the archiver is
# `ar`; MSVC's `lib` is left alone, since no Windows build has been run here and what it names a
# member by has not been looked at - the first Windows build is where that is found out. OBJC is
# SDL's, always on Apple; OBJCXX a parent's that enables it, where apple.mm makes pyco-base an OBJCXX target.
if(NOT MSVC AND CMAKE_AR)
    foreach(language C CXX OBJC OBJCXX)
        set(CMAKE_${language}_ARCHIVE_CREATE
            "\"${CMAKE_COMMAND}\" -DMODE=create -DAR=<CMAKE_AR> -DARCHIVE=<TARGET> -P \"${CMAKE_CURRENT_LIST_DIR}/cmake/archive.cmake\" -- <LINK_FLAGS> -- <OBJECTS>")
        set(CMAKE_${language}_ARCHIVE_APPEND
            "\"${CMAKE_COMMAND}\" -DMODE=append -DAR=<CMAKE_AR> -DARCHIVE=<TARGET> -P \"${CMAKE_CURRENT_LIST_DIR}/cmake/archive.cmake\" -- <LINK_FLAGS> -- <OBJECTS>")
    endforeach()
    set(PYCO_UNIQUE_ARCHIVE_MEMBERS ON)
endif()

# The guard: after every build of the archive, no member name twice (cmake/check_archive.cmake), so
# a rule that stopped being in effect, or two objects that flatten to one name, fail the build where
# they happen - the way tests/link/check.cmake reads the link test's binary.
function(pyco_check_archive target)
    if(PYCO_UNIQUE_ARCHIVE_MEMBERS)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -DAR=${CMAKE_AR} -DARCHIVE=$<TARGET_FILE:${target}>
                    -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/cmake/check_archive.cmake"
            VERBATIM)
    endif()
endfunction()

# Applies the house rules to a target: warnings on - and errors, under PYCO_WARNINGS_AS_ERRORS -
# exceptions/RTTI off. MSVC's /W4 set has never been compiled here (there is no Windows machine
# here), so /WX is not switched on blind: the first Windows build is where that set is swept
# and joins the gate.
function(pyco_configure_target target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /GR- /EHs-c- /D_HAS_EXCEPTIONS=0)
    else()
        target_compile_options(${target} PRIVATE
            -Wall -Wextra -Wshadow -Wno-unused-parameter -Wno-missing-field-initializers
            -fno-exceptions -fno-rtti)
        if(PYCO_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()

# Post-build strip for executables when PYCO_STRIP is on. Debug info is moved to
# a side file first so crash logs and profiles can still be symbolicated:
#   macOS: <exe>.dSYM (dsymutil), then strip
#   Linux: <exe>.debug (objcopy --only-keep-debug + debuglink), then strip
#   MSVC:  nothing to do, the .pdb is already separate
function(pyco_strip_target target)
    if(NOT PYCO_STRIP)
        return()
    endif()
    if(APPLE)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND dsymutil $<TARGET_FILE:${target}> -o $<TARGET_FILE:${target}>.dSYM
            COMMAND strip $<TARGET_FILE:${target}>
            COMMENT "Stripping ${target} (debug info in ${target}.dSYM)")
    elseif(UNIX)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_OBJCOPY} --only-keep-debug $<TARGET_FILE:${target}> $<TARGET_FILE:${target}>.debug
            COMMAND ${CMAKE_STRIP} --strip-unneeded $<TARGET_FILE:${target}>
            COMMAND ${CMAKE_OBJCOPY} --add-gnu-debuglink=$<TARGET_FILE:${target}>.debug $<TARGET_FILE:${target}>
            COMMENT "Stripping ${target} (debug info in ${target}.debug)")
    endif()
endfunction()

# ---- pyco base: one static library that already contains SDL3 ------------------
# The SDL object files are folded into libpyco-base.a, so an app links `pyco base`
# and nothing else (plus the system frameworks SDL itself needs).
include(GNUInstallDirs) # CMAKE_INSTALL_BINDIR for the notices install rule

add_library(pyco-base STATIC
    pyco_base/src/core/logging.cpp
    pyco_base/src/core/memory.cpp
    pyco_base/src/core/threads.cpp
    pyco_base/src/core/strings.cpp
    pyco_base/src/core/decimal.cpp
    pyco_base/src/core/date_time.cpp
    pyco_base/src/core/hashing.cpp
    pyco_base/src/core/math.cpp
    pyco_base/src/core/random.cpp
    pyco_base/src/core/image.cpp
    pyco_base/src/shapes.cpp
    pyco_base/src/application/application.cpp
    pyco_base/src/application/window.cpp
    pyco_base/src/application/events.cpp
    pyco_base/src/application/input.cpp
    pyco_base/src/application/surface.cpp
    pyco_base/src/application/system.cpp
    pyco_base/src/application/drag.cpp
    pyco_base/src/application/menu.cpp
    pyco_base/src/ui/theme.cpp
    pyco_base/src/ui/tree.cpp
    pyco_base/src/ui/state.cpp
    pyco_base/src/ui/layout.cpp
    pyco_base/src/ui/style.cpp
    pyco_base/src/ui/sheet.cpp
    pyco_base/src/ui/styles.cpp
    pyco_base/src/ui/motion.cpp
    pyco_base/src/ui/render.cpp
    pyco_base/src/ui/render_software.cpp
    pyco_base/src/ui/input.cpp
    pyco_base/src/ui/leader.cpp
    pyco_base/src/ui/focus.cpp
    pyco_base/src/ui/drag.cpp
    pyco_base/src/ui/layers.cpp
    pyco_base/src/ui/inspector.cpp
    pyco_base/src/ui/components/lists.cpp
    pyco_base/src/ui/components/tree.cpp
    pyco_base/src/ui/components/table.cpp
    pyco_base/src/ui/components/tiles.cpp
    pyco_base/src/ui/components/properties.cpp
    pyco_base/src/ui/components/nodes.cpp
    pyco_base/src/ui/components/dock.cpp
    pyco_base/src/ui/components/text.cpp
    pyco_base/src/ui/components/icons.cpp
    pyco_base/src/ui/components/buttons.cpp
    pyco_base/src/ui/components/editing.cpp
    pyco_base/src/ui/components/tags.cpp
    pyco_base/src/ui/components/fields.cpp
    pyco_base/src/ui/components/numbers.cpp
    pyco_base/src/ui/components/sliders.cpp
    pyco_base/src/ui/components/popups.cpp
    pyco_base/src/ui/components/pickers.cpp
    pyco_base/src/ui/components/references.cpp
    pyco_base/src/ui/components/dates.cpp
    pyco_base/src/ui/components/tooltips.cpp
    pyco_base/src/ui/components/modals.cpp
    pyco_base/src/ui/components/chrome.cpp
    pyco_base/src/ui/components/panes.cpp
    pyco_base/src/ui/components/game/faces.cpp
    pyco_base/src/ui/components/game/panels.cpp
    pyco_base/src/ui/components/game/buttons.cpp
    pyco_base/src/ui/components/game/sliders.cpp
    pyco_base/src/ui/components/game/lists.cpp
    pyco_base/src/ui/components/game/dialogs.cpp
    pyco_base/src/ui/components/game/hud.cpp
    pyco_base/src/ui/components/game/slots.cpp
    pyco_base/src/ui/components/diagram/view.cpp
    pyco_base/src/ui/components/diagram/nodes.cpp
    pyco_base/src/ui/components/diagram/gestures.cpp
    pyco_base/src/ui/components/diagram/keys.cpp
    pyco_base/src/ui/components/diagram/ports.cpp
    pyco_base/src/ui/components/diagram/labels.cpp
    pyco_base/src/ui/components/diagram/wires.cpp
    pyco_base/src/ui/components/diagram/routing.cpp
    pyco_base/src/ui/components/diagram/separating.cpp
    pyco_base/src/ui/components/diagram/markers.cpp
    pyco_base/src/ui/components/diagram/pen.cpp
    pyco_base/src/ui/components/diagram/snapping.cpp
    pyco_base/src/ui/components/grid/axis.cpp
    pyco_base/src/ui/components/grid/panes.cpp
    pyco_base/src/ui/components/grid/selection.cpp
    pyco_base/src/ui/components/grid/keymap.cpp
    pyco_base/src/ui/components/grid/view.cpp
    pyco_base/src/ui/components/grid/draw.cpp
    pyco_base/src/ui/components/grid/merges.cpp
    pyco_base/src/ui/components/grid/headers.cpp
    pyco_base/src/ui/components/grid/input.cpp
    pyco_base/src/ui/components/grid/editing.cpp
    pyco_base/src/ui/components/authoring/canvas.cpp
    pyco_base/src/ui/components/authoring/waveform.cpp
    pyco_base/src/ui/components/authoring/curves.cpp
    pyco_base/src/ui/components/authoring/editors.cpp
    pyco_base/src/ui/components/authoring/gradients.cpp
    pyco_base/src/ui/components/authoring/histogram.cpp
    pyco_base/src/ui/components/authoring/levels.cpp
    pyco_base/src/ui/components/charts/scales.cpp
    pyco_base/src/ui/components/charts/data.cpp
    pyco_base/src/ui/components/charts/frame.cpp
    pyco_base/src/ui/components/charts/series.cpp
    pyco_base/src/ui/components/charts/polar.cpp
    pyco_base/src/ui/components/charts/space3.cpp
    pyco_base/src/ui/components/charts/series3.cpp
    pyco_base/src/ui/components/charts/ticks.cpp
    pyco_base/src/ui/components/editor/document.cpp
    pyco_base/src/ui/components/editor/lines.cpp
    pyco_base/src/ui/components/editor/rows.cpp
    pyco_base/src/ui/components/editor/wraps.cpp
    pyco_base/src/ui/components/editor/sections.cpp
    pyco_base/src/ui/components/editor/keymap.cpp
    pyco_base/src/ui/components/editor/view.cpp
    pyco_base/src/ui/components/editor/draw.cpp
    pyco_base/src/ui/components/editor/minimap.cpp
    pyco_base/src/ui/components/editor/find.cpp
    pyco_base/src/ui/components/editor/navigation.cpp
    pyco_base/src/ui/components/editor/view_record.cpp
    pyco_base/src/ui/components/editor/intelligence.cpp
    pyco_base/src/ui/components/editor/sources.cpp
    pyco_base/src/ui/components/editor/completion.cpp
    pyco_base/src/ui/components/editor/questions.cpp
    pyco_base/src/ui/components/editor/field.cpp
    pyco_base/src/ui/components/editor/block.cpp
    pyco_base/src/text/atlas.cpp
    pyco_base/src/text/face.cpp
    pyco_base/src/text/system_face.cpp
    pyco_base/src/text/cascade.cpp
    pyco_base/src/text/tables.cpp
    pyco_base/src/text/color.cpp
    pyco_base/src/text/sequences.cpp
    pyco_base/src/text/layout.cpp
    pyco_base/src/text/bidi.cpp
    pyco_base/src/text/boundaries.cpp
    pyco_base/src/text/buffer.cpp
    pyco_base/src/text/scan.cpp
    pyco_base/src/text/encoding.cpp
    pyco_base/src/text/diff.cpp
    pyco_base/src/text/conflicts.cpp
    pyco_base/src/text/word_query.cpp
    pyco_base/src/text/undo.cpp
    pyco_base/src/text/editor.cpp
    pyco_base/src/text/bridge.cpp
    pyco_base/src/text/proposal.cpp
    pyco_base/src/text/keymap.cpp
    pyco_base/src/text/language.cpp
    pyco_base/src/text/regex.cpp
    pyco_base/src/text/highlight.cpp
    pyco_base/src/fonts.cpp
    pyco_base/src/audio.cpp
    pyco_base/src/filesystem.cpp
    pyco_base/src/ignore.cpp
    pyco_base/src/walk.cpp
    pyco_base/src/search.cpp
    pyco_base/src/transfer.cpp
    pyco_base/src/watcher/watcher.cpp
    pyco_base/src/watcher/apple.cpp
    pyco_base/src/watcher/linux.cpp
    pyco_base/src/watcher/windows.cpp
    pyco_base/src/watcher/none.cpp
    pyco_base/src/watcher/buffers.cpp
    pyco_base/src/document/lexer.cpp
    pyco_base/src/document/numbers.cpp
    pyco_base/src/document/base64.cpp
    pyco_base/src/document/readers.cpp
    pyco_base/src/document/writers.cpp
    pyco_base/src/document/format.cpp
    pyco_base/src/document/lines.cpp
    pyco_base/src/document/cursor.cpp
    pyco_base/src/document/document.cpp
    pyco_base/src/document/schema.cpp
    pyco_base/src/document/provider.cpp
    pyco_base/src/nodes/tree.cpp
    pyco_base/src/nodes/hierarchy.cpp
    pyco_base/src/nodes/names.cpp
    pyco_base/src/nodes/aspects.cpp
    pyco_base/src/nodes/transform.cpp
    pyco_base/src/nodes/debug.cpp
    pyco_base/src/nodes/commands.cpp
    pyco_base/src/diagram/graph.cpp
    pyco_base/src/diagram/edits.cpp
    pyco_base/src/diagram/walks.cpp
    pyco_base/src/diagram/copies.cpp
    pyco_base/src/diagram/document.cpp
    pyco_base/src/diagram/outlines.cpp
    pyco_base/src/diagram/vpsc.cpp
    pyco_base/src/diagram/router.cpp
    pyco_base/src/diagram/separation.cpp
    pyco_base/src/diagram/guides.cpp
    pyco_base/src/jobs.cpp
    pyco_base/src/process/process.cpp
    pyco_base/src/process/posix.cpp
    pyco_base/src/process/apple.cpp
    pyco_base/src/process/linux.cpp
    pyco_base/src/process/windows.cpp
    pyco_base/src/process/rules.cpp
    $<TARGET_OBJECTS:SDL3-static>
    $<TARGET_OBJECTS:SDL3_mixer-static>
)
if(PYCO_GRAPHICS)
    target_sources(pyco-base PRIVATE
        pyco_base/src/graphics/graphics.cpp
        pyco_base/src/graphics/formats.cpp
        pyco_base/src/graphics/resources.cpp
        pyco_base/src/graphics/texture_files.cpp
        pyco_base/src/graphics/uploads.cpp
        pyco_base/src/graphics/commands.cpp
        pyco_base/src/graphics/transfers.cpp
        pyco_base/src/graphics/records.cpp
        pyco_base/src/graphics/swapchain.cpp
        pyco_base/src/ui/render_gpu.cpp)
else()
    # The header, internal.h and the sources that touch graphics (ui, jobs) read this;
    # PUBLIC so an app sees the same pyco_base.h the library was built with.
    target_compile_definitions(pyco-base PUBLIC PYCO_NO_GRAPHICS)
endif()
if(APPLE)
    # The custom-titlebar bits SDL has no API for live in one Objective-C++ file, compiled by the C++
    # compiler: CMake takes .mm for C++ while OBJCXX is not enabled, and pyco base never enables it.
    # The language is said, not inferred - SDL's own rule for its .m files - and never by the LANGUAGE
    # source property, which under CMP0119 adds a `-x c++` of CMake's own. In a parent that enables
    # OBJCXX for itself the file is OBJCXX again, and these options say the same there.
    target_sources(pyco-base PRIVATE pyco_base/src/application/apple.mm)
    set_source_files_properties(pyco_base/src/application/apple.mm PROPERTIES COMPILE_OPTIONS "-x;objective-c++;-fobjc-arc")
    # A face the system has installed is read through CoreText (text/system_face.cpp), which SDL's own
    # frameworks do not bring: said here, PUBLIC, so whatever links the archive links them too.
    target_link_libraries(pyco-base PUBLIC "-framework CoreText" "-framework CoreGraphics" "-framework CoreFoundation")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # The system's cascade asks fontconfig (text/system_face.cpp): written and read, not built here.
    find_package(Fontconfig REQUIRED)
    target_link_libraries(pyco-base PUBLIC Fontconfig::Fontconfig)
elseif(WIN32)
    # ... and DirectWrite on Windows; the shell and COM for the file manager's reveal and the Trash (application/system.cpp,
    # filesystem.cpp), said here rather than left to SDL's own list: written and read, not built here.
    target_link_libraries(pyco-base PUBLIC dwrite ole32 shell32 uuid)
endif()
target_compile_features(pyco-base PUBLIC cxx_std_20)
if(APPLE)
    # The watcher's native source, FSEvents (src/watcher/apple.cpp): on the link interface, so a parent links it with
    # nothing of its own.
    target_link_libraries(pyco-base PUBLIC "-framework CoreServices")
endif()
# The sanitizer's flags, PUBLIC: pyco base's own sources compile with them, and so does every target that links
# pyco-base - a parent's program as much as our own - which links the runtime the instrumented archive needs
# (`pyco-sanitizer` above). With neither sanitizer on, the target holds nothing.
target_link_libraries(pyco-base PUBLIC pyco-sanitizer)
target_include_directories(pyco-base PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/pyco_base
    ${PYCO_CONFIG_DIR}
)
# Vendored, so system headers (add_subdirectory(thirdparty SYSTEM) above says why)
target_include_directories(pyco-base SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/SDL3_mixer-3.2.4/include)
target_include_directories(pyco-base SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/fonts) # the built-in fonts, fonts.cpp only
target_include_directories(pyco-base SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/stb)   # stb_truetype, text/face.cpp only
target_link_libraries(pyco-base PUBLIC SDL3::Headers)

# SDL's static target knows which system libraries / frameworks it needs; carry
# those usage requirements over without linking libSDL3.a itself.
get_target_property(PYCO_SDL_LINK_LIBS SDL3-static INTERFACE_LINK_LIBRARIES)
if(PYCO_SDL_LINK_LIBS)
    target_link_libraries(pyco-base PUBLIC ${PYCO_SDL_LINK_LIBS})
endif()
get_target_property(PYCO_SDL_LINK_OPTS SDL3-static INTERFACE_LINK_OPTIONS)
if(PYCO_SDL_LINK_OPTS)
    target_link_options(pyco-base PUBLIC ${PYCO_SDL_LINK_OPTS})
endif()
get_target_property(PYCO_SDL_DEFS SDL3-static INTERFACE_COMPILE_DEFINITIONS)
if(PYCO_SDL_DEFS)
    target_compile_definitions(pyco-base PUBLIC ${PYCO_SDL_DEFS})
endif()

pyco_configure_target(pyco-base)
pyco_check_archive(pyco-base)

# **pyco-sanitizer-options**: the sanitizers' default options (pyco_base/sanitizer/options.cpp: no
# abort, so no crash dialog outside the debugger; no leak check; no symbolizer child), for a program to link - pyco
# base's test programs and an app's alike. One object in the program itself: the runtime finds these functions at load
# time among the program's exports, and nothing asks for them at link time, so a member of an archive would never be
# pulled out of it, and an INTERFACE source would put a copy into every archive that links it. Empty with neither
# sanitizer on, so a program names it with no `if`. A program with options of its own (tests/tsan/probe.cpp) does not
# link it.
if(PYCO_ADDRESS_SANITIZER OR PYCO_THREAD_SANITIZER)
    add_library(pyco-sanitizer-options OBJECT pyco_base/sanitizer/options.cpp)
    # **It links no target**: an OBJECT library hands its own link items on to every program that links it, so a
    # PRIVATE pyco-base named libpyco-base.a a second time on each program's line ("ld: warning: ignoring duplicate
    # libraries"). It needs pyco_base.h - whose name says which sanitizer the object is built under - and the
    # sanitizers' flags, so it takes them as properties: pyco-base's include path, definitions and C++ standard, and
    # pyco-sanitizer's compile options. Its system directories stay system ones.
    target_include_directories(pyco-sanitizer-options PRIVATE $<TARGET_PROPERTY:pyco-base,INTERFACE_INCLUDE_DIRECTORIES>)
    target_include_directories(pyco-sanitizer-options SYSTEM PRIVATE $<TARGET_PROPERTY:pyco-base,INTERFACE_SYSTEM_INCLUDE_DIRECTORIES>)
    target_compile_definitions(pyco-sanitizer-options PRIVATE $<TARGET_PROPERTY:pyco-base,INTERFACE_COMPILE_DEFINITIONS>)
    target_compile_features(pyco-sanitizer-options PRIVATE $<TARGET_PROPERTY:pyco-base,INTERFACE_COMPILE_FEATURES>)
    target_compile_options(pyco-sanitizer-options PRIVATE $<TARGET_PROPERTY:pyco-sanitizer,INTERFACE_COMPILE_OPTIONS>)
    pyco_configure_target(pyco-sanitizer-options)
else()
    add_library(pyco-sanitizer-options INTERFACE)
endif()

# The licences of what is compiled into libpyco-base.a (pyco base, SDL3, SDL3_mixer, the fonts, stb, git's histogram,
# PCG32, Schubfach, fast_float, the theme presets' palettes).
# The three OFL fonts require it: a binary that links pyco base must ship these notices.
# Installed next to the runtime so packaging picks it up by default.
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/THIRD-PARTY-NOTICES.txt
    DESTINATION ${CMAKE_INSTALL_BINDIR}
    COMPONENT pyco-base-notices)

# ---- pyco-svg: the SVG front end (separate library, depends on pyco base) ----
# Produces shapes::figure_t, which is core, so this builds with or without the graphics
# module. An app links it only to read .svg at run time; a baked icon header does not.
add_library(pyco-svg STATIC ${PYCO_OPT_IN}
    pyco_base/svg/xml.cpp
    pyco_base/svg/geometry.cpp
    pyco_base/svg/color.cpp
    pyco_base/svg/svg.cpp
)
target_link_libraries(pyco-svg PUBLIC pyco-base)
pyco_configure_target(pyco-svg)
pyco_check_archive(pyco-svg)

# ---- pyco-json: JSON for talking to other programs (separate library, depends on pyco base) ----
# The protocols an editor speaks to language servers and agents, and later glTF. Pure code over
# core and text, so it builds with or without the graphics module. pyco base's own data stays
# .pdoc; an app links this only when it talks to a program that speaks JSON (docs/json.md).
add_library(pyco-json STATIC ${PYCO_OPT_IN}
    pyco_base/json/strings.cpp
    pyco_base/json/open.cpp
    pyco_base/json/cursor.cpp
    pyco_base/json/writer.cpp
    pyco_base/json/framer.cpp
)
target_link_libraries(pyco-json PUBLIC pyco-base)
pyco_configure_target(pyco-json)
pyco_check_archive(pyco-json)

# ---- pyco-git: git through the git program (separate library, depends on pyco base) ----
# Status, a file's text at a commit, blame, log, diff, refs and worktrees, read from the git program's
# machine-readable output over the process module. Pure code over core and the process module, so it
# builds with or without the graphics module; an app links it only when it speaks git (docs/git.md).
add_library(pyco-git STATIC ${PYCO_OPT_IN}
    pyco_base/git/rules.cpp
    pyco_base/git/command.cpp
    pyco_base/git/context.cpp
    pyco_base/git/repository.cpp
    pyco_base/git/request.cpp
    pyco_base/git/batch.cpp
    pyco_base/git/operation.cpp
    pyco_base/git/graph.cpp
)
target_link_libraries(pyco-git PUBLIC pyco-base)
pyco_configure_target(pyco-git)
pyco_check_archive(pyco-git)

# Offline compiler. Turns a folder of .svg into one generated header of icon data.
add_executable(pyco-svgc ${PYCO_OPT_IN} tools/svgc/main.cpp)
# The sanitizers' options, in each tool as in any program: a tool runs inside the build.
target_link_libraries(pyco-svgc PRIVATE pyco-svg pyco-sanitizer-options)
pyco_configure_target(pyco-svgc)

# Sprite sheet documents: import a TexturePacker XML once, check a document, draw one with its
# slice lines. Links pyco base alone - the image loader, `document` and `shapes::blit` are all it
# needs - so there is no cycle to work around the way pyco-svgc and pyco-shaderc have one.
add_executable(pyco-sheetc ${PYCO_OPT_IN} tools/sheetc/main.cpp)
target_link_libraries(pyco-sheetc PRIVATE pyco-base pyco-sanitizer-options)
pyco_configure_target(pyco-sheetc)

# ---- pyco-shaders: the shader compiler (separate library, depends on pyco base) ----
# Part of the graphics module: its output is graphics::shader_description_t, its limits are
# graphics::MAXIMUM_*. Not built when PYCO_GRAPHICS is off, nor is pyco-shaderc.
if(PYCO_GRAPHICS)
add_library(pyco-shaders STATIC ${PYCO_OPT_IN}
    pyco_base/shaders/preprocessor.cpp
    pyco_base/shaders/lexer.cpp
    pyco_base/shaders/parser.cpp
    pyco_base/shaders/checker.cpp
    pyco_base/shaders/layout.cpp
    pyco_base/shaders/emit.cpp
    pyco_base/shaders/shaders.cpp
    pyco_base/shaders/symbols.cpp
    pyco_base/shaders/provider.cpp
)
target_link_libraries(pyco-shaders PUBLIC pyco-base)
pyco_configure_target(pyco-shaders)
pyco_check_archive(pyco-shaders)

# Offline compiler. Generates one C++ header per .psl with the MSL/HLSL text, the
# resource counts and the uniform structs padded to the shader layout.
add_executable(pyco-shaderc ${PYCO_OPT_IN} tools/shaderc/main.cpp)
target_link_libraries(pyco-shaderc PRIVATE pyco-shaders pyco-sanitizer-options)
pyco_configure_target(pyco-shaderc)
endif()

# pyco_add_shaders(<target> SHADERS a.psl b.psl ...)
#   Compiles each .psl at build time into ${CMAKE_CURRENT_BINARY_DIR}/shaders/<name>_shader.h
#   (namespace <name>_shader) and adds that directory to <target>'s include path.
function(pyco_add_shaders target)
    if(NOT PYCO_GRAPHICS)
        message(FATAL_ERROR "pyco_add_shaders(${target}): shaders need the graphics module (PYCO_GRAPHICS is OFF)")
    endif()
    cmake_parse_arguments(ARG "" "" "SHADERS" ${ARGN})
    set(output_directory ${CMAKE_CURRENT_BINARY_DIR}/shaders)
    file(MAKE_DIRECTORY ${output_directory})
    foreach(shader ${ARG_SHADERS})
        get_filename_component(shader_name ${shader} NAME_WE)
        get_filename_component(shader_path ${shader} ABSOLUTE)
        set(header ${output_directory}/${shader_name}_shader.h)
        add_custom_command(
            OUTPUT ${header}
            COMMAND pyco-shaderc ${shader_path} --header ${header} --namespace ${shader_name}_shader --label ${shader_name}
            DEPENDS ${shader_path} pyco-shaderc
            COMMENT "Compiling shader ${shader_name}.psl"
            VERBATIM)
        target_sources(${target} PRIVATE ${header})
    endforeach()
    target_include_directories(${target} PRIVATE ${output_directory})
endfunction()

# The ui core's shader compiled into libpyco-base.a, regenerated on demand:
#     cmake --build --preset debug --target pyco-ui-shader
# Not part of any build's dependency graph, for the same reason as the icons below:
# pyco-shaderc links pyco-shaders which links pyco base, so pyco base cannot run it while
# building itself. The generated header is committed; regenerate it after editing ui.psl.
# This and the two below write into pyco base's own source tree, so a parent never has them.
if(PYCO_MAIN_PROJECT AND PYCO_GRAPHICS)
add_custom_target(pyco-ui-shader
    COMMAND pyco-shaderc ${CMAKE_CURRENT_SOURCE_DIR}/pyco_base/src/ui/shaders/ui.psl
                            --header ${CMAKE_CURRENT_SOURCE_DIR}/pyco_base/src/ui/ui_shader.h
                            --namespace ui_shader --label ui
    DEPENDS pyco-shaderc ${CMAKE_CURRENT_SOURCE_DIR}/pyco_base/src/ui/shaders/ui.psl
    COMMENT "Regenerating pyco_base/src/ui/ui_shader.h from pyco_base/src/ui/shaders/ui.psl"
    VERBATIM)
endif()

# The shader language's own words, baked into libpyco-base.a for text::language_psl(),
# regenerated on demand:
#     cmake --build --preset debug --target pyco-psl-keywords
# The same cycle as the shader above - pyco-shaderc links pyco-shaders which links
# pyco base - so the header is committed and a pyco-shaders-tests case checks it against the
# compiler's own tables, which is what keeps the two from drifting.
if(PYCO_MAIN_PROJECT AND PYCO_GRAPHICS)
add_custom_target(pyco-psl-keywords
    COMMAND pyco-shaderc --keywords ${CMAKE_CURRENT_SOURCE_DIR}/pyco_base/src/text/psl_keywords.h
    DEPENDS pyco-shaderc
    COMMENT "Regenerating pyco_base/src/text/psl_keywords.h from the shader compiler's word tables"
    VERBATIM)
endif()

# The built-in icon set compiled into libpyco-base.a, regenerated on demand:
#     cmake --build --preset debug --target pyco-builtin-icons
# Not part of any build's dependency graph on purpose. pyco-svgc links pyco-svg which
# links pyco base, so pyco base cannot run it while building itself; the generated header is
# committed, exactly as the converted fonts are.
# The tool reads the list itself. Expanding it here with file(STRINGS) would resolve it at
# configure time, so editing the list would quietly regenerate the old set until the next
# reconfigure - which is exactly what happened once.
if(PYCO_MAIN_PROJECT)
add_custom_target(pyco-builtin-icons
    COMMAND pyco-svgc --header ${CMAKE_CURRENT_SOURCE_DIR}/pyco_base/src/builtin_icons.h
                         --namespace pyco::_builtin_icons
                         --list ${CMAKE_CURRENT_SOURCE_DIR}/pyco_base/icons/list.txt
                         --root ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/tabler-icons-main/icons/outline
    DEPENDS pyco-svgc ${CMAKE_CURRENT_SOURCE_DIR}/pyco_base/icons/list.txt
    COMMENT "Regenerating pyco_base/src/builtin_icons.h from pyco_base/icons/list.txt"
    VERBATIM)
endif()

# pyco_add_icons(<target> NAME <set> ICONS a.svg b.svg ... [DIRECTORIES d1 d2 ...])
#   Compiles the listed .svg at build time into
#   ${CMAKE_CURRENT_BINARY_DIR}/icons/<set>_icons.h (namespace <set>_icons) and adds that
#   directory to <target>'s include path. Only the icons named here are baked, so an app
#   carries the forty it uses rather than a whole set; the header needs pyco_base.h for the
#   types alone and never a link against libpyco-svg.
function(pyco_add_icons target)
    cmake_parse_arguments(ARG "" "NAME" "ICONS;DIRECTORIES" ${ARGN})
    if(NOT ARG_NAME)
        message(FATAL_ERROR "pyco_add_icons(${target}): NAME <set> is required")
    endif()
    if(NOT ARG_ICONS AND NOT ARG_DIRECTORIES)
        message(FATAL_ERROR "pyco_add_icons(${target}): give it ICONS and/or DIRECTORIES")
    endif()
    set(output_directory ${CMAKE_CURRENT_BINARY_DIR}/icons)
    file(MAKE_DIRECTORY ${output_directory})
    set(header ${output_directory}/${ARG_NAME}_icons.h)
    set(inputs "")
    foreach(icon ${ARG_ICONS})
        get_filename_component(icon_path ${icon} ABSOLUTE)
        list(APPEND inputs ${icon_path})
    endforeach()
    # A directory is walked by the tool, so its .svg files are the dependency list: glob at
    # configure time only to know what to re-run on, never to decide what gets baked.
    set(dependencies ${inputs})
    foreach(directory ${ARG_DIRECTORIES})
        get_filename_component(directory_path ${directory} ABSOLUTE)
        list(APPEND inputs ${directory_path})
        file(GLOB_RECURSE found CONFIGURE_DEPENDS ${directory_path}/*.svg)
        list(APPEND dependencies ${found})
    endforeach()
    add_custom_command(
        OUTPUT ${header}
        COMMAND pyco-svgc --header ${header} --namespace ${ARG_NAME}_icons ${inputs}
        DEPENDS ${dependencies} pyco-svgc
        COMMENT "Compiling icon set ${ARG_NAME}"
        VERBATIM)
    target_sources(${target} PRIVATE ${header})
    target_include_directories(${target} PRIVATE ${output_directory})
endfunction()

if(PYCO_BUILD_EXAMPLES)
    add_subdirectory(examples)
    add_subdirectory(tests)
endif()
