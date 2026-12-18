# check.cmake - the address sanitizer's gate, one command from the source root:
#
#   cmake -P tests/asan/check.cmake                 the asan preset (configure it once: cmake --preset asan)
#   cmake -DBUILD=<dir> -P tests/asan/check.cmake   another build with PYCO_ADDRESS_SANITIZER on
#   cmake -DLISTING=ON -P tests/asan/check.cmake    **a listing, never a verdict** (the asan-listing preset): every
#                                                   report goes on, and the run lists them all in asan-listing.txt
#   cmake -DPROBE_ONLY=ON -P tests/asan/check.cmake the canary alone (steps 1 and 2, the probe built): a change to the
#                                                   sanitizer's flags or options is shown seen before a suite is run
#
# **A sanitizer's silence is evidence only from a sanitizer shown to see**, as the thread sanitizer's gate holds. So
# the canary runs first:
#
#  1. builds pyco-asan-probe and pyco-base-tests, so no verdict is about a stale binary;
#  2. runs the probe once for each fault it makes (probe.cpp), and requires each **reported by its own kind**: a heap
#     write past a block as AddressSanitizer's heap-buffer-overflow (UndefinedBehaviorSanitizer's object-size answers a
#     block it can see first, which is why the probe hides it), a read after a free, a write into an arena
#     allocation's redzone and a read after an arena's rewind as use-after-poison - the last two are pyco base's own
#     arena, poisoned under this build (core/memory.cpp) - and a count of zero less one as an unsigned integer overflow.
# The control shape, none, must run clean - and it mixes a value through hash_mix, whose wrap is
#     clean only while pyco_base/sanitizer/unsigned.ignore.in is read. A toolchain or a flag that blinds one fails
#     here, naming it, before any suite is believed;
#  3. runs pyco-base-tests whole with --counts: no report of the address sanitizer's, none of the undefined-behaviour
#     sanitizer's - an unsigned wrap included, outside what unsigned.ignore names - every check passed;
#  4. runs the opt-in libraries' runners whole, one after another - pyco-json-tests, pyco-svg-tests, pyco-git-tests and
#     pyco-shaders-tests - each judged as the core suite is: no report, its exit 0, every check passed.
#     Their faults are seen nowhere else: a read past a block in a release build passes its checks (the shaders
#     preprocessor's #if read past its list, was caught by the sanitizers alone).
#
# The sanitizers' options are linked into each program (pyco_base/sanitizer/options.cpp, the pyco-sanitizer-options
# target): what the shell carries cannot change a verdict, and a report exits rather than aborting, which outside the
# debugger would show a crash dialog. Each run's whole output is kept beside the binaries (asan-probe-<shape>.txt,
# asan-core-tests.txt, asan-<runner>.txt), since a report is the thing to read when a step fails.

cmake_minimum_required(VERSION 3.25)
get_filename_component(ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

# **The listing**: a build whose reports go on, so one run gives the whole list. A report after
# a real overflow may be its cascade - each is read before it is believed, the first of a cascade the only one
# counted - so its run is a list to read and never the gate's verdict, and says so first.
if(LISTING)
    message(STATUS "asan check: A LISTING, NOT A VERDICT - every report goes on; the list is in asan-listing.txt, each item to be read before it is believed")
    set(PRESET asan-listing)
else()
    set(PRESET asan)
endif()
if(DEFINED BUILD)
    get_filename_component(BUILD "${BUILD}" ABSOLUTE BASE_DIR "${ROOT}")
    set(BUILD_COMMAND "${CMAKE_COMMAND}" --build "${BUILD}")
else()
    set(BUILD "${ROOT}/build/${PRESET}")
    set(BUILD_COMMAND "${CMAKE_COMMAND}" --build --preset ${PRESET})
endif()

# **A home of the runs' own**: the binaries write under the home - preferences, git's fixtures, the shaders'
# cases - so where the caller gave none (CFFIXED_USER_HOME, which macOS's own directories are read under), the runs get
# one under the build, made fresh, and nothing is left in the person's Library; a caller's own is kept. Linux reads HOME,
# which the gate leaves as it is: a person's, there.
if("$ENV{CFFIXED_USER_HOME}" STREQUAL "")
    set(HOME_DIRECTORY "${BUILD}/asan-home")
    file(REMOVE_RECURSE "${HOME_DIRECTORY}")
    file(MAKE_DIRECTORY "${HOME_DIRECTORY}")
    set(ENV{CFFIXED_USER_HOME} "${HOME_DIRECTORY}")
    message(STATUS "asan check: the runs' home is ${HOME_DIRECTORY} - CFFIXED_USER_HOME was not set")
else()
    message(STATUS "asan check: the runs' home is the caller's, $ENV{CFFIXED_USER_HOME}")
endif()

# 1. every binary, current
if(PROBE_ONLY)
    set(TARGETS pyco-asan-probe)
else()
    set(TARGETS pyco-asan-probe pyco-base-tests pyco-json-tests pyco-svg-tests pyco-git-tests pyco-shaders-tests)
endif()
execute_process(
    COMMAND ${BUILD_COMMAND} --target ${TARGETS}
    WORKING_DIRECTORY "${ROOT}"
    RESULT_VARIABLE BUILT)
if(NOT BUILT EQUAL 0)
    message(FATAL_ERROR "asan check: the build failed - configure the preset first (cmake --preset ${PRESET}), or point BUILD at a build with PYCO_ADDRESS_SANITIZER on")
endif()

# Where the binaries run: fresh, inside the build.
set(RUN_DIRECTORY "${BUILD}/asan-run")
file(REMOVE_RECURSE "${RUN_DIRECTORY}")
file(MAKE_DIRECTORY "${RUN_DIRECTORY}")
set(ENV{ASAN_OPTIONS} "")
set(ENV{UBSAN_OPTIONS} "")
if(LISTING)
    # Over the compiled options (pyco_base/sanitizer/options.cpp): the listing build's reports go on.
    set(ENV{ASAN_OPTIONS} "halt_on_error=0")
    set(ENV{UBSAN_OPTIONS} "halt_on_error=0")
endif()

# 2. the canary: each shape reported by its own kind, and the control clean
set(UNSEEN "")
foreach(shape_and_kind "heap|ERROR: AddressSanitizer: heap-buffer-overflow" "freed|ERROR: AddressSanitizer: heap-use-after-free" "redzone|ERROR: AddressSanitizer: use-after-poison"
                       "rewound|ERROR: AddressSanitizer: use-after-poison" "unsigned|runtime error: unsigned integer overflow")
    string(REPLACE "|" ";" shape_and_kind "${shape_and_kind}")
    list(GET shape_and_kind 0 SHAPE)
    list(GET shape_and_kind 1 KIND)
    execute_process(
        COMMAND "${BUILD}/bin/pyco-asan-probe" ${SHAPE}
        WORKING_DIRECTORY "${RUN_DIRECTORY}"
        RESULT_VARIABLE PROBE_EXIT
        OUTPUT_VARIABLE PROBE_OUTPUT
        ERROR_VARIABLE PROBE_OUTPUT)
    file(WRITE "${BUILD}/asan-probe-${SHAPE}.txt" "${PROBE_OUTPUT}")
    string(FIND "${PROBE_OUTPUT}" "${KIND}" SEEN)
    if(SEEN EQUAL -1 OR (PROBE_EXIT EQUAL 0 AND NOT LISTING)) # a listing's report goes on, to a clean exit
        list(APPEND UNSEEN "${SHAPE} (${KIND} wanted; exit ${PROBE_EXIT})")
    endif()
endforeach()
execute_process(
    COMMAND "${BUILD}/bin/pyco-asan-probe" none
    WORKING_DIRECTORY "${RUN_DIRECTORY}"
    RESULT_VARIABLE PROBE_EXIT
    OUTPUT_VARIABLE PROBE_OUTPUT
    ERROR_VARIABLE PROBE_OUTPUT)
file(WRITE "${BUILD}/asan-probe-none.txt" "${PROBE_OUTPUT}")
if(NOT PROBE_EXIT EQUAL 0 OR NOT PROBE_OUTPUT MATCHES "nothing reported" OR PROBE_OUTPUT MATCHES "ERROR: AddressSanitizer" OR PROBE_OUTPUT MATCHES "runtime error")
    list(APPEND UNSEEN "the control, none, which must run clean - its hash_mix wraps unless unsigned.ignore is read (exit ${PROBE_EXIT})")
endif()
if(UNSEEN)
    list(JOIN UNSEEN "; " UNSEEN_TEXT)
    message(FATAL_ERROR "asan check: the sanitizer is not seeing what it must. Not as wanted: ${UNSEEN_TEXT}. No suite's silence means "
                        "anything until this passes; each shape's output is in ${BUILD}/asan-probe-<shape>.txt")
endif()
message(STATUS "asan check: the probe was seen - heap, freed, redzone, rewound and unsigned each reported by its own kind, the control clean")
if(PROBE_ONLY)
    message(STATUS "asan check: the canary alone (PROBE_ONLY) - no suite was run, so this is no verdict on one")
    return()
endif()

# 3. the core suite: no report of either sanitizer's, every check passed
execute_process(
    COMMAND "${BUILD}/bin/pyco-base-tests" --counts
    WORKING_DIRECTORY "${RUN_DIRECTORY}"
    RESULT_VARIABLE SUITE_EXIT
    OUTPUT_VARIABLE SUITE_OUTPUT
    ERROR_VARIABLE SUITE_OUTPUT)
file(WRITE "${BUILD}/asan-core-tests.txt" "${SUITE_OUTPUT}")
string(REGEX MATCHALL "ERROR: AddressSanitizer: [a-z-]+" SUITE_ADDRESS "${SUITE_OUTPUT}")
list(LENGTH SUITE_ADDRESS SUITE_ADDRESS_COUNT)
string(REGEX MATCHALL "[^\n]*runtime error: [^\n]+" SUITE_UNDEFINED "${SUITE_OUTPUT}")
list(LENGTH SUITE_UNDEFINED SUITE_UNDEFINED_COUNT)
string(REGEX MATCH "pyco-base-tests: [0-9]+ check\\(s\\), [0-9]+ failure\\(s\\)" SUITE_TALLY "${SUITE_OUTPUT}")
# Each distinct report once, in the order met, for a listing: the address sanitizer's by its summary (kind, where, in
# which function), the undefined-behaviour sanitizer's - an unsigned wrap outside unsigned.ignore among them - by its own
# line; the FAIL lines of the run's own checks beside them, each under the runner's name.
function(_asan_listed name output exit tally)
    string(REGEX MATCHALL "SUMMARY: AddressSanitizer: [^\n]+" listed "${output}")
    string(REGEX MATCHALL "[^\n]*runtime error: [^\n]+" undefined "${output}")
    list(APPEND listed ${undefined})
    list(REMOVE_DUPLICATES listed)
    string(REGEX MATCHALL "\nFAIL[^\n]+" failed "${output}")
    list(LENGTH listed listed_count)
    list(LENGTH failed failed_count)
    list(JOIN listed "\n" listed_text)
    list(JOIN failed "" failed_text)
    set(LISTING_TEXT "${LISTING_TEXT}=== ${name}: ${listed_count} distinct report(s), ${failed_count} FAIL line(s); exit ${exit}; ${tally}\n${listed_text}\n--- FAIL lines${failed_text}\n" PARENT_SCOPE)
    math(EXPR total "${LISTED_TOTAL} + ${listed_count}")
    set(LISTED_TOTAL "${total}" PARENT_SCOPE)
    math(EXPR total "${FAILED_TOTAL} + ${failed_count}")
    set(FAILED_TOTAL "${total}" PARENT_SCOPE)
endfunction()
set(LISTING_TEXT "")
set(LISTED_TOTAL 0)
set(FAILED_TOTAL 0)
if(LISTING)
    _asan_listed(pyco-base-tests "${SUITE_OUTPUT}" "${SUITE_EXIT}" "${SUITE_TALLY}")
elseif(NOT SUITE_EXIT EQUAL 0 OR NOT SUITE_ADDRESS_COUNT EQUAL 0 OR NOT SUITE_UNDEFINED_COUNT EQUAL 0)
    message(FATAL_ERROR "asan check: pyco-base-tests exited ${SUITE_EXIT} with ${SUITE_ADDRESS_COUNT} address report(s) and ${SUITE_UNDEFINED_COUNT} "
                        "undefined-behaviour report(s) (${SUITE_TALLY}); its output is in ${BUILD}/asan-core-tests.txt")
else()
    string(REGEX MATCHALL "pyco-base-tests: count [^\n]+" SUITE_COUNTS "${SUITE_OUTPUT}")
    list(LENGTH SUITE_COUNTS SUITE_COUNT_LINES)
    message(STATUS "asan check: ${SUITE_TALLY}, 0 reports; ${SUITE_COUNT_LINES} case count(s) in ${BUILD}/asan-core-tests.txt")
endif()

# 4. the opt-in libraries' runners, each whole, one after another - judged as the core suite: no report,
#    exit 0, every check passed. A runner's tally is its own line (the shaders runner's is "N passed, N failed"); its
#    peak memory, the line every runner prints at its end, is said beside it.
foreach(runner_and_tally "pyco-json-tests|pyco-json-tests: [0-9]+ check\\(s\\), [0-9]+ failure\\(s\\)" "pyco-svg-tests|pyco-svg-tests: [0-9]+ check\\(s\\), [0-9]+ failure\\(s\\)"
                         "pyco-git-tests|pyco-git-tests: [0-9]+ check\\(s\\), [0-9]+ failure\\(s\\)" "pyco-shaders-tests|\n[0-9]+ passed, [0-9]+ failed")
    string(REPLACE "|" ";" runner_and_tally "${runner_and_tally}")
    list(GET runner_and_tally 0 RUNNER)
    list(GET runner_and_tally 1 TALLY_PATTERN)
    execute_process(
        COMMAND "${BUILD}/bin/${RUNNER}"
        WORKING_DIRECTORY "${RUN_DIRECTORY}"
        RESULT_VARIABLE RUNNER_EXIT
        OUTPUT_VARIABLE RUNNER_OUTPUT
        ERROR_VARIABLE RUNNER_OUTPUT)
    file(WRITE "${BUILD}/asan-${RUNNER}.txt" "${RUNNER_OUTPUT}")
    string(REGEX MATCH "${TALLY_PATTERN}" RUNNER_TALLY "${RUNNER_OUTPUT}")
    string(STRIP "${RUNNER_TALLY}" RUNNER_TALLY)
    string(REGEX MATCH "footprint [0-9]+ bytes \\([0-9.]+ MiB\\)" RUNNER_PEAK "${RUNNER_OUTPUT}")
    if(LISTING)
        _asan_listed(${RUNNER} "${RUNNER_OUTPUT}" "${RUNNER_EXIT}" "${RUNNER_TALLY}")
        continue()
    endif()
    string(REGEX MATCHALL "ERROR: AddressSanitizer: [a-z-]+" RUNNER_ADDRESS "${RUNNER_OUTPUT}")
    list(LENGTH RUNNER_ADDRESS RUNNER_ADDRESS_COUNT)
    string(REGEX MATCHALL "[^\n]*runtime error: [^\n]+" RUNNER_UNDEFINED "${RUNNER_OUTPUT}")
    list(LENGTH RUNNER_UNDEFINED RUNNER_UNDEFINED_COUNT)
    if(NOT RUNNER_EXIT EQUAL 0 OR NOT RUNNER_ADDRESS_COUNT EQUAL 0 OR NOT RUNNER_UNDEFINED_COUNT EQUAL 0 OR RUNNER_TALLY STREQUAL "" OR NOT RUNNER_TALLY MATCHES " 0 fail")
        message(FATAL_ERROR "asan check: ${RUNNER} exited ${RUNNER_EXIT} with ${RUNNER_ADDRESS_COUNT} address report(s) and ${RUNNER_UNDEFINED_COUNT} "
                            "undefined-behaviour report(s) (${RUNNER_TALLY}); its output is in ${BUILD}/asan-${RUNNER}.txt")
    endif()
    if(NOT RUNNER_TALLY MATCHES "^${RUNNER}")
        set(RUNNER_TALLY "${RUNNER}: ${RUNNER_TALLY}") # the shaders runner's tally carries no name
    endif()
    message(STATUS "asan check: ${RUNNER_TALLY}, 0 reports; peak ${RUNNER_PEAK}")
endforeach()
if(LISTING)
    file(WRITE "${BUILD}/asan-listing.txt" "A LISTING, NOT A VERDICT: ${LISTED_TOTAL} distinct report(s), ${FAILED_TOTAL} FAIL line(s) over the core suite and the four runners\n${LISTING_TEXT}")
    message(STATUS "asan check: a listing - ${LISTED_TOTAL} distinct report(s), ${FAILED_TOTAL} FAIL line(s) over the core suite and the four runners; in ${BUILD}/asan-listing.txt. "
                   "Not a verdict.")
endif()
