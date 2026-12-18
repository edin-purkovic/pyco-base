// keymap.cpp - the editing core's chord tables: which key with which
// modifiers is which command, on this platform. The table is data, so an app replaces it whole;
// a chord not in it is not the editor's and routes onward, which is how Escape and Enter reach
// the field that decides commit and cancel, and how Tab leaves a single-line editor to move
// focus while a code editor's Tab indents.

#include "internal.h"

namespace pyco
{
    namespace text
    {
        // The command modifier: Command on macOS, Control everywhere else. The word modifier is
        // the other one - Option on macOS, Control elsewhere - which is why the two tables are
        // built from the same shape rather than written out twice.
        constexpr uint32_t COMMAND = application::MODIFIER_COMMAND;
#if defined(__APPLE__)
        constexpr uint32_t WORD = application::MODIFIER_ALT;
#else
        constexpr uint32_t WORD = application::MODIFIER_CONTROL;
#endif
        constexpr uint32_t SHIFT = application::MODIFIER_SHIFT;

        using key_t = application::key_t;

        // One table, the multi-line bindings last: a field's keymap is its prefix and a code
        // editor's is the whole of it, so there is nothing to build at run time and no static to
        // build it into.
        static constexpr binding_t BINDINGS[] = {
            // the arrows, plain and extending
            {key_t::left, 0, edit_command_t::move_left},
            {key_t::right, 0, edit_command_t::move_right},
            {key_t::up, 0, edit_command_t::move_up},
            {key_t::down, 0, edit_command_t::move_down},
            {key_t::left, SHIFT, edit_command_t::select_left},
            {key_t::right, SHIFT, edit_command_t::select_right},
            {key_t::up, SHIFT, edit_command_t::select_up},
            {key_t::down, SHIFT, edit_command_t::select_down},
            // by word
            {key_t::left, WORD, edit_command_t::move_word_left},
            {key_t::right, WORD, edit_command_t::move_word_right},
            {key_t::left, WORD | SHIFT, edit_command_t::select_word_left},
            {key_t::right, WORD | SHIFT, edit_command_t::select_word_right},
            // the ends of a line and of the document
            {key_t::home, 0, edit_command_t::move_line_begin},
            {key_t::end, 0, edit_command_t::move_line_end},
            {key_t::home, SHIFT, edit_command_t::select_line_begin},
            {key_t::end, SHIFT, edit_command_t::select_line_end},
            {key_t::page_up, 0, edit_command_t::move_page_up},
            {key_t::page_down, 0, edit_command_t::move_page_down},
            {key_t::page_up, SHIFT, edit_command_t::select_page_up},
            {key_t::page_down, SHIFT, edit_command_t::select_page_down},
            // deleting
            {key_t::backspace, 0, edit_command_t::delete_backward},
            {key_t::delete_key, 0, edit_command_t::delete_forward},
            {key_t::backspace, WORD, edit_command_t::delete_word_backward},
            {key_t::delete_key, WORD, edit_command_t::delete_word_forward},
        // ... and to an end of the line, from the caret: **a field's as much as a code editor's**. On macOS every
        // text field deletes to the line's start on Command+Backspace - in a search field with the caret at its
        // end that is "clear it" - so the chord is where the system already binds it; elsewhere it is on
        // Control+Shift, where no system binding is in its way (and where GTK's own fields have it).
#if defined(__APPLE__)
            {key_t::backspace, COMMAND, edit_command_t::delete_to_line_begin},
            {key_t::delete_key, COMMAND, edit_command_t::delete_to_line_end},
#else
            {key_t::backspace, COMMAND | SHIFT, edit_command_t::delete_to_line_begin},
            {key_t::delete_key, COMMAND | SHIFT, edit_command_t::delete_to_line_end},
#endif
            // the command modifier's own
            {key_t::a, COMMAND, edit_command_t::select_all},
            {key_t::z, COMMAND, edit_command_t::undo},
            {key_t::z, COMMAND | SHIFT, edit_command_t::redo},
            {key_t::x, COMMAND, edit_command_t::cut},
            {key_t::c, COMMAND, edit_command_t::copy},
            {key_t::v, COMMAND, edit_command_t::paste},
            {key_t::d, COMMAND, edit_command_t::add_caret_at_next_match},
            {key_t::enter, 0, edit_command_t::insert_newline},
            {key_t::keypad_enter, 0, edit_command_t::insert_newline},
#if defined(__APPLE__)
            // macOS binds the ends of a line and of the document to the command modifier as well
            // as to Home and End, and keeps the text system's Control chords.
            {key_t::left, COMMAND, edit_command_t::move_line_begin},
            {key_t::right, COMMAND, edit_command_t::move_line_end},
            {key_t::left, COMMAND | SHIFT, edit_command_t::select_line_begin},
            {key_t::right, COMMAND | SHIFT, edit_command_t::select_line_end},
            {key_t::up, COMMAND, edit_command_t::move_document_begin},
            {key_t::down, COMMAND, edit_command_t::move_document_end},
            {key_t::up, COMMAND | SHIFT, edit_command_t::select_document_begin},
            {key_t::down, COMMAND | SHIFT, edit_command_t::select_document_end},
            {key_t::a, application::MODIFIER_CONTROL, edit_command_t::move_line_begin},
            {key_t::e, application::MODIFIER_CONTROL, edit_command_t::move_line_end},
            {key_t::h, application::MODIFIER_CONTROL, edit_command_t::delete_backward},
            {key_t::d, application::MODIFIER_CONTROL, edit_command_t::delete_forward},
            {key_t::t, application::MODIFIER_CONTROL, edit_command_t::transpose},
#else
            {key_t::home, COMMAND, edit_command_t::move_document_begin},
            {key_t::end, COMMAND, edit_command_t::move_document_end},
            {key_t::home, COMMAND | SHIFT, edit_command_t::select_document_begin},
            {key_t::end, COMMAND | SHIFT, edit_command_t::select_document_end},
            {key_t::y, COMMAND, edit_command_t::redo},
#endif

            // ---- from here on a multi-line editor's alone: a field's Tab moves focus, and a
            // field has no lines to stack carets over
            {key_t::tab, 0, edit_command_t::indent},
            {key_t::tab, SHIFT, edit_command_t::outdent},
            {key_t::slash, COMMAND, edit_command_t::toggle_comment},
            {key_t::up, COMMAND | application::MODIFIER_ALT, edit_command_t::add_caret_above},
            {key_t::down, COMMAND | application::MODIFIER_ALT, edit_command_t::add_caret_below},
#if !defined(__APPLE__)
            {key_t::up, application::MODIFIER_CONTROL | application::MODIFIER_ALT, edit_command_t::add_caret_above},
            {key_t::down, application::MODIFIER_CONTROL | application::MODIFIER_ALT, edit_command_t::add_caret_below},
#endif
            // The code editor's own. Alt is the line modifier on both platforms - it is
            // Option on macOS, where the arrows with it are the word chords a field has and the
            // *vertical* pair is free. The chords that delete to an end of a line are with the
            // deleting ones above: a field has them too.
            {key_t::up, application::MODIFIER_ALT, edit_command_t::move_lines_up},
            {key_t::down, application::MODIFIER_ALT, edit_command_t::move_lines_down},
            {key_t::d, COMMAND | SHIFT, edit_command_t::duplicate},
            {key_t::j, COMMAND, edit_command_t::join_lines},
        };

        // Where the multi-line half begins: found rather than counted, so a binding added on
        // either side of the line cannot move the split under it.
        static constexpr uint32_t _multi_line_first()
        {
            uint32_t index = 0;
            while (index < PYCO_COUNT_OF(BINDINGS) && BINDINGS[index].command != edit_command_t::indent)
            {
                index++;
            }
            return index;
        }
        constexpr uint32_t MULTI_LINE_FIRST = _multi_line_first();
        static_assert(MULTI_LINE_FIRST < PYCO_COUNT_OF(BINDINGS), "the multi-line bindings begin at the tab that indents");

        keymap_t default_keymap(bool multi_line)
        {
            return {BINDINGS, multi_line ? (uint32_t)PYCO_COUNT_OF(BINDINGS) : MULTI_LINE_FIRST};
        }

        edit_command_t lookup(const keymap_t &keymap, application::key_t key, uint32_t modifiers)
        {
            for (uint32_t index = 0; index < keymap.count; index++)
            {
                if (keymap.bindings[index].key == key && keymap.bindings[index].modifiers == modifiers)
                {
                    return keymap.bindings[index].command;
                }
            }
            return edit_command_t::none;
        }
    } // namespace text
} // namespace pyco
