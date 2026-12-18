# archive.cmake - pyco base's static archive rule: every member under a name of its own.
#
# `ar` names a member by its object's file name alone, so two sources with one name in two
# directories - components/buttons.cpp and game/buttons.cpp, three input.cpp, and SDL3's and
# SDL_mixer's SDL_mixer.c folded in beside them - become two members of one name. The linker does not
# mind; everything that finds an object's debug information through "libpyco-base.a(buttons.cpp.o)"
# does, because that name now means two objects. dsymutil kept one of each and dropped the other, so
# a dist build's .dSYM held no line for half of every same-named pair, and in a debug build the
# debugger could not stop in one file of each pair at all - "no locations" for a breakpoint in
# document/document.cpp.
#
# In this tree the directory is the namespace, so the sources keep their names and the archive is
# what changes: each object is hard-linked under a name made of its target and its path inside it,
# unique by construction, and `ar` is run over those links. A hard link keeps the object's timestamp,
# which dsymutil matches a member by as well as its name. The rule is pyco base's
# CMAKE_<LANG>_ARCHIVE_CREATE and _APPEND (CMakeLists.txt), so it is the same for one batch of objects
# or several, and cmake/check_archive.cmake refuses an archive in which any name appears twice.
#
#   cmake -DMODE=create|append -DAR=<ar> -DARCHIVE=<archive> -P cmake/archive.cmake -- <flags...> -- <objects...>
#
# The flags and the objects arrive after two `--`, which is how a script is handed arguments CMake
# must not parse: first the target's STATIC_LIBRARY_OPTIONS (the rule's <LINK_FLAGS>, often none, so
# "-- --"), then the objects, relative to the directory the rule runs in. **The flags go where `ar`
# reads options, ahead of the operation** - CMake's own rule puts <LINK_FLAGS> after the archive's
# name, where `ar` takes them for member files ("ar: -v: No such file or directory"), so an archiver
# flag reaches `ar` here as the flag it was meant to be. The operation is spelled `-q -c` for that
# reason: BSD and GNU `ar` both read dashed options in front of it.

cmake_minimum_required(VERSION 3.25)

if(NOT DEFINED MODE OR NOT DEFINED AR OR NOT DEFINED ARCHIVE)
    message(FATAL_ERROR "archive.cmake: MODE, AR and ARCHIVE are required")
endif()
if(NOT MODE STREQUAL "create" AND NOT MODE STREQUAL "append")
    message(FATAL_ERROR "archive.cmake: MODE is create or append, not '${MODE}'")
endif()

# The flags between the two `--`, the objects after the second.
set(FLAGS "")
set(OBJECTS "")
set(SEPARATORS 0)
math(EXPR LAST_ARGUMENT "${CMAKE_ARGC} - 1")
foreach(argument_index RANGE 1 ${LAST_ARGUMENT})
    set(ARGUMENT "${CMAKE_ARGV${argument_index}}")
    if(SEPARATORS LESS 2 AND ARGUMENT STREQUAL "--")
        math(EXPR SEPARATORS "${SEPARATORS} + 1")
    elseif(SEPARATORS EQUAL 1)
        list(APPEND FLAGS "${ARGUMENT}")
    elseif(SEPARATORS EQUAL 2)
        list(APPEND OBJECTS "${ARGUMENT}")
    endif()
endforeach()
if(NOT SEPARATORS EQUAL 2)
    message(FATAL_ERROR "archive.cmake: expected -- <flags> -- <objects>, the rule's two separators")
endif()
if(NOT OBJECTS)
    message(FATAL_ERROR "archive.cmake: no objects to archive into ${ARCHIVE}")
endif()

# A member's name: its target and its path inside the target's object directory, the separators
# flattened - "CMakeFiles/pyco-base.dir/pyco_base/src/ui/input.cpp.o" is "pyco-base_pyco_base_src_ui_input.cpp.o"
# and SDL3's "src/audio/SDL_mixer.c.o" is "SDL3-static_src_audio_SDL_mixer.c.o". An object outside any
# target's directory keeps its whole relative path, flattened the same way.
function(_member_name object out)
    string(REPLACE "\\" "/" path "${object}")
    if(path MATCHES "CMakeFiles/([^/]+)\\.dir/(.+)$")
        set(path "${CMAKE_MATCH_1}/${CMAKE_MATCH_2}")
    endif()
    string(REGEX REPLACE "^(\\./)+" "" path "${path}")
    string(REPLACE "../" "" path "${path}")
    string(REPLACE "/" "_" path "${path}")
    set(${out} "${path}" PARENT_SCOPE)
endfunction()

# The links, in a staging directory of this run's own beside the archive: made afresh, used, and
# removed, so no run sees another's names.
get_filename_component(ARCHIVE_PATH "${ARCHIVE}" ABSOLUTE)
set(STAGING "${ARCHIVE_PATH}.members")
file(REMOVE_RECURSE "${STAGING}")
file(MAKE_DIRECTORY "${STAGING}")
set(MEMBERS "")
foreach(object IN LISTS OBJECTS)
    get_filename_component(OBJECT_PATH "${object}" ABSOLUTE)
    _member_name("${object}" MEMBER)
    if(EXISTS "${STAGING}/${MEMBER}")
        message(FATAL_ERROR "archive.cmake: two objects flatten to one member name, ${MEMBER} - rename one of the sources")
    endif()
    file(CREATE_LINK "${OBJECT_PATH}" "${STAGING}/${MEMBER}" COPY_ON_ERROR)
    list(APPEND MEMBERS "${MEMBER}")
endforeach()

if(MODE STREQUAL "create")
    set(AR_FLAGS -q -c)
else()
    set(AR_FLAGS -q)
endif()
execute_process(
    COMMAND "${AR}" ${FLAGS} ${AR_FLAGS} "${ARCHIVE_PATH}" ${MEMBERS}
    WORKING_DIRECTORY "${STAGING}"
    RESULT_VARIABLE AR_RESULT
    ERROR_VARIABLE AR_ERROR)
file(REMOVE_RECURSE "${STAGING}")
if(NOT AR_RESULT EQUAL 0)
    message(FATAL_ERROR "archive.cmake: ${AR} ${FLAGS} ${AR_FLAGS} ${ARCHIVE_PATH} failed: ${AR_ERROR}")
endif()
