# ignore_fuzz.cmake - ignore rules against git itself, run long, from the source root:
#
#   cmake -DFROM=<seed> -DSEEDS=<count> -DOUT=<dir> -P tests/git/ignore_fuzz.cmake
#
#   -DFROM=<seed>     the first fresh seed: the one after the last spent, which the last such run's summary names
#   -DSEEDS=<count>   how many (default 2000), asked in chunks of 100
#   -DOUT=<dir>       where each chunk's log and summary.txt go
#   -DBUILD=<dir>     another build (default: the debug preset's)
#
# pyco-git-tests runs seeds 1-20 at both folds in every suite run; this is the rest. Each seed is a rule file of six to
# thirty lines from the grammar in tests/git/run_tests.cpp and 300 paths, asked of `git check-ignore` under the suite's
# isolation and the C locale, at both core.ignoreCase values, and of filesystem::parse and match.
#
#  1. builds pyco-git-tests, so the verdict is about the tree and not a stale binary;
#  2. the chunks, one after another - git is a process a query batch, and one chunk at a time is one heavy run;
#  3. **the first chunk with a difference stops it**, printing the seed and its rule file's
#     bytes, escaped, into the chunk's log - and summary.txt names the next fresh seed either way.
#
# A heavy run: one at a time with every other. Needs a git of at
# least 2.36 on PATH, as the suite does.

cmake_minimum_required(VERSION 3.25)
get_filename_component(ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
if(NOT DEFINED FROM OR NOT DEFINED OUT)
    message(FATAL_ERROR "ignore fuzz: -DFROM=<first fresh seed> and -DOUT=<dir> are required")
endif()
if(NOT DEFINED SEEDS)
    set(SEEDS 2000)
endif()
if(DEFINED BUILD)
    get_filename_component(BUILD "${BUILD}" ABSOLUTE BASE_DIR "${ROOT}")
    set(BUILD_COMMAND "${CMAKE_COMMAND}" --build "${BUILD}" --target pyco-git-tests)
else()
    set(BUILD "${ROOT}/build/debug")
    set(BUILD_COMMAND "${CMAKE_COMMAND}" --build --preset debug --target pyco-git-tests)
endif()
file(MAKE_DIRECTORY "${OUT}")

# 1. the binary, current
execute_process(COMMAND ${BUILD_COMMAND} WORKING_DIRECTORY "${ROOT}" RESULT_VARIABLE built)
if(NOT built EQUAL 0)
    message(FATAL_ERROR "ignore fuzz: the build failed - configure the preset first, or point BUILD at a configured build")
endif()

# 2. the chunks
math(EXPR last "${FROM} + ${SEEDS} - 1")
set(next ${FROM})
set(verdict "every seed equal to git")
while(next LESS_EQUAL last)
    math(EXPR remaining "${last} - ${next} + 1")
    set(count 100)
    if(remaining LESS count)
        set(count ${remaining})
    endif()
    math(EXPR chunk_last "${next} + ${count} - 1")
    execute_process(
        COMMAND "${BUILD}/bin/pyco-git-tests" --ignore-seeds ${next} ${count}
        RESULT_VARIABLE exit_code
        OUTPUT_VARIABLE output
        ERROR_VARIABLE output)
    file(WRITE "${OUT}/seeds-${next}-${chunk_last}.txt" "${output}")
    if(NOT exit_code EQUAL 0)
        string(REGEX MATCH "ignore oracle seed [0-9]+[^\n]*" first_difference "${output}")
        set(verdict "a difference in seeds ${next}..${chunk_last}: ${first_difference} - ${OUT}/seeds-${next}-${chunk_last}.txt")
        math(EXPR next "${chunk_last} + 1")
        break()
    endif()
    message(STATUS "ignore fuzz: seeds ${next}..${chunk_last} equal to git")
    math(EXPR next "${chunk_last} + 1")
endwhile()

# 3. the summary
file(WRITE "${OUT}/summary.txt" "ignore fuzz from ${FROM}: ${verdict}\nnext fresh seed: ${next}\n")
if(verdict MATCHES "^a difference")
    message(FATAL_ERROR "ignore fuzz: ${verdict}; next fresh seed ${next}")
endif()
message(STATUS "ignore fuzz: ${verdict}, seeds ${FROM}..${last}; next fresh seed ${next}")
