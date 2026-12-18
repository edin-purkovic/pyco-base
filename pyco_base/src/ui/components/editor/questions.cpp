// questions.cpp - the code editor's questions that answer with edits (B4): a format, a rename, a code action.
//
// Each is asked of the provider as the live questions are - a poll, false while not yet answered - and asked again every
// frame with the arguments it was first asked with, in bytes of the version acknowledged then, until it answers or
// CODE_QUESTION_SECONDS pass. An answer is proposal hunks in bytes of the version it reports: rebased to the present
// and applied as one undo step, all or nothing (`proposal_rebase`, `proposal_apply`). What happened is the view's
// event's `outcome`, read the frame it happens; pyco base says nothing of it on screen. A change in another file - a
// rename's - is never written here: the outcome hands it to the app.

#include "internal.h"
#include <stdio.h>  // snprintf
#include <string.h> // memcpy, memchr

namespace pyco
{
    namespace ui
    {
        constexpr const char *RENAME_LAYER = "rename";
        constexpr const char *ACTIONS_LAYER = "actions";
        constexpr float32_t RENAME_FIELD_WIDTH = 220.0f; // points: a name and room to type a longer one
        constexpr float32_t ACTIONS_MINIMUM = 200.0f;    // points: a menu narrower than this reads as a fragment

        bool _code_question_offered(const code_document_t &document, code_command_t command)
        {
            const pyco::text::language_provider_t *provider = code_provider(document);
            if (!provider)
            {
                return false;
            }
            if (command == code_command_t::format_document || command == code_command_t::format_selection)
            {
                return provider->format != nullptr;
            }
            if (command == code_command_t::rename_symbol)
            {
                return provider->rename_range && provider->rename;
            }
            return command == code_command_t::code_actions && provider->code_actions;
        }

        // ---- an answer applied -------------------------------------------------------------------

        // A provider's edits, rebased from the version it answered in (0: the version asked in) and applied as one undo
        // step - all or nothing. Another file's edits go to the app with `applied` alone: never half a rename.
        static edit_outcome_t _apply(_code_frame_t *frame, code_question_t question, const pyco::text::proposed_edits_t &answer, uint64_t version)
        {
            edit_outcome_t outcome = {};
            outcome.question = question;
            if (answer.count > PROPOSED_EDITS || answer.elsewhere_count > PROPOSED_EDITS || (answer.count && !answer.edits) || (answer.elsewhere_count && !answer.elsewhere))
            {
                set_error("ui: a provider's answer of %u edit(s) here and %u elsewhere is past PROPOSED_EDITS, or names none: refused", answer.count, answer.elsewhere_count);
                outcome.status = edit_status_t::refused;
                return outcome;
            }
            for (uint32_t index = 0; index < answer.elsewhere_count; index++)
            {
                if (!answer.elsewhere[index].path || (answer.elsewhere[index].text.length && !answer.elsewhere[index].text.data))
                {
                    set_error("ui: a provider's edit in another file names no path or no text: the answer is refused");
                    outcome.status = edit_status_t::refused;
                    return outcome;
                }
            }
            pyco::text::editor_t *editor = &frame->document->editor;
            pyco::text::proposal_t proposal = {};
            proposal.version = version ? version : _code_acknowledged(*frame->document);
            list_init(&proposal.edits, _code_scratch(), maximum(answer.count, 1u));
            for (uint32_t index = 0; index < answer.count; index++)
            {
                if (!list_push(&proposal.edits, answer.edits[index]))
                {
                    set_error("ui: the room for a provider's %u edit(s) was refused: none is applied", answer.count);
                    outcome.status = edit_status_t::refused;
                    return outcome;
                }
            }
            pyco::text::proposal_status_t status = pyco::text::proposal_rebase(editor->buffer, &proposal);
            if (status == pyco::text::proposal_status_t::refused)
            {
                outcome.status = edit_status_t::refused;
                return outcome;
            }
            if (status != pyco::text::proposal_status_t::applicable && status != pyco::text::proposal_status_t::moved)
            {
                outcome.status = edit_status_t::conflicted; // typed into since, or older than the journal and quoting nothing
                outcome.conflict = proposal.conflict;
                return outcome;
            }
            if (!pyco::text::proposal_apply(editor, frame->view->carets, proposal))
            {
                outcome.status = edit_status_t::refused;
                return outcome;
            }
            outcome.status = edit_status_t::applied;
            outcome.elsewhere = answer.elsewhere;
            outcome.elsewhere_count = answer.elsewhere_count;
            return outcome;
        }

        static bool _timed_out(const _code_frame_t &frame, float64_t asked)
        {
            return frame.now - asked >= (float64_t)CODE_QUESTION_SECONDS;
        }

        // The frame a question times out in is asked for, so a provider that never answers is said to have not answered
        // with no input to turn the loop (a provider that answers wakes it as it publishes, by its contract).
        static void _ask_again(_code_frame_t *frame, float64_t asked)
        {
            request_frame_at(frame->builder, asked + (float64_t)CODE_QUESTION_SECONDS);
        }

        // ---- the commands ------------------------------------------------------------------------

        // The selection's bytes now, or where there is none the caret's line's (`line`) or the caret's place.
        static void _selection(_code_frame_t *frame, bool line, uint32_t *begin, uint32_t *end)
        {
            const pyco::text::editor_t &editor = frame->document->editor;
            pyco::text::caret_t caret = pyco::text::editor_caret(editor, frame->view->carets, 0);
            *begin = minimum(caret.anchor, caret.head);
            *end = maximum(caret.anchor, caret.head);
            if (*begin == *end && line)
            {
                uint32_t at = pyco::text::buffer_line_of(editor.buffer, caret.head);
                *begin = pyco::text::buffer_line_offset(editor.buffer, at);
                *end = at + 1 < pyco::text::buffer_line_count(editor.buffer) ? pyco::text::buffer_line_offset(editor.buffer, at + 1) : pyco::text::buffer_length(editor.buffer);
            }
        }

        // A range of the text now as bytes of the version acknowledged, where the question about it is asked.
        static bool _asked_range(const code_document_t &document, uint32_t begin, uint32_t end, uint64_t *version, uint32_t *asked_begin, uint32_t *asked_end)
        {
            uint64_t end_version = 0;
            return _code_asked_offset(document, begin, asked_begin, version) && _code_asked_offset(document, end, asked_end, &end_version) && *asked_end >= *asked_begin;
        }

        static void _rename_close(_code_frame_t *frame);  // below, with the rename
        static void _actions_close(_code_frame_t *frame); // below, with the menu

        void _code_question_command(_code_frame_t *frame, code_command_t command)
        {
            _code_questions_t *questions = &frame->state->questions;
            const code_document_t &document = *frame->document;
            if (command == code_command_t::format_document || command == code_command_t::format_selection)
            {
                uint32_t begin = 0;
                uint32_t end = pyco::text::buffer_length(document.editor.buffer);
                if (command == code_command_t::format_selection)
                {
                    _selection(frame, true, &begin, &end);
                }
                questions->formatting = _asked_range(document, begin, end, &questions->format_version, &questions->format_begin, &questions->format_end);
                questions->format_at = frame->now;
            }
            else if (command == code_command_t::rename_symbol)
            {
                // **A rename and the actions' menu are never alive together**: the frame's outcome is one, and an
                // action chosen the frame a rename's answer lands would take its place - its other files' edits with it.
                _actions_close(frame);
                uint32_t head = pyco::text::editor_caret(document.editor, frame->view->carets, 0).head;
                questions->rename_open = _code_asked_offset(document, head, &questions->rename_offset, &questions->rename_version);
                questions->ranging = questions->rename_open;
                questions->renaming = false;
                questions->rename_shown = false;
                questions->rename_at = frame->now;
            }
            else if (command == code_command_t::code_actions)
            {
                _rename_close(frame); // ... the same, the other way round
                uint32_t begin = 0;
                uint32_t end = 0;
                _selection(frame, false, &begin, &end);
                questions->actions_open = _asked_range(document, begin, end, &questions->actions_version, &questions->actions_begin, &questions->actions_end);
                questions->actions_shown = false;
                questions->actions_at = frame->now;
            }
        }

        // ---- format ------------------------------------------------------------------------------

        static void _format(_code_frame_t *frame, const pyco::text::language_provider_t *provider, uint64_t identity)
        {
            _code_questions_t *questions = &frame->state->questions;
            if (!questions->formatting)
            {
                return;
            }
            pyco::text::proposed_edits_t answer = {};
            uint64_t version = 0;
            if (provider && provider->format &&
                provider->format(provider->user_data, identity, questions->format_begin, questions->format_end, &answer, &version, _code_scratch()))
            {
                frame->outcome = _apply(frame, code_question_t::format, answer, version ? version : questions->format_version);
                questions->formatting = false;
                return;
            }
            if (!provider || !provider->format || _timed_out(*frame, questions->format_at))
            {
                frame->outcome = {code_question_t::format, edit_status_t::timed_out};
                questions->formatting = false;
                return;
            }
            _ask_again(frame, questions->format_at);
        }

        // ---- rename ------------------------------------------------------------------------------

        static void _rename_close(_code_frame_t *frame)
        {
            _code_questions_t *questions = &frame->state->questions;
            questions->rename_open = false;
            questions->ranging = false;
            questions->renaming = false;
            if (questions->rename_shown)
            {
                close(frame->builder, child_id(frame->id, RENAME_LAYER));
                questions->rename_shown = false;
                focus(frame->builder, frame->id); // the keyboard back to the text it was renaming in
            }
        }

        // Its range answered: the symbol placed now, untouched since, and its name the field's text.
        static bool _rename_ranged(_code_frame_t *frame, uint32_t begin, uint32_t end, uint64_t version)
        {
            _code_questions_t *questions = &frame->state->questions;
            uint32_t placed_begin = begin;
            uint32_t placed_end = end;
            if (end - begin > RENAME_NAME_BYTES || !_code_answer_range(*frame->document, version, true, &placed_begin, &placed_end))
            {
                return false; // longer than a name, or typed into since its answer
            }
            string_t name = pyco::text::buffer_text(frame->document->editor.buffer, placed_begin, placed_end, _code_scratch());
            if (!name.data || memchr(name.data, '\n', name.length))
            {
                return false;
            }
            memcpy(questions->name, name.data, name.length);
            questions->name[name.length] = 0;
            questions->symbol_version = version;
            questions->symbol_begin = begin;
            questions->symbol_end = end;
            return true;
        }

        static void _rename(_code_frame_t *frame, const pyco::text::language_provider_t *provider, uint64_t identity)
        {
            _code_questions_t *questions = &frame->state->questions;
            builder_t builder = frame->builder;
            uint64_t layer = child_id(frame->id, RENAME_LAYER);
            if (!questions->rename_open)
            {
                return;
            }
            if (!provider || !provider->rename_range || !provider->rename || frame->read_only || frame->disabled)
            {
                _rename_close(frame);
                return;
            }
            if (questions->rename_shown && !is_open(builder, layer))
            {
                _rename_close(frame); // a press elsewhere, or Escape the core took: the rename is left
                return;
            }
            if (questions->ranging)
            {
                uint32_t begin = 0;
                uint32_t end = 0;
                uint64_t version = 0;
                if (provider->rename_range(provider->user_data, identity, questions->rename_offset, &begin, &end, &version, _code_scratch()))
                {
                    questions->ranging = false;
                    if (begin >= end)
                    {
                        frame->outcome = {code_question_t::rename, edit_status_t::nothing}; // nothing to rename there
                        _rename_close(frame);
                        return;
                    }
                    if (!_rename_ranged(frame, begin, end, version ? version : questions->rename_version))
                    {
                        frame->outcome = {code_question_t::rename, edit_status_t::conflicted};
                        _rename_close(frame);
                        return;
                    }
                    questions->rename_focus = true;
                }
                else if (_timed_out(*frame, questions->rename_at))
                {
                    frame->outcome = {code_question_t::rename, edit_status_t::timed_out};
                    _rename_close(frame);
                    return;
                }
                else
                {
                    _ask_again(frame, questions->rename_at);
                    return;
                }
            }
            // The symbol where it is now: untouched since its answer, or the field has nothing left to stand over.
            uint32_t begin = questions->symbol_begin;
            uint32_t end = questions->symbol_end;
            if (!_code_answer_range(*frame->document, questions->symbol_version, true, &begin, &end))
            {
                frame->outcome = {code_question_t::rename, edit_status_t::conflicted};
                _rename_close(frame);
                return;
            }
            if (questions->renaming)
            {
                pyco::text::proposed_edits_t answer = {};
                uint64_t version = 0;
                string_t name = {questions->name, (uint32_t)strlen(questions->name)};
                if (provider->rename(provider->user_data, identity, questions->rename_offset, name, &answer, &version, _code_scratch()))
                {
                    frame->outcome = _apply(frame, code_question_t::rename, answer, version ? version : questions->rename_version);
                    _rename_close(frame);
                    return;
                }
                if (_timed_out(*frame, questions->rename_at))
                {
                    frame->outcome = {code_question_t::rename, edit_status_t::timed_out};
                    _rename_close(frame);
                    return;
                }
                _ask_again(frame, questions->rename_at);
            }
            // The field over the symbol: at its first byte, the layer riding the view as the completion list does.
            rectangle_t word = _code_offset_local(frame, begin);
            floating_options_t placed = {};
            placed.kind = layer_kind_t::popup;
            placed.focus = layer_focus_t::take;
            placed.anchor_id = frame->id;
            placed.anchor_point = {word.x, word.y};
            placed.at_point = true;
            placed.placement = {.side = side_t::below, .align = alignment_t::start, .gap = -word.height};
            if (!questions->rename_shown)
            {
                open(builder, layer, placed);
                questions->rename_shown = true;
            }
            box_t sheet = _popup_box(builder, popup_kind_t::panel, RENAME_FIELD_WIDTH);
            sheet.direction = direction_t::row;
            sheet.gap = points(6.0f);
            sheet.align_y = alignment_t::center;
            if (!begin_floating(builder, layer, sheet, placed))
            {
                return;
            }
            text_field_options_t field = {};
            field.width = RENAME_FIELD_WIDTH;
            field.read_only = questions->renaming; // asked: read-only until the answer
            field.select_all_on_focus = true;
            field.focus = questions->rename_focus;
            field.maximum_length = RENAME_NAME_BYTES;
            questions->rename_focus = false;
            field_event_t typed = text_field(builder, "##rename", questions->name, sizeof(questions->name), field);
            if (questions->renaming)
            {
                text_muted(builder, "Renaming");
            }
            end_floating(builder);
            if (typed.cancelled)
            {
                _rename_close(frame);
                return;
            }
            size_t length = strlen(questions->name);
            bool named = length && !memchr(questions->name, '\n', length) && !memchr(questions->name, '\r', length);
            if (typed.committed && named && !questions->renaming)
            {
                questions->renaming = true;
                questions->rename_at = frame->now; // the edits' question is timed from its own asking
                _ask_again(frame, questions->rename_at);
            }
        }

        // ---- code actions ------------------------------------------------------------------------

        static void _actions_close(_code_frame_t *frame)
        {
            _code_questions_t *questions = &frame->state->questions;
            questions->actions_open = false;
            if (questions->actions_shown)
            {
                close(frame->builder, child_id(frame->id, ACTIONS_LAYER));
                questions->actions_shown = false;
                focus(frame->builder, frame->id);
            }
        }

        // An action's title as its row shows it: past CODE_ACTION_TITLE_BYTES, cut at a codepoint; zero-terminated.
        static const char *_title(string_t title)
        {
            uint32_t length = minimum(title.length, CODE_ACTION_TITLE_BYTES);
            while (length < title.length && length && ((uint8_t)title.data[length] & 0xc0u) == 0x80u)
            {
                length--; // never inside a codepoint's bytes
            }
            char *row = allocate_array<char>(_code_scratch(), length + 1);
            if (!row)
            {
                return nullptr;
            }
            if (length)
            {
                memcpy(row, title.data, length);
            }
            row[length] = 0;
            return row;
        }

        static void _actions(_code_frame_t *frame, const pyco::text::language_provider_t *provider, uint64_t identity)
        {
            _code_questions_t *questions = &frame->state->questions;
            builder_t builder = frame->builder;
            uint64_t layer = child_id(frame->id, ACTIONS_LAYER);
            if (!questions->actions_open)
            {
                return;
            }
            if (!provider || !provider->code_actions || frame->read_only || frame->disabled)
            {
                _actions_close(frame);
                return;
            }
            if (questions->actions_shown && !is_open(builder, layer))
            {
                questions->actions_shown = false; // a press elsewhere, Escape, or a row chosen: the menu is over
                questions->actions_open = false;
                return;
            }
            pyco::text::code_action_t *actions = allocate_array<pyco::text::code_action_t>(_code_scratch(), CODE_ACTIONS);
            uint32_t count = 0;
            uint64_t version = 0;
            bool answered = actions && provider->code_actions(provider->user_data, identity, questions->actions_begin, questions->actions_end, actions, CODE_ACTIONS, &count,
                                                              &version, _code_scratch());
            count = answered ? minimum(count, CODE_ACTIONS) : 0;
            if (!answered && _timed_out(*frame, questions->actions_at))
            {
                frame->outcome = {code_question_t::action, edit_status_t::timed_out};
                _actions_close(frame);
                return;
            }
            if (!answered)
            {
                _ask_again(frame, questions->actions_at);
            }
            rectangle_t caret = _code_caret_local(frame);
            floating_options_t placed = {};
            placed.kind = layer_kind_t::menu; // takes the keyboard: the arrows walk its rows
            placed.anchor_id = frame->id;
            placed.anchor_point = {caret.x, caret.y + caret.height};
            placed.at_point = true;
            placed.placement = {.side = side_t::below, .align = alignment_t::start, .gap = 2.0f};
            if (!questions->actions_shown)
            {
                open(builder, layer, placed);
                questions->actions_shown = true;
            }
            if (!begin_floating(builder, layer, _popup_box(builder, popup_kind_t::menu, ACTIONS_MINIMUM), placed))
            {
                return;
            }
            int32_t chosen = -1;
            if (!answered || !count)
            {
                text_muted(builder, answered ? "No code actions" : "Asking"); // one row, chosen by nothing
            }
            // The preferred first, then the rest, each in the provider's order.
            for (uint32_t pass = 0; pass < 2; pass++)
            {
                for (uint32_t index = 0; index < count; index++)
                {
                    if (actions[index].preferred != (pass == 0))
                    {
                        continue;
                    }
                    const char *title = _title(actions[index].title);
                    if (title && menu_item(builder, title, {.key = (uint64_t)index + 1, .id = "action"}))
                    {
                        chosen = (int32_t)index;
                    }
                }
            }
            end_floating(builder);
            if (chosen < 0)
            {
                return;
            }
            const pyco::text::code_action_t &action = actions[(uint32_t)chosen];
            if (action.key)
            {
                if (provider->run_action)
                {
                    provider->run_action(provider->user_data, identity, action.key); // the provider's to run: what it changes is the app's
                }
                frame->outcome = {code_question_t::action, edit_status_t::nothing};
            }
            else
            {
                frame->outcome = _apply(frame, code_question_t::action, action.edits, version ? version : questions->actions_version);
            }
            _actions_close(frame);
        }

        void _code_questions(_code_frame_t *frame)
        {
            const pyco::text::language_provider_t *provider = code_provider(*frame->document);
            uint64_t identity = code_document_identity(*frame->document);
            if (frame->read_only || frame->disabled)
            {
                frame->state->questions.formatting = false; // nothing here may be written to
            }
            _format(frame, provider, identity);
            _rename(frame, provider, identity);
            _actions(frame, provider, identity);
        }
    } // namespace ui
} // namespace pyco
