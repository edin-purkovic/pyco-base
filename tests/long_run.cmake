# long_run.cmake - what the long fuzzes share: tests/core/long_fuzz.cmake (the drag, drop and window fuzzes) and
# tests/json/long_fuzz.cmake (the JSON fuzz). Each runner keeps its own seeds, its own build target and its own
# summary's words; this is the rest, once:
#
#   the arguments both take   -DOUT=<dir> (required), where each run's log and summary.txt go;
#                             -DGUARD=<seconds> (default 900), each run's limit, the binary's own watchdog
#   the debugger              every run goes under lldb with no stdin, so a crash is every thread's backtrace in its
#                             log and not a dialog on the screen
#   long_run_prepare()        a macro, after the runner's build: OUT made, SUMMARY named, and a home of the runs' own
#                             (CFFIXED_USER_HOME), so nothing is left in the user's Library
#   long_run(<kind> <seed> <binary> <argument>...)
#                             one run, judged: the binary under lldb with --time-limit GUARD and the arguments
#   long_run_finish()         the home taken away
#
# **A run's limit is the binary's own**: past GUARD seconds its watchdog (tests/watchdog.h) traps - which is for a run
# under the debugger alone - so a hang is stopped where it hangs, every thread's backtrace goes into the log, and lldb
# ends the binary and reaps it. Sixty seconds later a last resort, for lldb itself hung, ends the whole tree - lldb,
# debugserver and the binary - by parentage, never by a name, so a debugserver of anyone else's (the editor's) is never
# touched; a binary ended that way is left unreaped, a traced process whose tracer was ended first.
#
# **The first run that fails stops everything**: a failure in its tally, a FAIL line, its watchdog, a stop reason, the
# last resort, no tally, an exit that is not 0, no line of its peak memory, or a footprint past the runner's
# FOOTPRINT_LIMIT. Its seed, its log and its FAIL lines are printed and the script exits nonzero, the home taken away
# first. A run that passes writes its tally and its peak memory (tests/peak_memory.h) into the summary, so a
# run beside others can be asked what it took.
#
# Included after the runner has set ROOT, and read its own arguments.

if(NOT DEFINED OUT OR OUT STREQUAL "")
    message(FATAL_ERROR "long fuzz: name a directory for the logs, -DOUT=<dir>")
endif()
get_filename_component(OUT "${OUT}" ABSOLUTE BASE_DIR "${ROOT}")
if(NOT DEFINED GUARD)
    set(GUARD 900)
elseif(NOT GUARD MATCHES "^[0-9]+$" OR GUARD EQUAL 0)
    message(FATAL_ERROR "long fuzz: -DGUARD=<seconds> is each run's limit, a whole number above 0")
endif()
math(EXPR LAST_RESORT "${GUARD} + 60") # lldb itself hung: the whole tree, from outside
# FOOTPRINT_LIMIT (MiB), when a runner sets it: a run whose peak footprint passed it stops the script
if(DEFINED FOOTPRINT_LIMIT AND (NOT FOOTPRINT_LIMIT MATCHES "^[0-9]+$" OR FOOTPRINT_LIMIT EQUAL 0))
    message(FATAL_ERROR "long fuzz: -DFOOTPRINT_LIMIT=<MiB> is each run's limit of memory, a whole number above 0")
endif()
find_program(LLDB lldb)
if(NOT LLDB)
    message(FATAL_ERROR "long fuzz: lldb is not found - every run goes under the debugger, so a crash is a backtrace in its log and not a dialog on the screen")
endif()

macro(long_run_prepare)
    file(MAKE_DIRECTORY "${OUT}")
    set(SUMMARY "${OUT}/summary.txt")
    set(TEMPORARY "$ENV{TMPDIR}")
    if(TEMPORARY STREQUAL "")
        set(TEMPORARY "/tmp")
    endif()
    string(REGEX REPLACE "/+$" "" TEMPORARY "${TEMPORARY}")
    string(RANDOM LENGTH 12 ALPHABET "0123456789abcdef" HOME_NAME)
    set(HOME_DIRECTORY "${TEMPORARY}/pyco-long-fuzz-${HOME_NAME}")
    file(MAKE_DIRECTORY "${HOME_DIRECTORY}")
    set(ENV{CFFIXED_USER_HOME} "${HOME_DIRECTORY}")
endmacro()

# long_run(<kind> <seed> <binary> <argument>...): one run under the debugger and its limit, judged by the binary's
# tally ("<its name>: N check(s), M failure(s)") and its line of peak memory; the first that fails stops the script
function(long_run kind seed binary)
    get_filename_component(binary_name "${binary}" NAME)
    set(log "${OUT}/${kind}_${seed}.log")
    string(TIMESTAMP began "%H:%M:%S")
    execute_process(
        COMMAND "${LLDB}" --batch -o run -k "thread backtrace all" -k kill -k quit -- "${binary}" --time-limit ${GUARD} ${ARGN}
        INPUT_FILE /dev/null
        OUTPUT_FILE "${log}"
        ERROR_FILE "${log}"
        TIMEOUT ${LAST_RESORT}
        RESULT_VARIABLE result)
    string(TIMESTAMP ended "%H:%M:%S")
    file(READ "${log}" output)
    string(REGEX MATCH "${binary_name}: [0-9]+ check\\(s\\), ([0-9]+) failure\\(s\\)" tally "${output}")
    set(failure_count "${CMAKE_MATCH_1}")
    string(REGEX MATCH "${binary_name}: peak memory: ([^\n]*)" peak "${output}") # tests/peak_memory.h
    set(peak "${CMAKE_MATCH_1}")
    string(REGEX MATCH "footprint ([0-9]+) bytes" footprint "${peak}")
    set(footprint_bytes "${CMAKE_MATCH_1}")
    string(REGEX MATCHALL "(^|\n)FAIL [^\n]*" failures "${output}")
    string(REGEX MATCH "Process [0-9]+ exited with status = ([0-9]+)" exited "${output}")
    set(exit_status "${CMAKE_MATCH_1}")
    set(why "")
    if(result MATCHES "timeout")
        set(why "lldb outlived the last resort of ${LAST_RESORT} s, and the whole tree was ended")
    elseif(output MATCHES "WATCHDOG: past its time limit")
        set(why "it passed its limit of ${GUARD} s - every thread's backtrace is in the log")
    elseif(output MATCHES "stop reason")
        set(why "it stopped - every thread's backtrace is in the log")
    elseif(tally STREQUAL "")
        set(why "it printed no tally")
    elseif(NOT failure_count EQUAL 0 OR failures)
        set(why "${tally}")
    elseif(exited STREQUAL "" OR NOT exit_status EQUAL 0)
        set(why "it exited with status '${exit_status}'")
    elseif(peak STREQUAL "")
        set(why "it printed no peak memory - an older binary, or one whose line was lost")
    elseif(DEFINED FOOTPRINT_LIMIT AND NOT footprint_bytes STREQUAL "")
        math(EXPR footprint_mebibytes "${footprint_bytes} / 1048576")
        if(footprint_mebibytes GREATER FOOTPRINT_LIMIT)
            set(why "its footprint, ${footprint_mebibytes} MiB, passed the limit of ${FOOTPRINT_LIMIT} MiB - a frame's scratch kept, or memory held across frames")
        endif()
    endif()
    if(NOT why STREQUAL "")
        file(APPEND "${SUMMARY}" "${kind} ${seed}: STOPPED, ${why} (${began}-${ended})\n")
        file(REMOVE_RECURSE "${HOME_DIRECTORY}")
        set(report "long fuzz: STOPPED at ${kind} seed ${seed}: ${why}\n  log: ${log}")
        foreach(failure IN LISTS failures)
            string(STRIP "${failure}" failure)
            string(APPEND report "\n  ${failure}")
        endforeach()
        message(FATAL_ERROR "${report}")
    endif()
    # a runner's limit on a platform whose line says no footprint (Linux) is said not applied, not left to read as held
    set(unbounded "")
    if(DEFINED FOOTPRINT_LIMIT AND footprint_bytes STREQUAL "")
        set(unbounded "; its footprint is not known here: FOOTPRINT_LIMIT not applied")
    endif()
    file(APPEND "${SUMMARY}" "${kind} ${seed}: ${tally}; peak ${peak}${unbounded} (${began}-${ended})\n")
    message(STATUS "long fuzz: ${kind} ${seed}: ${tally}; peak ${peak}${unbounded} (${began}-${ended})")
endfunction()

function(long_run_finish)
    file(REMOVE_RECURSE "${HOME_DIRECTORY}")
endfunction()
