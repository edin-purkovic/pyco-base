// keymap.cpp - the code editor's own chord table.
//
// The second of the view's two tables. The text keymap is looked up first, because a chord that
// edits is an edit and the editing core owns those; what is left is the *view's* - folding, the
// toggles, find, go-to and the intelligence commands. The shape is
// `text::keymap_t`'s for the same reason: it is data an app replaces whole, and a chord in
// neither table is not the editor's and routes on to whatever declared it outside.

#include "../internal.h"

namespace pyco
{
    namespace ui
    {
        constexpr uint32_t CODE_COMMAND = application::MODIFIER_COMMAND;
        constexpr uint32_t CODE_ALT = application::MODIFIER_ALT;
        constexpr uint32_t CODE_SHIFT = application::MODIFIER_SHIFT;

        // The brackets are where every editor puts folding, and Alt+Z is where every editor puts
        // wrapping. The other commands have their own rows here; a command with no row is simply one
        // no chord reaches, which is what an app that binds its own does to the whole table.
        static constexpr code_binding_t CODE_BINDINGS[] = {
            // Find and its walk. Enter and Shift+Enter inside the widget do the same thing and are
            // the field's own (reserved there); F3 - and Cmd+G on macOS - walks the matches with the
            // widget shut, and the widget's query field takes them too. The first row of a command
            // is the one its tooltip names.
            {application::key_t::f, CODE_COMMAND, code_command_t::find},
#if defined(__APPLE__)
            // macOS's own find next and previous, as every Mac text view has them; go to line
            // moves to Control+G.
            {application::key_t::g, CODE_COMMAND, code_command_t::find_next},
            {application::key_t::g, CODE_COMMAND | CODE_SHIFT, code_command_t::find_previous},
            {application::key_t::f3, 0, code_command_t::find_next},
            {application::key_t::f3, CODE_SHIFT, code_command_t::find_previous},
            {application::key_t::g, application::MODIFIER_CONTROL, code_command_t::go_to_line},
#else
            {application::key_t::f3, 0, code_command_t::find_next},
            {application::key_t::f3, CODE_SHIFT, code_command_t::find_previous},
            {application::key_t::g, CODE_COMMAND, code_command_t::go_to_line},
#endif
#if defined(__APPLE__)
            {application::key_t::l, CODE_COMMAND | CODE_ALT, code_command_t::toggle_find_in_selection},
            {application::key_t::r, CODE_COMMAND | CODE_ALT, code_command_t::toggle_find_regex}, // VS Code's
#else
            {application::key_t::l, CODE_ALT, code_command_t::toggle_find_in_selection},
            {application::key_t::r, CODE_ALT, code_command_t::toggle_find_regex},
#endif
#if defined(__APPLE__)
            {application::key_t::f, CODE_COMMAND | CODE_ALT, code_command_t::replace},
            // The system's own back and forward: Option+arrow is the word motion here, so the
            // stack goes where macOS puts it and Alt+arrow is left to the elsewhere table.
            {application::key_t::minus, CODE_COMMAND, code_command_t::navigate_back},
            {application::key_t::minus, CODE_COMMAND | CODE_SHIFT, code_command_t::navigate_forward},
#else
            {application::key_t::h, CODE_COMMAND, code_command_t::replace},
            {application::key_t::left, CODE_ALT, code_command_t::navigate_back},
            {application::key_t::right, CODE_ALT, code_command_t::navigate_forward},
#endif
            {application::key_t::backslash, CODE_COMMAND | CODE_SHIFT, code_command_t::go_to_bracket},
            {application::key_t::backslash, CODE_COMMAND | CODE_SHIFT | CODE_ALT, code_command_t::select_to_bracket},
            {application::key_t::left_bracket, CODE_COMMAND | CODE_ALT, code_command_t::fold},
            {application::key_t::right_bracket, CODE_COMMAND | CODE_ALT, code_command_t::unfold},
            {application::key_t::left_bracket, CODE_COMMAND | CODE_ALT | CODE_SHIFT, code_command_t::fold_all},
            {application::key_t::right_bracket, CODE_COMMAND | CODE_ALT | CODE_SHIFT, code_command_t::unfold_all},
            // What a provider answers. Control+Space is completion everywhere, including on
            // macOS - where the OS may take it for an input source, which is why Escape closing
            // the list and the two-identifier-character trigger matter more than the chord does.
            // F12 is go to definition and Command+Shift+Space is parameter info, both as every
            // IDE binds them; Command+K Command+I is a chord *sequence*, which this table has no
            // shape for, so the keyboard's hover is on F1 - where a help key belongs.
            //
            // F12 is also `ui::description_t::inspector_shortcut`'s default, and the core takes
            // its own chord before any item sees one. The two defaults belong to two subsystems
            // and the *app* owns both: a tool that wants F12 in its editor moves the inspector's
            // (`inspector_shortcut`, or `no_inspector_shortcut`), which is one field of `create`.
            // Command+click is the same jump and never collides with anything.
            {application::key_t::space, application::MODIFIER_CONTROL, code_command_t::trigger_completion},
            {application::key_t::f12, 0, code_command_t::go_to_definition},
            {application::key_t::space, CODE_COMMAND | CODE_SHIFT, code_command_t::trigger_signature},
            {application::key_t::f1, 0, code_command_t::show_hover},
            {application::key_t::f, CODE_ALT | CODE_SHIFT, code_command_t::format_document}, // B4
            {application::key_t::f2, 0, code_command_t::rename_symbol},
            {application::key_t::period, CODE_COMMAND, code_command_t::code_actions},
            // The provider's diagnostics: F8 walks them forward and Shift+F8 back, which is where
            // every editor that has a problems list puts them.
            {application::key_t::f8, 0, code_command_t::next_diagnostic},
            {application::key_t::f8, CODE_SHIFT, code_command_t::previous_diagnostic},
            {application::key_t::z, CODE_ALT, code_command_t::toggle_wrap},
            {application::key_t::w, CODE_ALT | CODE_SHIFT, code_command_t::toggle_whitespace},
        };

        const code_keymap_t *code_default_keymap()
        {
            static const code_keymap_t keymap = {CODE_BINDINGS, PYCO_COUNT_OF(CODE_BINDINGS)};
            return &keymap;
        }

        const code_binding_t *_code_binding(const code_keymap_t &keymap, application::key_t key, uint32_t modifiers)
        {
            for (uint32_t index = 0; index < keymap.count; index++)
            {
                if (keymap.bindings[index].key == key && keymap.bindings[index].modifiers == modifiers)
                {
                    return &keymap.bindings[index];
                }
            }
            return nullptr;
        }

        code_command_t _code_lookup(const code_keymap_t &keymap, application::key_t key, uint32_t modifiers)
        {
            for (uint32_t index = 0; index < keymap.count; index++)
            {
                if (keymap.bindings[index].key == key && keymap.bindings[index].modifiers == modifiers)
                {
                    return keymap.bindings[index].command;
                }
            }
            return code_command_t::none;
        }
    } // namespace ui
} // namespace pyco
