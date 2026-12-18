# long_fuzz.cmake - the drag, drop and window fuzzes run long, the one way, from the source root:
#
#   cmake -DFRESH_FROM=<seed> -DOUT=<dir> -P tests/core/long_fuzz.cmake   a feature's run
#   cmake -DSTEP=ON -DOUT=<dir> -P tests/core/long_fuzz.cmake             a step's run
#
#   -DFRESH_FROM=<seed>  the first of the sixty fresh seeds: the one after the last spent, which the last such commit's message names
#   -DSTEP=ON            a step: no fresh seeds, and FRESH_FROM left out - the short seed is the suite's own 14
#   -DOUT=<dir>          where each run's log and summary.txt go
#   -DBUILD=<dir>        another build (default: the release preset; configure it once: cmake --preset release)
#   -DGUARD=<seconds>    each run's limit of time, the binary's own watchdog (default 900)
#   -DFOOTPRINT_LIMIT=<MiB>  each run's limit of memory, its peak footprint (default 256): past it the run stops
#
# **Each run's memory is bounded**: every frame driven rewinds its scratch as application's loop does, so a
# run's footprint stays at tens of MiB whatever its frames, and one that passes FOOTPRINT_LIMIT is a frame's scratch
# kept again - before the rewinds, a standing seed held 7 GB and the machine swapped beside it.
#
# **When each is due**: **a feature's run**, its sixty fresh seeds,
# once a feature is finished, and after any change to ui/input.cpp, ui/drag.cpp, application/drag.cpp or
# application/events.cpp; **a step's run** after a step that touches only a component in the drag fuzz's scene, about
# five minutes. A step that touches neither runs none. Six long runs once cost about five hours and found no
# defect of the library's, only two of the fuzz's own model.
#
#  1. builds pyco-base-case, so the verdict is about the tree and not a stale binary - a long
#     run once made on one missed a defect of its model;
#  2. a short seed: FRESH_FROM - a step's, 14 - at 30000 frames with the three fuzzes, so a broken model costs a minute
#     and not an hour - a first long run once went on for half an hour on one;
#  3. the six standing seeds, the three fuzzes at 300000 frames;
#  4. a feature's run alone: the sixty fresh seeds from FRESH_FROM, the drag fuzz and the window fuzz at 300000 frames.
#
# One run at a time. Each run goes under
# lldb with pyco-base-case's own limit, the first that fails stops everything, and the runs' home is a directory of
# their own - tests/long_run.cmake, which this runner and tests/json/long_fuzz.cmake share, says how and why.

cmake_minimum_required(VERSION 3.25)
get_filename_component(ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

if(STEP)
    if(DEFINED FRESH_FROM)
        message(FATAL_ERROR "long fuzz: a step spends no fresh seeds - leave -DFRESH_FROM out of -DSTEP=ON")
    endif()
    set(SHORT_SEED 14) # the suite's own default: a step names no fresh range
elseif(NOT DEFINED FRESH_FROM OR NOT FRESH_FROM MATCHES "^[0-9]+$")
    message(FATAL_ERROR "long fuzz: name the first fresh seed, -DFRESH_FROM=<seed> - the one after the last spent, which the last such commit's message names - or run a step, -DSTEP=ON")
else()
    set(SHORT_SEED ${FRESH_FROM})
endif()
if(NOT DEFINED FOOTPRINT_LIMIT)
    set(FOOTPRINT_LIMIT 256)
endif()
include("${ROOT}/tests/long_run.cmake") # OUT, GUARD, FOOTPRINT_LIMIT and the debugger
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
    message(FATAL_ERROR "long fuzz: the build failed - configure the preset first (cmake --preset release), or point BUILD at a configured build")
endif()

long_run_prepare()
string(TIMESTAMP BEGAN "%Y-%m-%d %H:%M:%S")
if(STEP)
    file(WRITE "${SUMMARY}" "long fuzz, a step: the short seed ${SHORT_SEED} and the six standing seeds, no fresh ones; began ${BEGAN}\n")
else()
    file(WRITE "${SUMMARY}" "long fuzz from fresh seed ${FRESH_FROM}, began ${BEGAN}\n")
endif()
# _run(<kind> <seed> <frames> <case>...): one run of pyco-base-case under the debugger and its limit, judged; the first
# that fails stops the script
function(_run kind seed frames)
    long_run(${kind} ${seed} "${BUILD}/bin/pyco-base-case" --seed ${seed} --fuzz-frames ${frames} ${ARGN})
endfunction()

# 2. the short seed
_run(short ${SHORT_SEED} 30000 ui_drag_fuzz ui_drop_fuzz ui_window_fuzz)

# 3. the six standing seeds, one after another
foreach(seed 25 77 7 5 31337 2026)
    _run(standing ${seed} 300000 ui_drag_fuzz ui_drop_fuzz ui_window_fuzz)
endforeach()

string(TIMESTAMP ENDED "%Y-%m-%d %H:%M:%S")
if(STEP)
    file(APPEND "${SUMMARY}" "passed, a step: the short seed ${SHORT_SEED} and the six standing seeds, no fresh seed spent; ended ${ENDED}\n")
    long_run_finish()
    message(STATUS "long fuzz: passed, a step - the short seed ${SHORT_SEED} and the six standing seeds, no fresh seed spent. Logs: ${OUT}")
    return()
endif()

# 4. a feature's run alone: the sixty fresh seeds
math(EXPR FRESH_LAST "${FRESH_FROM} + 59")
foreach(seed RANGE ${FRESH_FROM} ${FRESH_LAST})
    _run(fresh ${seed} 300000 ui_drag_fuzz ui_window_fuzz)
endforeach()

math(EXPR FRESH_NEXT "${FRESH_LAST} + 1")
string(TIMESTAMP ENDED "%Y-%m-%d %H:%M:%S")
file(APPEND "${SUMMARY}" "passed: the short seed, the six standing seeds, fresh ${FRESH_FROM}-${FRESH_LAST}; ended ${ENDED}; the next fresh seed is ${FRESH_NEXT}\n")
long_run_finish()
message(STATUS "long fuzz: passed - the short seed, the six standing seeds and fresh ${FRESH_FROM}-${FRESH_LAST}; the next fresh seed is ${FRESH_NEXT}. Logs: ${OUT}")
