# check.cmake - pyco base as a subdirectory, one command from the source root:
#
#   cmake -P tests/subdirectory/check.cmake                        all four steps
#   cmake -DCONFIGURE_ONLY=ON -P tests/subdirectory/check.cmake    step 1 alone: seconds, builds nothing
#
# tests/subdirectory/ is a parent project of the suite's own that builds pyco base with add_subdirectory and says
# nothing for its sake. What pyco base needs from a parent it says on its targets, and what it leaves in a parent's
# build is read here. It stops at the first failure:
#
#  1. configure-only, each in a directory made fresh (build/subdirectory-fresh/), seconds each:
#     - the plain parent: no build type in its cache; libpyco-base.a under the subdirectory's own binary directory, not
#       the parent's lib/; none of the three targets that regenerate pyco base's committed headers (pyco-ui-shader,
#       pyco-psl-keywords, pyco-builtin-icons) defined, as its build's `help` lists them; the parent's own program
#       compiled at C++20, said by pyco-base, not by the parent; no Objective-C++ enabled, and apple.mm compiled by
#       the C++ compiler as Objective-C++ at C++20 with ARC;
#     - the parent with Objective-C++ of its own: apple.mm, now CMake's OBJCXX, at C++20 with ARC;
#     - PYCO_BUILD_EXAMPLES on: no generated file names the parent's source directory with thirdparty/ or examples/
#       under it, which is where CMAKE_SOURCE_DIR points when pyco base is not the main project;
#     - PYCO_THREAD_SANITIZER on: the parent's program links with -fsanitize=thread, since an instrumented archive
#       needs the sanitizer's runtime at every link, and the parent's own source compiles with it;
#     - PYCO_ADDRESS_SANITIZER on, in a Release parent: the parent's own source compiles with the whole
#       set, pyco base's ignore list named, at -O1 after Release's -O3; its program links the runtime; and pyco base's
#       configured list names its own files by their whole paths, never by a glob an app's files would match;
#  2. `all` in the persistent build/subdirectory, configured as a parent configures it: no compile_commands.json
#     written, since the parent never asked for one (an earlier one is removed first); the parent's minimal
#     program builds, and none of the opt-in archives or the tools does - their files are removed first, so one
#     built for step 3 last time is not taken for one `all` built;
#  3. parent_full built and run: every archive, every public header and the headers a parent's build generates; one
#     line and exit 0, no window, no device;
#  4. the parent's own code under the address sanitizer, in the persistent build/subdirectory-asan:
#     parent_asan_probe (asan_probe.cpp) built and run once a shape - a heap read past a block and an unsigned wrap,
#     each in the parent's own code and each reported by its kind; the same wrap named in the parent's own list, and a
#     control, clean; every shape told PYCO_ADDRESS_SANITIZED, with the sanitizers' options among the program's
#     exports - the probe linked with -dead_strip as an app's may be, and asking by dlsym, as the runtime finds them.
#
# Its first run builds SDL again (minutes at -j 4), and again instrumented for step 4; later ones are incremental. It is
# due after touching any CMake file - CMakeLists.txt, cmake/, thirdparty/CMakeLists.txt, examples/ and tests/
# CMakeLists, this directory - and when a public header or target is added. Each step's
# output is kept beside its build.

cmake_minimum_required(VERSION 3.25)
get_filename_component(ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(PARENT "${ROOT}/tests/subdirectory")
set(FRESH "${ROOT}/build/subdirectory-fresh")
set(BUILD "${ROOT}/build/subdirectory")

function(fail text)
    message(FATAL_ERROR "subdirectory check: ${text}")
endfunction()

# Configures the parent into a directory made fresh, with the generator the presets use; the output is kept in it.
function(configure_fresh name)
    set(directory "${FRESH}/${name}")
    file(REMOVE_RECURSE "${directory}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${PARENT}" -B "${directory}" -G "Unix Makefiles" -DCMAKE_EXPORT_COMPILE_COMMANDS=ON ${ARGN}
        RESULT_VARIABLE configured
        OUTPUT_VARIABLE output
        ERROR_VARIABLE output)
    file(WRITE "${directory}/configure.txt" "${output}")
    if(NOT configured EQUAL 0)
        fail("the ${name} parent did not configure - ${directory}/configure.txt says why")
    endif()
endfunction()

# The compile command of one source, from a fresh directory's compile_commands.json.
function(compile_command result name source)
    file(READ "${FRESH}/${name}/compile_commands.json" commands)
    string(REGEX REPLACE "([][+.*()^$?|\\\\])" "\\\\\\1" source_pattern "${source}")
    string(REGEX MATCH "\"command\": \"([^\n]*)\",\n[ ]*\"file\": \"${source_pattern}\"" found "${commands}")
    if(NOT found)
        fail("the ${name} parent compiles no ${source}")
    endif()
    set(${result} "${CMAKE_MATCH_1}" PARENT_SCOPE)
endfunction()

function(require_in text pattern what)
    if(NOT text MATCHES "${pattern}")
        fail("${what}: no ${pattern} in ${text}")
    endif()
endfunction()

# 1. configure-only
configure_fresh(plain)
file(STRINGS "${FRESH}/plain/CMakeCache.txt" build_type REGEX "^CMAKE_BUILD_TYPE:")
if(NOT build_type MATCHES "^CMAKE_BUILD_TYPE:[A-Z]*=$")
    fail("the parent set no build type, and its cache holds ${build_type}: pyco base chose one for the whole build")
endif()
include("${FRESH}/plain/parent_targets.cmake")
string(FIND "${PYCO_BASE_FILE}" "${PYCO_BASE_BINARY_DIRECTORY}/" archive_at)
if(NOT archive_at EQUAL 0)
    fail("libpyco-base.a goes to ${PYCO_BASE_FILE}, outside the subdirectory's own ${PYCO_BASE_BINARY_DIRECTORY}")
endif()
execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${FRESH}/plain" --target help
    RESULT_VARIABLE listed
    OUTPUT_VARIABLE targets
    ERROR_VARIABLE targets)
if(NOT listed EQUAL 0 OR NOT targets MATCHES "parent_minimal")
    fail("the plain parent's build listed no targets: ${targets}")
endif()
foreach(maintenance pyco-ui-shader pyco-psl-keywords pyco-builtin-icons)
    if(targets MATCHES "\\.\\.\\. ${maintenance}\n")
        fail("the parent's build defines ${maintenance}, which writes into pyco base's own source tree")
    endif()
endforeach()
compile_command(minimal_command plain "${PARENT}/minimal.cpp")
require_in("${minimal_command}" "-std=(c|gnu)\\+\\+20" "the parent's program, which said no standard of its own")
if(APPLE)
    file(GLOB objective_cxx "${FRESH}/plain/CMakeFiles/*/CMakeOBJCXXCompiler.cmake")
    if(objective_cxx)
        fail("Objective-C++ is enabled in a parent that never asked for it: ${objective_cxx}")
    endif()
    compile_command(apple_command plain "${ROOT}/pyco_base/src/application/apple.mm")
    foreach(flag "-x objective-c\\+\\+" "-std=c\\+\\+20" "-fobjc-arc" "-fno-exceptions" "-fno-rtti")
        require_in("${apple_command}" "${flag}" "apple.mm, compiled by the C++ compiler")
    endforeach()

    configure_fresh(objcxx -DPARENT_OBJCXX=ON)
    compile_command(apple_command objcxx "${ROOT}/pyco_base/src/application/apple.mm")
    foreach(flag "-std=(c|gnu)\\+\\+(20|2a)" "-fobjc-arc")
        require_in("${apple_command}" "${flag}" "apple.mm, in a parent that enables Objective-C++")
    endforeach()
endif()

configure_fresh(examples -DPYCO_BUILD_EXAMPLES=ON)
file(GLOB_RECURSE generated "${FRESH}/examples/*.make" "${FRESH}/examples/Makefile" "${FRESH}/examples/*.txt" "${FRESH}/examples/*.json")
foreach(file ${generated})
    file(READ "${file}" text)
    foreach(directory thirdparty examples)
        string(FIND "${text}" "${PARENT}/${directory}/" named_at)
        if(NOT named_at EQUAL -1)
            fail("${file} names ${PARENT}/${directory}/: a path of pyco base's own taken from the parent's source directory")
        endif()
    endforeach()
endforeach()

configure_fresh(sanitizer -DPYCO_THREAD_SANITIZER=ON)
file(READ "${FRESH}/sanitizer/CMakeFiles/parent_minimal.dir/link.txt" link_rule)
require_in("${link_rule}" "-fsanitize=thread" "the parent's program, linking an archive built with the thread sanitizer")
# The flags reach the parent's own code, not only its link: minimal.cpp is compiled with them.
compile_command(parent_command sanitizer "${PARENT}/minimal.cpp")
require_in("${parent_command}" "-fsanitize=thread" "the parent's own source, under PYCO_THREAD_SANITIZER")

# The address sanitizer's set, in a parent with a build type of its own: the parent's own source compiled
# with every flag, pyco base's list named, and -O1 the last level on the line, after Release's -O3; its program linked
# with the runtime; and pyco base's list naming pyco base's own files alone - a path in it written whole, never a glob
# that an app's own tests/core/ would match too.
configure_fresh(asan -DPYCO_ADDRESS_SANITIZER=ON -DCMAKE_BUILD_TYPE=Release)
compile_command(parent_command asan "${PARENT}/minimal.cpp")
foreach(flag "-fsanitize=address,undefined" "-fsanitize=unsigned-integer-overflow" "-fsanitize-ignorelist=[^ ]*/pyco-base/sanitizer/unsigned\\.ignore")
    require_in("${parent_command}" "${flag}" "the parent's own source, under PYCO_ADDRESS_SANITIZER")
endforeach()
string(REGEX MATCHALL "-O[0-3sz]" levels "${parent_command}")
list(GET levels -1 last_level)
if(NOT last_level STREQUAL "-O1")
    fail("the parent's own source compiles at ${last_level} under the address sanitizer, not -O1: ${parent_command}")
endif()
file(READ "${FRESH}/asan/CMakeFiles/parent_minimal.dir/link.txt" link_rule)
require_in("${link_rule}" "-fsanitize=address" "the parent's program, linking an archive built with the address sanitizer")
# A program that links pyco base and the sanitizers' options names libpyco-base.a once: the options object links no
# target, so it hands its consumer nothing to link twice (Apple's ld warns of a duplicate).
file(READ "${FRESH}/asan/CMakeFiles/parent_asan_probe.dir/link.txt" link_rule)
string(REGEX MATCHALL "libpyco-base\\.a" archive_names "${link_rule}")
list(LENGTH archive_names archive_count)
if(NOT archive_count EQUAL 1)
    fail("parent_asan_probe's link names libpyco-base.a ${archive_count} times, not once: ${FRESH}/asan/CMakeFiles/parent_asan_probe.dir/link.txt")
endif()
file(READ "${FRESH}/asan/pyco-base/sanitizer/unsigned.ignore" pyco_list)
if(pyco_list MATCHES "\nsrc:[^/]")
    fail("pyco base's unsigned.ignore has a path not written whole, which would match an app's own files: ${FRESH}/asan/pyco-base/sanitizer/unsigned.ignore")
endif()
string(FIND "${pyco_list}" "\nsrc:${ROOT}/tests/core/*" anchored_at)
if(anchored_at EQUAL -1)
    fail("pyco base's unsigned.ignore does not name ${ROOT}/tests/core/ by its whole path")
endif()
if(CONFIGURE_ONLY)
    message(STATUS "subdirectory check: step 1 passed (configure-only)")
    return()
endif()

# 2. `all` in the persistent directory, configured as a parent configures it: without asking for compile_commands.json,
# which pyco base must then not write. The file is removed first, so one an earlier configure wrote is not taken for
# one this configure wrote.
file(REMOVE "${BUILD}/compile_commands.json")
execute_process(
    COMMAND "${CMAKE_COMMAND}" -S "${PARENT}" -B "${BUILD}" -G "Unix Makefiles"
    RESULT_VARIABLE configured
    OUTPUT_VARIABLE output
    ERROR_VARIABLE output)
file(WRITE "${BUILD}/configure.txt" "${output}")
if(NOT configured EQUAL 0)
    fail("the parent did not configure in ${BUILD} - ${BUILD}/configure.txt says why")
endif()
if(EXISTS "${BUILD}/compile_commands.json")
    fail("the parent never asked for compile_commands.json, and its build wrote one")
endif()
include("${BUILD}/parent_targets.cmake")
file(REMOVE ${OPT_IN_FILES} "${BUILD}/parent_minimal")
execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${BUILD}" --parallel 4
    RESULT_VARIABLE built
    OUTPUT_VARIABLE output
    ERROR_VARIABLE output)
file(WRITE "${BUILD}/build-all.txt" "${output}")
if(NOT built EQUAL 0)
    fail("the parent's `all` did not build - ${BUILD}/build-all.txt says why")
endif()
if(NOT EXISTS "${BUILD}/parent_minimal")
    fail("the parent's `all` built and left no parent_minimal")
endif()
foreach(file ${OPT_IN_FILES})
    if(EXISTS "${file}")
        fail("the parent's `all` built ${file}, which the parent never linked")
    endif()
endforeach()

# 3. parent_full
execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${BUILD}" --target parent_full --parallel 4
    RESULT_VARIABLE built
    OUTPUT_VARIABLE output
    ERROR_VARIABLE output)
file(WRITE "${BUILD}/build-full.txt" "${output}")
if(NOT built EQUAL 0)
    fail("parent_full did not build - ${BUILD}/build-full.txt says why")
endif()
file(MAKE_DIRECTORY "${BUILD}/home")
set(ENV{CFFIXED_USER_HOME} "${BUILD}/home")
execute_process(
    COMMAND "${BUILD}/parent_full"
    RESULT_VARIABLE full_exit
    OUTPUT_VARIABLE output
    ERROR_VARIABLE output)
if(NOT full_exit EQUAL 0 OR NOT output MATCHES "^parent_full: ")
    fail("parent_full exited ${full_exit}: ${output}")
endif()
set(full_line "${output}")

# 4. the parent's own code seen by the address sanitizer: parent_asan_probe built in its own persistent
# directory, configured with PYCO_ADDRESS_SANITIZER on, and run once a shape, as tests/asan/check.cmake runs pyco base's
# probe. Every shape first says what the parent's code was told - PYCO_ADDRESS_SANITIZED, and the options its program
# links - and then: `heap` reported by its kind and exiting with the sanitizer's 1 (no abort: the options are read),
# `unsigned` reported in the parent's own tests/core/wraps.cpp (pyco base's list names pyco base's files alone), and
# `listed` and `none` clean (the parent's own list is honoured beside pyco base's). The environment says nothing.
set(ASAN_BUILD "${ROOT}/build/subdirectory-asan")
execute_process(
    COMMAND "${CMAKE_COMMAND}" -S "${PARENT}" -B "${ASAN_BUILD}" -G "Unix Makefiles" -DPYCO_ADDRESS_SANITIZER=ON -DCMAKE_BUILD_TYPE=Debug
    RESULT_VARIABLE configured
    OUTPUT_VARIABLE output
    ERROR_VARIABLE output)
file(WRITE "${ASAN_BUILD}/configure.txt" "${output}")
if(NOT configured EQUAL 0)
    fail("the parent did not configure with PYCO_ADDRESS_SANITIZER on in ${ASAN_BUILD} - ${ASAN_BUILD}/configure.txt says why")
endif()
execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${ASAN_BUILD}" --target parent_asan_probe --parallel 4
    RESULT_VARIABLE built
    OUTPUT_VARIABLE output
    ERROR_VARIABLE output)
file(WRITE "${ASAN_BUILD}/build-probe.txt" "${output}")
if(NOT built EQUAL 0)
    fail("parent_asan_probe did not build - ${ASAN_BUILD}/build-probe.txt says why")
endif()
# A link that warns is read, not passed: a duplicate archive was one. Only a build that linked
# says anything here; step 1's count of the archive on the link line holds whether or not this build relinked.
if(output MATCHES "ld: warning")
    fail("parent_asan_probe's link warned - ${ASAN_BUILD}/build-probe.txt")
endif()
set(ENV{ASAN_OPTIONS} "")
set(ENV{UBSAN_OPTIONS} "")
# The clean shapes first: none and listed report nothing, so a program without its options - not linked, stripped or
# hidden, as the probe sees by asking through dlsym the way the runtime finds them - or without the name fails here, on
# what it was told, before a shape that makes a fault runs: the sanitizers abort on macOS by default, and an abort
# outside the debugger shows a crash dialog.
foreach(shape none listed unsigned heap)
    execute_process(
        COMMAND "${ASAN_BUILD}/parent_asan_probe" ${shape}
        RESULT_VARIABLE probe_exit
        OUTPUT_VARIABLE output
        ERROR_VARIABLE output)
    file(WRITE "${ASAN_BUILD}/asan-probe-${shape}.txt" "${output}")
    if(NOT output MATCHES "parent_asan_probe: sanitized; options \"[^\"]*abort_on_error=0")
        fail("parent_asan_probe ${shape}: the parent's code was not told it is sanitized, or its program has not the sanitizers' options (exit ${probe_exit}) - ${ASAN_BUILD}/asan-probe-${shape}.txt")
    endif()
    if(shape STREQUAL "heap")
        if(NOT output MATCHES "ERROR: AddressSanitizer: heap-buffer-overflow" OR NOT probe_exit EQUAL 1)
            fail("parent_asan_probe heap: no heap-buffer-overflow in the parent's own code, or not the sanitizer's exit 1 (exit ${probe_exit}) - ${ASAN_BUILD}/asan-probe-heap.txt")
        endif()
    elseif(shape STREQUAL "unsigned")
        if(NOT output MATCHES "tests/core/wraps\\.cpp:[0-9]+:[0-9]+: runtime error: unsigned integer overflow" OR probe_exit EQUAL 0)
            fail("parent_asan_probe unsigned: the parent's own wrap in its tests/core/ was not reported (exit ${probe_exit}) - ${ASAN_BUILD}/asan-probe-unsigned.txt")
        endif()
    elseif(NOT probe_exit EQUAL 0 OR output MATCHES "runtime error|ERROR: AddressSanitizer")
        fail("parent_asan_probe ${shape}: not clean (exit ${probe_exit}) - ${ASAN_BUILD}/asan-probe-${shape}.txt")
    endif()
endforeach()
message(STATUS "subdirectory check: the parent's own code is seen - heap and unsigned reported by their kinds, the parent's list honoured, the options read")
message(STATUS "subdirectory check: passed - ${full_line}")
