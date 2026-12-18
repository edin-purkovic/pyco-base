// pyco_base/src/ui/components/grid/keymap.cpp - the platform's chord table.
//
// One table, replaceable whole, which is code_default_keymap's shape and exists for the same
// reason: an app that wants Sheets' bindings, or a modal scheme of its own, should not have to
// fork the component. A command with no row here is simply one no chord reaches, which is what an
// app that binds its own does to the whole table.
//
// The defaults are Excel's where Excel and Sheets agree and Sheets' where they differ in its
// favour. A chord not in the table is not consumed and routes on, which is what lets an app keep
// its own Command+S over a focused grid.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        constexpr uint32_t GRID_COMMAND = application::MODIFIER_COMMAND;
        constexpr uint32_t GRID_SHIFT = application::MODIFIER_SHIFT;

        static const grid_binding_t GRID_BINDINGS[] = {
            {application::key_t::left, 0, grid_command_t::move_left},
            {application::key_t::right, 0, grid_command_t::move_right},
            {application::key_t::up, 0, grid_command_t::move_up},
            {application::key_t::down, 0, grid_command_t::move_down},
            {application::key_t::left, GRID_SHIFT, grid_command_t::extend_left},
            {application::key_t::right, GRID_SHIFT, grid_command_t::extend_right},
            {application::key_t::up, GRID_SHIFT, grid_command_t::extend_up},
            {application::key_t::down, GRID_SHIFT, grid_command_t::extend_down},

            // To the edge of the data, which the app answers - the one move a grid cannot make on
            // its own, since it has never seen a value.
            {application::key_t::left, GRID_COMMAND, grid_command_t::move_edge_left},
            {application::key_t::right, GRID_COMMAND, grid_command_t::move_edge_right},
            {application::key_t::up, GRID_COMMAND, grid_command_t::move_edge_up},
            {application::key_t::down, GRID_COMMAND, grid_command_t::move_edge_down},
            {application::key_t::left, GRID_COMMAND | GRID_SHIFT, grid_command_t::extend_edge_left},
            {application::key_t::right, GRID_COMMAND | GRID_SHIFT, grid_command_t::extend_edge_right},
            {application::key_t::up, GRID_COMMAND | GRID_SHIFT, grid_command_t::extend_edge_up},
            {application::key_t::down, GRID_COMMAND | GRID_SHIFT, grid_command_t::extend_edge_down},

            {application::key_t::page_up, 0, grid_command_t::page_up},
            {application::key_t::page_down, 0, grid_command_t::page_down},
            {application::key_t::page_up, GRID_SHIFT, grid_command_t::extend_page_up},
            {application::key_t::page_down, GRID_SHIFT, grid_command_t::extend_page_down},

            {application::key_t::home, 0, grid_command_t::row_start},
            {application::key_t::end, 0, grid_command_t::row_end},
            {application::key_t::home, GRID_COMMAND, grid_command_t::sheet_start},
            {application::key_t::end, GRID_COMMAND, grid_command_t::sheet_end},
            {application::key_t::home, GRID_SHIFT, grid_command_t::extend_row_start},
            {application::key_t::end, GRID_SHIFT, grid_command_t::extend_row_end},
            {application::key_t::home, GRID_COMMAND | GRID_SHIFT, grid_command_t::extend_sheet_start},
            {application::key_t::end, GRID_COMMAND | GRID_SHIFT, grid_command_t::extend_sheet_end},

            // Sheets' pair rather than Excel's, because Excel's Shift+Space and Ctrl+Space are the
            // same two keys with the meanings swapped on some layouts and neither is discoverable.
            {application::key_t::space, GRID_SHIFT, grid_command_t::select_row},
            {application::key_t::space, GRID_COMMAND, grid_command_t::select_column},
            {application::key_t::a, GRID_COMMAND, grid_command_t::select_all},

            {application::key_t::tab, 0, grid_command_t::next_cell},
            {application::key_t::tab, GRID_SHIFT, grid_command_t::previous_cell},
            {application::key_t::enter, 0, grid_command_t::commit_down},
            {application::key_t::enter, GRID_SHIFT, grid_command_t::commit_up},

            {application::key_t::f2, 0, grid_command_t::begin_edit},
            {application::key_t::escape, 0, grid_command_t::cancel},
            {application::key_t::delete_key, 0, grid_command_t::clear},
            {application::key_t::backspace, 0, grid_command_t::clear},

            {application::key_t::c, GRID_COMMAND, grid_command_t::copy},
            {application::key_t::x, GRID_COMMAND, grid_command_t::cut},
            {application::key_t::v, GRID_COMMAND, grid_command_t::paste},
        };

        static const grid_keymap_t GRID_KEYMAP = {GRID_BINDINGS, PYCO_COUNT_OF(GRID_BINDINGS)};

        const grid_keymap_t *grid_default_keymap() { return &GRID_KEYMAP; }
    } // namespace ui
} // namespace pyco
