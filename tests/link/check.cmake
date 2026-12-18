# check.cmake - the link check (tests/link/run_tests.cpp says why it exists).
#
# Reads the symbol table of a binary that uses the ui core and a broad spread of the component
# library, and fails if the code editor, the data grid, the diagram or JSON is in it. Each is reachable
# only from an app that asks for it by name, and that is what lets a game, a sheets tool, a code
# editor and a schematic each carry only what it draws with no configuration switch anywhere. One call from the
# always-linked core would end that silently, so this is what makes it enforced rather than lucky.
#
#   cmake -DBINARY=<path> -DNM=<nm> -P tests/link/check.cmake
#
# A marker is an identifier a component's public entry points carry, which survives into the
# mangled name. Two rules decide the list, and the second was learned by getting it wrong.
#
# **Specific enough not to match data.** `theme_t::grid` is a struct of colors every app has, so
# "grid" alone matches everywhere and the check would never pass.
#
# **One per translation unit, or near enough.** Each .cpp of a component is a separate member of
# the archive and the linker pulls them one at a time: something reaching only `grid_axis_at` pulls
# `grid/axis.cpp` and not `grid/view.cpp`, so a list naming only the entry point would miss it. The
# markers below spread across the components' files, and each was checked to appear in a binary
# that uses that component and in none that does not (`examples/ui`, `examples/files` and this
# subject clean; `workbook` and `code_editor` positive for their own. The diagram's three:
# `examples/ui`, `examples/files` and this subject clean; `node_graph`, `schematic` and `flowchart`
# positive for each. JSON's `4pyco4json`: this subject clean; `pyco-json-tests` positive, 76
# symbols. git's `4pyco3git`: this subject clean; `pyco-git-tests` positive, 43 symbols).

if(NOT DEFINED BINARY OR NOT DEFINED NM)
    message(FATAL_ERROR "check.cmake: BINARY and NM are required")
endif()

set(FORBIDDEN
    # the data grid: view, axis, selection, the hit test, editing, the clipboard
    "grid_view" "grid_axis" "grid_select" "grid_hit" "grid_begin_edit" "grid_range_to_text"
    # the code editor: the view, the document layer, anchors, the minimap, its commands
    "code_editor" "code_document" "code_anchor" "code_minimap" "run_code_command"
    # the diagram: the headless value, router and separation in `pyco::diagram`, as the
    # namespace mangles (`N4pyco7diagram`); and the view, whose every file holds `_diagram_` helpers,
    # by those and by its entry points
    "7diagram" "_diagram_" "begin_diagram"
    # JSON, every symbol of `pyco::json` as the namespace mangles (`N4pyco4json`). It is
    # its own archive, which links pyco base and never the other way round, so a call from the core
    # already fails to link; this catches its sources moved into the core's archive
    "4pyco4json"
    # git, every symbol of `pyco::git` as the namespace mangles (`N4pyco3git`): its own archive, as
    # JSON's is
    "4pyco3git")

execute_process(
    COMMAND "${NM}" -U "${BINARY}"
    OUTPUT_VARIABLE SYMBOLS
    ERROR_VARIABLE NM_ERROR
    RESULT_VARIABLE NM_RESULT
    OUTPUT_STRIP_TRAILING_WHITESPACE)

if(NOT NM_RESULT EQUAL 0)
    # Never a silent pass: a check that could not run has to say so, or it reads as one that ran.
    message(FATAL_ERROR "link check: could not read the symbols of ${BINARY}\n${NM_ERROR}")
endif()

set(FOUND "")
foreach(name IN LISTS FORBIDDEN)
    string(REGEX MATCHALL "[^\n]*${name}[^\n]*" hits "${SYMBOLS}")
    if(hits)
        list(LENGTH hits count)
        list(GET hits 0 example)
        string(STRIP "${example}" example)
        list(APPEND FOUND "    ${name} - ${count} symbol(s), e.g. ${example}")
    endif()
endforeach()

if(FOUND)
    string(REPLACE ";" "\n" report "${FOUND}")
    message(FATAL_ERROR
        "\n"
        "  link check FAILED\n"
        "\n"
        "  ${BINARY}\n"
        "  uses none of the code editor, the data grid, the diagram and JSON, and carries one anyway:\n"
        "\n${report}\n"
        "\n"
        "  (those are mangled names; a match on a *type* rather than a function means something\n"
        "  instantiated a template over that component's types, which is the same finding.)\n"
        "\n"
        "  Something in the always-linked core now reaches that component, so EVERY app built on\n"
        "  pyco base carries it - a game ships a spreadsheet it never draws. The code editor is\n"
        "  84 KB of machine code and the data grid 64 KB (measured on the release preset).\n"
        "  Nothing else would have reported this: it compiles, every other test passes, and the\n"
        "  only symptom is binaries quietly getting bigger.\n"
        "\n"
        "  Find what reaches it and turn the dependency around: a component may use the core, and\n"
        "  the core may not use a component. If the dependency is genuinely wanted, this file is\n"
        "  where to say so - deliberately, with the reason written down.\n")
endif()

message(STATUS "link check: ${BINARY} carries no code editor, no data grid, no diagram, no JSON and no git")
