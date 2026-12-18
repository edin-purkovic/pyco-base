# long_fuzz.cmake - the JSON fuzz (pyco-json-tests' test_fuzz) run long, the one way, from the source root:
#
#   cmake -DFRESH_FROM=<seed> -DOUT=<dir> -P tests/json/long_fuzz.cmake   a feature's run
#   cmake -DSTEP=ON -DOUT=<dir> -P tests/json/long_fuzz.cmake             a step's run
#
#   -DFRESH_FROM=<seed>  the first of the sixty fresh seeds: the one after the last spent, which the last such commit's message names
#   -DSTEP=ON            a step: no fresh seeds, and FRESH_FROM left out - the short seed is the suite's own 14
#   -DOUT=<dir>          where each run's log and summary.txt go
#   -DBUILD=<dir>        another build (default: the release preset; configure it once: cmake --preset release)
#   -DGUARD=<seconds>    each run's limit, the binary's own watchdog (default 900)
#
# **When each is due**: **a step's run** - about two and a half minutes - after a step that touches
# pyco_base/json/ or core's number text (string_to_float64 / string_to_float32, the round-trip pair); **a feature's
# run**, its sixty fresh seeds, once a feature of the library's is finished.
#
#  1. builds pyco-json-tests, so the verdict is about the tree and not a stale binary;
#  2. a short seed: FRESH_FROM - a step's, 14 - at SHORT_DOCUMENTS documents, so a broken fuzz costs seconds;
#  3. the six standing seeds at LONG_DOCUMENTS documents;
#  4. a feature's run alone: the sixty fresh seeds from FRESH_FROM, at LONG_DOCUMENTS.
#
# Each run is the whole of pyco-json-tests - its cases and the fuzz at that seed and size - under lldb with its own
# limit; the first that fails stops everything; the runs' home is their own (tests/long_run.cmake says how and why).

cmake_minimum_required(VERSION 3.25)
get_filename_component(ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

set(SHORT_DOCUMENTS 50000)    # a few seconds on release
set(LONG_DOCUMENTS 1000000)   # about 25 seconds a seed on release: a step's run about two and a half minutes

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
    COMMAND ${BUILD_COMMAND} --target pyco-json-tests --parallel 4
    WORKING_DIRECTORY "${ROOT}"
    RESULT_VARIABLE BUILT)
if(NOT BUILT EQUAL 0)
    message(FATAL_ERROR "long fuzz: the build failed - configure the preset first (cmake --preset release), or point BUILD at a configured build")
endif()

long_run_prepare()
string(TIMESTAMP BEGAN "%Y-%m-%d %H:%M:%S")
if(STEP)
    file(WRITE "${SUMMARY}" "JSON long fuzz, a step: the short seed ${SHORT_SEED} and the six standing seeds, no fresh ones; began ${BEGAN}\n")
else()
    file(WRITE "${SUMMARY}" "JSON long fuzz from fresh seed ${FRESH_FROM}, began ${BEGAN}\n")
endif()

function(_run kind seed documents)
    long_run(${kind} ${seed} "${BUILD}/bin/pyco-json-tests" --seed ${seed} --fuzz ${documents})
endfunction()

# 2. the short seed
_run(short ${SHORT_SEED} ${SHORT_DOCUMENTS})

# 3. the six standing seeds, one after another
foreach(seed 25 77 7 5 31337 2026)
    _run(standing ${seed} ${LONG_DOCUMENTS})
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
    _run(fresh ${seed} ${LONG_DOCUMENTS})
endforeach()

math(EXPR FRESH_NEXT "${FRESH_LAST} + 1")
string(TIMESTAMP ENDED "%Y-%m-%d %H:%M:%S")
file(APPEND "${SUMMARY}" "passed: the short seed, the six standing seeds, fresh ${FRESH_FROM}-${FRESH_LAST}; ended ${ENDED}; the next fresh seed is ${FRESH_NEXT}\n")
long_run_finish()
message(STATUS "long fuzz: passed - the short seed, the six standing seeds and fresh ${FRESH_FROM}-${FRESH_LAST}; the next fresh seed is ${FRESH_NEXT}. Logs: ${OUT}")
