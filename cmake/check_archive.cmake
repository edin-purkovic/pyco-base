# check_archive.cmake - an archive of pyco base's holds no two members of one name.
#
# cmake/archive.cmake says why that matters: a member name that means two objects is one whose debug
# information dsymutil and the debugger cannot find, and nothing else ever says so - the linker is
# content, every test passes, and only a breakpoint that never stops shows it. Run after every build
# of the archive (a POST_BUILD step in CMakeLists.txt), so an archive rule that stopped being in
# effect, or two objects that flatten to one name, fail the build where they happen.
#
#   cmake -DAR=<ar> -DARCHIVE=<archive> -P cmake/check_archive.cmake

cmake_minimum_required(VERSION 3.25)

if(NOT DEFINED AR OR NOT DEFINED ARCHIVE)
    message(FATAL_ERROR "check_archive.cmake: AR and ARCHIVE are required")
endif()

execute_process(
    COMMAND "${AR}" -t "${ARCHIVE}"
    OUTPUT_VARIABLE LISTING
    ERROR_VARIABLE AR_ERROR
    RESULT_VARIABLE AR_RESULT
    OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT AR_RESULT EQUAL 0)
    message(FATAL_ERROR "check_archive.cmake: ${AR} -t ${ARCHIVE} failed: ${AR_ERROR}")
endif()

string(REPLACE "\n" ";" MEMBERS "${LISTING}")
list(FILTER MEMBERS EXCLUDE REGEX "^__\\.SYMDEF") # ranlib's symbol table, which is no object
list(SORT MEMBERS)
set(TWICE "")
set(PREVIOUS "")
foreach(member IN LISTS MEMBERS)
    if(member STREQUAL PREVIOUS)
        list(APPEND TWICE "${member}")
    endif()
    set(PREVIOUS "${member}")
endforeach()
list(REMOVE_DUPLICATES TWICE)
if(TWICE)
    list(LENGTH TWICE TWICE_COUNT)
    list(JOIN TWICE ", " TWICE_TEXT)
    message(FATAL_ERROR "check_archive.cmake: ${ARCHIVE} holds ${TWICE_COUNT} member name(s) more than once - ${TWICE_TEXT}. "
                        "The debugger and dsymutil find an object's debug information by that name, so one of each is lost; "
                        "the archive rule (cmake/archive.cmake) is not in effect, or two objects flatten to one name.")
endif()
