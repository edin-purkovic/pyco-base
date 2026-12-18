# watch_fuzz.cmake - the watcher's consistency fuzz run long, the one way, from the source root:
#
#   cmake -DFRESH_FROM=<seed> -DOUT=<dir> -P tests/core/watch_fuzz.cmake   a feature's run
#   cmake -DSTEP=ON -DOUT=<dir> -P tests/core/watch_fuzz.cmake             a step's run
#
#   -DFRESH_FROM=<seed>  the first of the sixty fresh seeds: the one after the last spent, which the last such commit's message names
#   -DSTEP=ON            a step: the suite's two short seeds and the six standing ones, no fresh seed spent
#   -DOUT=<dir>          where each run's log and summary.txt go
#   -DBUILD=<dir>        another build (default: the release preset; configure it once: cmake --preset release)
#   -DGUARD=<seconds>    each run's limit of time, the binary's own watchdog (default 900)
#
# **When each is due**: **a feature's run** once a feature of the watcher is finished; **a step's
# run** after a change to src/watcher/, or to the walk's names or links in src/walk.cpp. One heavy run, not alone:
# the fuzz waits by cookies and never by time, so a loaded machine slows it and cannot fail it.
#
#  1. builds pyco-base-case, so the verdict is about the tree and not a stale binary;
#  2. the suite's own short run, seeds 45 and 46 (`filesystem_watch_fuzz` with no flags), so a broken model costs
#     seconds and not an hour;
#  3. the six standing seeds at 400 rounds, each its watch drawn from the seed;
#  4. a feature's run alone: the sixty fresh seeds from FRESH_FROM, 400 rounds each - about 1 h 50 min.
#
# Each run goes under lldb with pyco-base-case's own limit, the first that fails stops everything, and the runs' home is
# a directory of their own (tests/long_run.cmake). A seed that differed has been run once more by the case itself, and
# its log says whether it reproduced: the system's coalescing is not deterministic.

cmake_minimum_required(VERSION 3.25)
get_filename_component(ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

if(STEP)
    if(DEFINED FRESH_FROM)
        message(FATAL_ERROR "watch fuzz: a step spends no fresh seeds - leave -DFRESH_FROM out of -DSTEP=ON")
    endif()
elseif(NOT DEFINED FRESH_FROM OR NOT FRESH_FROM MATCHES "^[0-9]+$")
    message(FATAL_ERROR "watch fuzz: name the first fresh seed, -DFRESH_FROM=<seed> - the one after the last spent, which the last such commit's message names - or run a step, -DSTEP=ON")
endif()
include("${ROOT}/tests/long_run.cmake") # OUT, GUARD and the debugger
if(DEFINED BUILD)
    get_filename_component(BUILD "${BUILD}" ABSOLUTE BASE_DIR "${ROOT}")
    set(BUILD_COMMAND "${CMAKE_COMMAND}" --build "${BUILD}")
else()
    set(BUILD "${ROOT}/build/release")
    set(BUILD_COMMAND "${CMAKE_COMMAND}" --build --preset release)
endif()
# 1. the binary, current
execute_process(
    COMMAND ${BUILD_COMMAND} --target pyco-base-case --parallel 4
    WORKING_DIRECTORY "${ROOT}"
    RESULT_VARIABLE BUILT)
if(NOT BUILT EQUAL 0)
    message(FATAL_ERROR "watch fuzz: the build failed - configure the preset first (cmake --preset release), or point BUILD at a configured build")
endif()

long_run_prepare()
string(TIMESTAMP BEGAN "%Y-%m-%d %H:%M:%S")
if(STEP)
    file(WRITE "${SUMMARY}" "watch fuzz, a step: the short seeds and the six standing seeds, no fresh ones; began ${BEGAN}\n")
else()
    file(WRITE "${SUMMARY}" "watch fuzz from fresh seed ${FRESH_FROM}, began ${BEGAN}\n")
endif()

# 2. the suite's short run: its two seeds, as the suite runs them
long_run(short 45 "${BUILD}/bin/pyco-base-case" filesystem_watch_fuzz)

# 3. the six standing seeds, one after another
foreach(seed 7 13 21 42 99 2026)
    long_run(standing ${seed} "${BUILD}/bin/pyco-base-case" --seed ${seed} --watch-rounds 400 filesystem_watch_fuzz)
endforeach()

string(TIMESTAMP ENDED "%Y-%m-%d %H:%M:%S")
if(STEP)
    file(APPEND "${SUMMARY}" "passed, a step: the short seeds and the six standing seeds, no fresh seed spent; ended ${ENDED}\n")
    long_run_finish()
    message(STATUS "watch fuzz: passed, a step - the short seeds and the six standing seeds, no fresh seed spent. Logs: ${OUT}")
    return()
endif()

# 4. a feature's run: the sixty fresh seeds
math(EXPR FRESH_LAST "${FRESH_FROM} + 59")
foreach(seed RANGE ${FRESH_FROM} ${FRESH_LAST})
    long_run(fresh ${seed} "${BUILD}/bin/pyco-base-case" --seed ${seed} --watch-rounds 400 filesystem_watch_fuzz)
endforeach()

math(EXPR FRESH_NEXT "${FRESH_LAST} + 1")
string(TIMESTAMP ENDED "%Y-%m-%d %H:%M:%S")
file(APPEND "${SUMMARY}" "passed: the short seeds, the six standing seeds, fresh ${FRESH_FROM}-${FRESH_LAST}; ended ${ENDED}; the next fresh seed is ${FRESH_NEXT}\n")
long_run_finish()
message(STATUS "watch fuzz: passed - the short seeds, the six standing seeds and fresh ${FRESH_FROM}-${FRESH_LAST}; the next fresh seed is ${FRESH_NEXT}. Logs: ${OUT}")
