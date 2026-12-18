# check.cmake - the thread sanitizer's gate, one command from the source root:
#
#   cmake -P tests/tsan/check.cmake                 the tsan preset (configure it once: cmake --preset tsan)
#   cmake -DBUILD=<dir> -P tests/tsan/check.cmake   another build with PYCO_THREAD_SANITIZER on
#   cmake -DPROBE_ONLY=ON -P tests/tsan/check.cmake the canary alone (steps 1 and 2, the probe built): a change to the
#                                                   sanitizer's flags is shown seen before a suite is run
#
# **A sanitizer's silence is evidence only from a sanitizer shown to see.** At -O0 Apple clang's
# ThreadSanitizer misses a race on an object on its owner's stack that the owner reads by its name -
# how a caller waits on its job's user_data or a wait group in pyco base - and "0 reports" said
# nothing about any of them until that was found. So
# the canary runs first:
#
#  1. builds pyco-tsan-probe, pyco-base-tests and pyco-git-tests, so no verdict is about a stale binary;
#  2. runs the probe, which races on purpose (probe.cpp), and requires a report for its stack shape
#     and one for its global shape - told apart by the sanitizer's own "Location is" line - and the
#     sanitizer's exit code, 66. **Seen, not counted**: how many reports one race yields is the
#     sanitizer's own deduplication, and a toolchain that reported both fields of a handover would be
#     seeing perfectly well. A toolchain or a flag that blinds the sanitizer fails here, naming the
#     shape it stopped seeing, before any suite is believed;
#  3. runs pyco-base-tests with --counts, and requires no report and every check passed - each case's
#     count is in its kept output, so two gates' totals that differ are read case by case
#     (tests/core/compare_counts.py), never guessed at;
#  4. runs pyco-git-tests the same way: the git library parses on a jobs worker and a request is
#     cancelled and destroyed while one does. It needs a git of at least 2.36 on PATH,
#     and its own isolation from the person's configuration is the suite's.
#
# Each run's whole output is kept beside the binaries (tsan-probe.txt, tsan-core-tests.txt,
# tsan-git-tests.txt), since a report is the thing to read when a step fails. The three binaries run
# with their working directory in the build's own scratch (tsan-run, made fresh each time), never in
# the repository or wherever the gate was started: what a run leaves behind lands there.

cmake_minimum_required(VERSION 3.25)
get_filename_component(ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

if(DEFINED BUILD)
    get_filename_component(BUILD "${BUILD}" ABSOLUTE BASE_DIR "${ROOT}")
    set(BUILD_COMMAND "${CMAKE_COMMAND}" --build "${BUILD}")
else()
    set(BUILD "${ROOT}/build/tsan")
    set(BUILD_COMMAND "${CMAKE_COMMAND}" --build --preset tsan)
endif()

# **A home of the runs' own**: the binaries write under the home - preferences, git's fixtures, the shaders'
# cases - so where the caller gave none (CFFIXED_USER_HOME, which macOS's own directories are read under), the runs get
# one under the build, made fresh, and nothing is left in the person's Library; a caller's own is kept. Linux reads HOME,
# which the gate leaves as it is: a person's, there.
if("$ENV{CFFIXED_USER_HOME}" STREQUAL "")
    set(HOME_DIRECTORY "${BUILD}/tsan-home")
    file(REMOVE_RECURSE "${HOME_DIRECTORY}")
    file(MAKE_DIRECTORY "${HOME_DIRECTORY}")
    set(ENV{CFFIXED_USER_HOME} "${HOME_DIRECTORY}")
    message(STATUS "tsan check: the runs' home is ${HOME_DIRECTORY} - CFFIXED_USER_HOME was not set")
else()
    message(STATUS "tsan check: the runs' home is the caller's, $ENV{CFFIXED_USER_HOME}")
endif()

# 1. every binary, current
if(PROBE_ONLY)
    set(TARGETS pyco-tsan-probe)
else()
    set(TARGETS pyco-tsan-probe pyco-base-tests pyco-git-tests)
endif()
execute_process(
    COMMAND ${BUILD_COMMAND} --target ${TARGETS}
    WORKING_DIRECTORY "${ROOT}"
    RESULT_VARIABLE BUILT)
if(NOT BUILT EQUAL 0)
    message(FATAL_ERROR "tsan check: the build failed - configure the preset first (cmake --preset tsan), or point BUILD at a build with PYCO_THREAD_SANITIZER on")
endif()

# Where the binaries run: fresh, inside the build.
set(RUN_DIRECTORY "${BUILD}/tsan-run")
file(REMOVE_RECURSE "${RUN_DIRECTORY}")
file(MAKE_DIRECTORY "${RUN_DIRECTORY}")

# 2. the canary: it must be seen, in both shapes. Under its own options (probe.cpp's
# __tsan_default_options), so whatever TSAN_OPTIONS the caller's shell carries cannot change the verdict.
set(ENV{TSAN_OPTIONS} "")
execute_process(
    COMMAND "${BUILD}/bin/pyco-tsan-probe"
    WORKING_DIRECTORY "${RUN_DIRECTORY}"
    RESULT_VARIABLE PROBE_EXIT
    OUTPUT_VARIABLE PROBE_OUTPUT
    ERROR_VARIABLE PROBE_OUTPUT)
file(WRITE "${BUILD}/tsan-probe.txt" "${PROBE_OUTPUT}")
string(REGEX MATCHALL "WARNING: ThreadSanitizer: data race" PROBE_REPORTS "${PROBE_OUTPUT}")
string(REGEX MATCHALL "Location is stack of" PROBE_STACK "${PROBE_OUTPUT}")
string(REGEX MATCHALL "Location is global '_global_handover'" PROBE_GLOBAL "${PROBE_OUTPUT}")
list(LENGTH PROBE_REPORTS PROBE_REPORT_COUNT)
list(LENGTH PROBE_STACK PROBE_STACK_COUNT)
list(LENGTH PROBE_GLOBAL PROBE_GLOBAL_COUNT)
set(UNSEEN "")
if(PROBE_STACK_COUNT EQUAL 0)
    list(APPEND UNSEEN "the stack shape (a struct its owner reads by name while a thread writes it: pyco base's job and wait-group shape)")
endif()
if(PROBE_GLOBAL_COUNT EQUAL 0)
    list(APPEND UNSEEN "the global shape")
endif()
if(UNSEEN OR NOT PROBE_EXIT EQUAL 66)
    if(UNSEEN)
        list(JOIN UNSEEN " and " UNSEEN_TEXT)
    else()
        set(UNSEEN_TEXT "nothing - both shapes were reported, but the exit code is not the sanitizer's")
    endif()
    message(FATAL_ERROR "tsan check: the sanitizer is not seeing what it must. Unreported: ${UNSEEN_TEXT}. The probe exited "
                        "${PROBE_EXIT} (66 expected) with ${PROBE_REPORT_COUNT} report(s). No suite's silence means anything "
                        "until this passes; the probe's output is in ${BUILD}/tsan-probe.txt")
endif()
message(STATUS "tsan check: the probe was seen - both shapes reported (${PROBE_REPORT_COUNT} report(s)), exit 66")
if(PROBE_ONLY)
    message(STATUS "tsan check: the canary alone (PROBE_ONLY) - no suite was run, so this is no verdict on one")
    return()
endif()

# 3 and 4. each suite: silent, and passing
set(ENV{TSAN_OPTIONS} "abort_on_error=0") # a report goes on to the next instead of aborting, which macOS shows as a crash dialog
function(pyco_tsan_suite BINARY OUTPUT_NAME) # the suite's own arguments after these two
    execute_process(
        COMMAND "${BUILD}/bin/${BINARY}" ${ARGN}
        WORKING_DIRECTORY "${RUN_DIRECTORY}"
        RESULT_VARIABLE SUITE_EXIT
        OUTPUT_VARIABLE SUITE_OUTPUT
        ERROR_VARIABLE SUITE_OUTPUT)
    file(WRITE "${BUILD}/${OUTPUT_NAME}" "${SUITE_OUTPUT}")
    string(REGEX MATCHALL "WARNING: ThreadSanitizer" SUITE_REPORTS "${SUITE_OUTPUT}")
    list(LENGTH SUITE_REPORTS SUITE_REPORT_COUNT)
    string(REGEX MATCH "${BINARY}: [0-9]+ check\\(s\\), [0-9]+ failure\\(s\\)" SUITE_TALLY "${SUITE_OUTPUT}")
    if(NOT SUITE_EXIT EQUAL 0 OR NOT SUITE_REPORT_COUNT EQUAL 0)
        message(FATAL_ERROR "tsan check: ${BINARY} exited ${SUITE_EXIT} with ${SUITE_REPORT_COUNT} report(s) (${SUITE_TALLY}); "
                            "its output is in ${BUILD}/${OUTPUT_NAME}")
    endif()
    string(REGEX MATCHALL "${BINARY}: count [^\n]+" SUITE_COUNTS "${SUITE_OUTPUT}")
    list(LENGTH SUITE_COUNTS SUITE_COUNT_LINES)
    if(SUITE_COUNT_LINES GREATER 0)
        message(STATUS "tsan check: ${SUITE_TALLY}, 0 reports; ${SUITE_COUNT_LINES} case count(s) in ${BUILD}/${OUTPUT_NAME}")
    else()
        message(STATUS "tsan check: ${SUITE_TALLY}, 0 reports")
    endif()
endfunction()
pyco_tsan_suite(pyco-base-tests tsan-core-tests.txt --counts)
pyco_tsan_suite(pyco-git-tests tsan-git-tests.txt) # it prints no case counts: its total alone
