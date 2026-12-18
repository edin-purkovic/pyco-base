# pyco-shaders-tests: golden-file tests for the shader compiler, plus a Metal
# compile of every generated MSL where a Metal device exists.
#   build/debug/bin/pyco-shaders-tests            run
#   build/debug/bin/pyco-shaders-tests --update   rewrite the golden files
if(PYCO_GRAPHICS)
    add_executable(pyco-shaders-tests shaders/run_tests.cpp)
    target_link_libraries(pyco-shaders-tests PRIVATE pyco-shaders)
    target_compile_definitions(pyco-shaders-tests PRIVATE PYCO_SHADER_TESTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/shaders")
    pyco_add_shaders(pyco-shaders-tests SHADERS shaders/cases/textured.psl) # a generated header, checked against the runtime compiler
    pyco_configure_target(pyco-shaders-tests)
endif()

# pyco-base-tests: headless checks for log sinks, random, the tracking allocator,
# filesystem, path helpers, the watcher, threads and jobs (and graphics from workers when
# the graphics module is built). Exit 0 on pass.
add_executable(pyco-base-tests core/run_tests.cpp)
target_link_libraries(pyco-base-tests PRIVATE pyco-base)
# The repository's own files are what the two built-in language descriptors are checked over:
# every .psl case and every .pdoc under examples/ and tests/.
target_compile_definitions(pyco-base-tests PRIVATE PYCO_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/..")
pyco_configure_target(pyco-base-tests)

# pyco-base-case: the suite's cases one at a time (core/case.cpp: the suite's own file with its
# main renamed), for a run that asks one thing. Built only when asked for, so a build of everything
# compiles the suite once:
#   cmake --build --preset debug --target pyco-base-case
#   build/debug/bin/pyco-base-case ui_placed   exit 0 on pass
add_executable(pyco-base-case EXCLUDE_FROM_ALL core/case.cpp)
target_link_libraries(pyco-base-case PRIVATE pyco-base)
target_compile_definitions(pyco-base-case PRIVATE PYCO_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/.." PYCO_TESTS_ASSET_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/ui/assets")
pyco_configure_target(pyco-base-case)
# What CoreText itself says of a system face, which the system face's case holds pyco base's answers to:
# a file of its own, since CoreText's header brings mach's `thread_t` and `semaphore_t` beside pyco base's.
if(APPLE)
    target_sources(pyco-base-tests PRIVATE core/coretext_reference.cpp)
    target_sources(pyco-base-case PRIVATE core/coretext_reference.cpp)
endif()
# What stb_truetype itself says of a font file, which the font tables' case holds pyco base's own readers to:
# the library compiles stb static inside text/face.cpp, so the suites have a copy of their own.
target_sources(pyco-base-tests PRIVATE core/stb_reference.cpp)
target_sources(pyco-base-case PRIVATE core/stb_reference.cpp)
target_include_directories(pyco-base-tests SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../thirdparty/stb)
target_include_directories(pyco-base-case SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../thirdparty/stb)

# pyco-process-child: the one program the process cases run besides /bin/sh, sleep, cat and printf
# - a child whose every behaviour is the test's own, so a case never depends on what a
# system tool does today. Plain C, linked to nothing of pyco base's, built with both suites, which are
# told where it is.
add_executable(pyco-process-child process/child.cpp)
target_compile_features(pyco-process-child PRIVATE cxx_std_20) # links no archive of pyco base's, so says its own
pyco_configure_target(pyco-process-child)
# Never instrumented: the thread sanitizer's runtime, started with the small environment a case gives
# its child, opens a descriptor of its own (fd 3), which the case that asks "the child holds 0, 1 and 2
# alone" would take for one of ours. The child is not under test, and has no thread to race. It links
# nothing of pyco base's, so the sanitizers' flags, which reach a target through `pyco-sanitizer` alone,
# never reach it, and its link carries no runtime.
add_dependencies(pyco-base-tests pyco-process-child)
add_dependencies(pyco-base-case pyco-process-child)
target_compile_definitions(pyco-base-tests PRIVATE PYCO_PROCESS_CHILD="$<TARGET_FILE:pyco-process-child>")
target_compile_definitions(pyco-base-case PRIVATE PYCO_PROCESS_CHILD="$<TARGET_FILE:pyco-process-child>")

# On Apple both measure as a process somebody is waiting on (core/apple.mm): a headless application
# that rests in the platform's wait is put in App Nap, and a napped suite times the OS and not the
# library. Foundation comes with SDL's own link requirements. Objective-C++ compiled by the C++
# compiler, said as pyco base's own application/apple.mm says it (the root CMakeLists.txt).
if(APPLE)
    target_sources(pyco-base-tests PRIVATE core/apple.mm)
    target_sources(pyco-base-case PRIVATE core/apple.mm)
    set_source_files_properties(core/apple.mm PROPERTIES COMPILE_OPTIONS "-x;objective-c++;-fobjc-arc")
endif()

# pyco-link-tests: a ui app using a broad spread of the component library and neither the code
# editor nor the data grid, whose linked binary is then read for their symbols (tests/link/
# check.cmake). pyco base is one static library, so what an app pays for is what the linker can
# reach from main - which is why a game carries neither of those two and a sheets tool carries no
# editor, with no configuration switch for any of it. That holds only while nothing in the
# always-linked core reaches them, and one call from the inspector or the theme would end it in a
# way that compiles, passes every other test and looks like nothing at all. The check runs as part
# of the build rather than as something to remember:
#   build/debug/bin/pyco-link-tests   the page declares headlessly; exit 0 on pass
add_executable(pyco-link-tests link/run_tests.cpp)
target_link_libraries(pyco-link-tests PRIVATE pyco-base)
pyco_configure_target(pyco-link-tests)
find_program(PYCO_NM NAMES llvm-nm nm)
if(PYCO_NM)
    add_custom_command(TARGET pyco-link-tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DBINARY=$<TARGET_FILE:pyco-link-tests> -DNM=${PYCO_NM}
                -P "${CMAKE_CURRENT_SOURCE_DIR}/link/check.cmake"
        VERBATIM)
else()
    # Said out loud rather than skipped quietly: a check nobody is told is missing reads exactly
    # like a check that passed.
    message(WARNING "no nm found: the link check will not run, so nothing guards the core against "
                    "reaching the code editor or the data grid (tests/link/run_tests.cpp)")
endif()

# pyco-svg-tests: the SVG front end. Small documents with checked geometry and checked
# diagnostics, plus an optional sweep over a real icon set:
#   build/debug/bin/pyco-svg-tests [<directory of .svg>]
add_executable(pyco-svg-tests svg/run_tests.cpp)
target_link_libraries(pyco-svg-tests PRIVATE pyco-svg)
pyco_configure_target(pyco-svg-tests)

# pyco-tools-tests: what the tools write from outside bytes. pyco-svgc, pyco-sheetc and, with the
# graphics module, pyco-shaderc are run as children on inputs whose names carry code, and the headers they write are
# compiled with -fsyntax-only by the build's own compiler (CMAKE_CXX_COMPILER, never a name on PATH) and pyco-base's own
# include directories and definitions, through a response file written here. Nothing generated is linked or run:
#   build/debug/bin/pyco-tools-tests   exit 0 on pass
add_executable(pyco-tools-tests tools/run_tests.cpp)
target_link_libraries(pyco-tools-tests PRIVATE pyco-base)
add_dependencies(pyco-tools-tests pyco-svgc pyco-sheetc)
set(pyco_tools_flags ${CMAKE_CURRENT_BINARY_DIR}/tools_check_$<CONFIG>.rsp)
set(pyco_tools_includes $<TARGET_PROPERTY:pyco-base,INTERFACE_INCLUDE_DIRECTORIES>)
set(pyco_tools_definitions $<TARGET_PROPERTY:pyco-base,INTERFACE_COMPILE_DEFINITIONS>)
set(pyco_tools_sysroot "")
if(CMAKE_OSX_SYSROOT)
    set(pyco_tools_sysroot "-isysroot\n${CMAKE_OSX_SYSROOT}\n")
endif()
file(GENERATE OUTPUT ${pyco_tools_flags}
    CONTENT "$<$<BOOL:${pyco_tools_includes}>:-I$<JOIN:${pyco_tools_includes},\n-I>\n>$<$<BOOL:${pyco_tools_definitions}>:-D$<JOIN:${pyco_tools_definitions},\n-D>\n>${pyco_tools_sysroot}")
target_compile_definitions(pyco-tools-tests PRIVATE
    PYCO_SVGC="$<TARGET_FILE:pyco-svgc>"
    PYCO_SHEETC="$<TARGET_FILE:pyco-sheetc>"
    PYCO_TOOLS_COMPILER="${CMAKE_CXX_COMPILER}"
    PYCO_TOOLS_FLAGS="${pyco_tools_flags}"
    PYCO_TOOLS_SOURCE="${PROJECT_SOURCE_DIR}"
    PYCO_TOOLS_PSL="${PROJECT_SOURCE_DIR}/examples/minimal/shaders/minimal.psl")
if(TARGET pyco-shaderc)
    add_dependencies(pyco-tools-tests pyco-shaderc)
    target_compile_definitions(pyco-tools-tests PRIVATE PYCO_SHADERC="$<TARGET_FILE:pyco-shaderc>")
endif()
pyco_configure_target(pyco-tools-tests)

# pyco-json-tests: the JSON library. Hand-written cases for every rule and every choice -
# JSONTestSuite's 35 implementation-defined inputs among them, each by its file's name - and the
# writer's, its output read back by the reader, and the framer's; given a clone of nst/JSONTestSuite at
# 1ef36fa01286, the sweep over its test_parsing/ (docs/json.md):
#   build/debug/bin/pyco-json-tests [<test_parsing directory>]   exit 0 on pass
add_executable(pyco-json-tests json/run_tests.cpp)
target_link_libraries(pyco-json-tests PRIVATE pyco-json)
pyco_configure_target(pyco-json-tests)

# pyco-git-tests: the git library. The rules that need no git on bytes of the suite's own, then git
# itself on fixture repositories the suite makes, under an isolation of its own - a scratch HOME and
# XDG_CONFIG_HOME, no global or system configuration, GIT_CEILING_DIRECTORIES, fixed identities and dates
# - so no setting of the machine's reaches it. Needs a git of at least 2.36 on PATH, and fails in words without one:
#   build/debug/bin/pyco-git-tests   exit 0 on pass
add_executable(pyco-git-tests git/run_tests.cpp)
target_link_libraries(pyco-git-tests PRIVATE pyco-git)
pyco_configure_target(pyco-git-tests)

# pyco-nodes-benchmark: what the nodes module's doors cost - the structural changes each with the
# next view, the transform sweeps, the per-node doors, create / attach / clone / destroy a node, the joins between an
# aspect's rows and a type's, and the handles of one tree another accepts - on synthetic trees at 1 100, 10 100 and
# 100 100 transform rows. Headless; built by every build so it follows the API, and judged at the release preset, alone:
#   build/release/bin/pyco-nodes-benchmark [--quick] [--rows N]   one line a measure, medians of repeated runs
add_executable(pyco-nodes-benchmark nodes/benchmark.cpp)
target_link_libraries(pyco-nodes-benchmark PRIVATE pyco-base)
pyco_configure_target(pyco-nodes-benchmark)

# pyco-ui-tests: the ui core's golden images. Each case is rendered through
# the software backend and, with the graphics module, the gpu backend into an offscreen
# target, and compared with tests/ui/golden/<platform>/<case>.<backend>.png:
#   build/debug/bin/pyco-ui-tests            run
#   build/debug/bin/pyco-ui-tests --update   rewrite the golden files
add_executable(pyco-ui-tests ui/run_tests.cpp)
target_link_libraries(pyco-ui-tests PRIVATE pyco-base)
target_compile_definitions(pyco-ui-tests PRIVATE PYCO_UI_TESTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/ui")
# The diagram looks' symbols and port marks: the test's own, baked as an app bakes
# its icons - the library ships no symbols, and the diagram examples carry their own.
pyco_add_icons(pyco-ui-tests NAME diagram_symbols DIRECTORIES ui/assets/symbols)
# The golden pages' own assets, which pyco-base-tests reads too: a sprite sheet document is
# data, and what a sprite's insets say is checkable without drawing anything.
target_compile_definitions(pyco-base-tests PRIVATE PYCO_TESTS_ASSET_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/ui/assets")
pyco_configure_target(pyco-ui-tests)

# pyco-tsan-probe: the thread sanitizer's canary (tests/tsan/probe.cpp says what it races on and
# why), built only where the sanitizer is on - anywhere else it is a program with a race in it.
# tests/tsan/check.cmake builds it and the core suite, runs it first, and believes the suite's
# silence only once both of its races were reported:
#   cmake -P tests/tsan/check.cmake
# pyco-asan-probe: the address sanitizer's canary (tests/asan/probe.cpp says each fault it makes), built only where the
# sanitizer is on. It links pyco base: two of its shapes are an arena's. tests/asan/check.cmake runs each shape and
# believes the suite's silence only once every one was reported by its own kind:
#   cmake -P tests/asan/check.cmake
if(PYCO_ADDRESS_SANITIZER)
    add_executable(pyco-asan-probe asan/probe.cpp)
    target_link_libraries(pyco-asan-probe PRIVATE pyco-base pyco-sanitizer-options)
    pyco_configure_target(pyco-asan-probe)
endif()
# Every test program links the sanitizers' default options (pyco_base/sanitizer/options.cpp: the target
# is empty with neither sanitizer on), so no environment changes a verdict and no report outside the debugger shows a
# crash dialog - as an app's programs link them.
foreach(test_program pyco-base-tests pyco-base-case pyco-ui-tests pyco-svg-tests pyco-json-tests pyco-git-tests pyco-link-tests pyco-tools-tests)
    target_link_libraries(${test_program} PRIVATE pyco-sanitizer-options)
endforeach()
if(TARGET pyco-shaders-tests)
    target_link_libraries(pyco-shaders-tests PRIVATE pyco-sanitizer-options)
endif()

if(PYCO_THREAD_SANITIZER)
    find_package(Threads REQUIRED)
    add_executable(pyco-tsan-probe tsan/probe.cpp)
    # Links no archive of pyco base's, so says its own standard, and takes the sanitizer's flags and runtime from
    # `pyco-sanitizer` directly. Its options are its own (probe.cpp), so it links no options target.
    target_link_libraries(pyco-tsan-probe PRIVATE Threads::Threads pyco-sanitizer)
    target_compile_features(pyco-tsan-probe PRIVATE cxx_std_20)
    pyco_configure_target(pyco-tsan-probe)
endif()

# A run's peak memory, one line at its exit (tests/peak_memory.h): every runner with a main says it, so a
# run's log and a long fuzz's summary carry what the machine gave it. A file of its own, as core/coretext_reference.cpp
# is: mach's header brings `thread_t` and `semaphore_t` beside pyco base's.
foreach(runner pyco-base-tests pyco-base-case pyco-link-tests pyco-svg-tests pyco-json-tests pyco-git-tests pyco-ui-tests pyco-tools-tests)
    target_sources(${runner} PRIVATE peak_memory.cpp)
endforeach()
if(TARGET pyco-shaders-tests)
    target_sources(pyco-shaders-tests PRIVATE peak_memory.cpp)
endif()
