# A parent of the suite's own: pyco base built with add_subdirectory, the way every app on it builds it,
# by a project that says nothing for pyco base's sake - no C++ standard, no build type, no OBJCXX. What pyco base
# needs from a parent it says on its own targets; what it leaves in a parent's build is what check.cmake reads:
#   cmake -P tests/subdirectory/check.cmake
# Never added by pyco base's own CMakeLists.txt: it is a project of its own, configured from here.
cmake_minimum_required(VERSION 3.25)
project(pyco-subdirectory-parent LANGUAGES C CXX)

# The parent with Objective-C++ of its own, as an app may enable it: CMake takes a .mm as OBJCXX
# again there, so check.cmake configures it once and reads apple.mm's command for the standard and ARC.
option(PARENT_OBJCXX "Enable Objective-C++ in the parent, as an app with .mm files of its own does" OFF)
if(PARENT_OBJCXX)
    enable_language(OBJCXX)
endif()

add_subdirectory(../.. pyco-base)

# A typical app's flags, exceptions and RTTI left on: pyco base's public headers compile clean under them.
# MSVC's /W4 set joins with the first Windows build, as pyco base's own does.
function(parent_program name)
    add_executable(${name} ${ARGN})
    if(NOT MSVC)
        target_compile_options(${name} PRIVATE -Wall -Wextra -Wshadow -Werror)
    endif()
endfunction()

# pyco base alone, in `all`: what a parent's default build makes of pyco base is this and nothing else.
parent_program(parent_minimal minimal.cpp)
target_link_libraries(parent_minimal PRIVATE pyco-base)

# Every archive, both build-time compilers and every public header, outside `all`: check.cmake builds and runs it.
parent_program(parent_full EXCLUDE_FROM_ALL full.cpp)
target_link_libraries(parent_full PRIVATE pyco-svg pyco-json pyco-git)
if(PYCO_GRAPHICS)
    target_link_libraries(parent_full PRIVATE pyco-shaders)
    pyco_add_shaders(parent_full SHADERS parent.psl)
endif()
pyco_add_icons(parent_full NAME parent ICONS mark.svg)

# The parent's own code under pyco base's address sanitizer, outside `all`: check.cmake's step 4 builds
# it in a directory configured with PYCO_ADDRESS_SANITIZER on and runs each of its shapes. It links pyco base and the
# sanitizers' options as an app's program does, and gives its own list beside pyco base's. On macOS it is linked with
# -dead_strip, as an app's program may be: the options are called by nothing in the program, and the runtime finds them
# at load time among its exports, so a link that strips them leaves the runtime its own empty defaults. dlsym is how the
# probe asks, as the runtime finds them (CMAKE_DL_LIBS where it is not in the C library).
if(PYCO_ADDRESS_SANITIZER)
    parent_program(parent_asan_probe EXCLUDE_FROM_ALL asan_probe.cpp tests/core/wraps.cpp)
    target_link_libraries(parent_asan_probe PRIVATE pyco-base pyco-sanitizer-options ${CMAKE_DL_LIBS})
    pyco_sanitizer_ignore(parent_asan_probe parent_unsigned.ignore)
    if(APPLE)
        target_link_options(parent_asan_probe PRIVATE LINKER:-dead_strip)
    endif()
endif()

# Where pyco base's targets put their files, for check.cmake: its archive under the subdirectory's own binary
# directory, and the opt-in archives and the tools, which `all` must not build.
set(opt_in_targets pyco-svg pyco-json pyco-git pyco-svgc pyco-sheetc)
if(PYCO_GRAPHICS)
    list(APPEND opt_in_targets pyco-shaders pyco-shaderc)
endif()
set(opt_in_files "")
foreach(target ${opt_in_targets})
    string(APPEND opt_in_files " \"$<TARGET_FILE:${target}>\"")
endforeach()
file(GENERATE OUTPUT ${CMAKE_BINARY_DIR}/parent_targets.cmake
    CONTENT "set(PYCO_BASE_FILE \"$<TARGET_FILE:pyco-base>\")\nset(PYCO_BASE_BINARY_DIRECTORY \"${CMAKE_BINARY_DIR}/pyco-base\")\nset(OPT_IN_FILES${opt_in_files})\n")
