// field.cpp - the code editor's second host.
//
// `code_editor` is the *document's* view: the app owns the document and draws its own chrome
// around it. `code_field` is the same view inside the frame a text area uses, over a `char *`
// the caller owns - what a form, a property row or a settings pane puts a snippet of code in.
//
// One editor, two hosts, and the difference between them is not a smaller editor. Nothing is
// stripped: the gutter and its line numbers stay, and find, go to line and the completion popup
// are all there. What a field has none of is the *chrome* an app draws around a document - a tab
// bar, a problems panel, a statusbar. Two rules are the field's own and neither is an editor's:
// Tab moves to the next control (a field inside a form is one stop in the tab order), and Escape
// puts the text back.
//
// The document lives in the state store under the field's id with a release hook, and it lives
// there while the field is **idle** too - unlike a text field's editor, which exists only while
// the element has the keyboard. An idle code field is still highlighted, and highlighting means a
// buffer, a highlighter and a chain of per-line states; rebuilding all three from the caller's
// array every frame is exactly what the line cache and watermark exist to avoid.

#include "internal.h"
#include <string.h> // memcpy, strlen

namespace pyco
{
    namespace ui
    {
        // What one field keeps between frames. The document and its one view are the whole of it;
        // the rest is what tells "the caller changed this behind me" from "I changed it" and what
        // Escape puts back. A copy of the entry is safe: the view holds a handle into the
        // document's editor, never a pointer into the entry.
        struct _code_field_t
        {
            code_document_t document;
            code_view_t view;
            uint64_t text_hash;  // of the caller's array as this field last left it
            uint32_t focus_mark; // the undo mark when the keyboard arrived: what Escape reverts to
            bool focused;        // ... and whether it has arrived, so the mark is taken once
            bool edited;         // the text has changed since focus: what makes a defocus a commit
        };

        static void _release_field(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data);
            _code_field_t *field = (_code_field_t *)value;
            free_code_view(&field->document, &field->view);
            free_code(&field->document);
        }

        static state_kind_t _code_field_kind(context_t owner)
        {
            return register_state(owner, "ui.code_field", sizeof(_code_field_t), alignof(_code_field_t), state_lifetime_t::while_declared, _release_field, nullptr);
        }

        // The caller's array, written back on every change and bounded by what they gave. A field
        // owns the text it is over exactly as a text field does - the document is where it is
        // *edited*, and this is the copy the app reads.
        static uint64_t _write_back(const code_document_t &document, char *text, size_t capacity)
        {
            uint32_t length = pyco::text::buffer_length(document.editor.buffer);
            uint32_t kept = capacity ? minimum(length, (uint32_t)capacity - 1) : 0;
            pyco::text::buffer_read(document.editor.buffer, 0, kept, text, (uint32_t)capacity);
            text[kept] = 0;
            return hash_fnv1a_64(text, kept);
        }

        field_event_t code_field(builder_t builder, const char *label, char *text, size_t capacity, const code_field_options_t &options, source_t source)
        {
            field_event_t event = {};
            if (!text || !capacity)
            {
                set_error("ui: code_field: a text buffer is required");
                return event;
            }
            source_t where = options.source.file ? options.source : source;
            context_t owner = context(builder);
            _metrics_t metrics = _metrics(builder);

            // Everything about the id is asked here, before the frame's box is opened: inside it
            // `id(builder, ...)` would answer about a child of the frame rather than the frame.
            // The path, spelled out because the frame's border has to draw for the element that
            // actually carries the keyboard, which is three levels in: the frame names a `value`
            // host (the item that owns Escape), the host holds the editor's shell, and the shell
            // holds the view. A field that guessed at any of the three would light its border for
            // something that never has focus.
            _label_t named = _label(builder, label, options.id, options.key);
            uint64_t field_id = id(builder, named.id, named.key);
            uint64_t host_id = child_id(field_id, "value");
            uint64_t shell_id = child_id(host_id, "code");
            uint64_t view_id = child_id(shell_id, "view");

            _code_field_t *state = (_code_field_t *)write_state(builder, field_id, _code_field_kind(owner));
            if (!state)
            {
                return event;
            }
            uint64_t caller_hash = hash_fnv1a_64(text, strlen(text));
            if (!state->document._state)
            {
                // The text first, so the document's private state is made with the *context's*
                // allocator rather than the default one a bare `set_code_language` would reach
                // for - a field's document is the store's, and the store's memory is the
                // context's.
                set_code_text(&state->document, string(text), allocator(owner));
                set_code_language(&state->document, options.language);
                state->text_hash = caller_hash;
            }
            else if (caller_hash != state->text_hash)
            {
                // The caller wrote to their own array behind the field - a Reset button, a preset,
                // a value loaded from a file. The text is taken again and the caret goes to the
                // **end**: `set_code_text` leaves one at the start, and the next keystroke would
                // land in front of the value.
                set_code_text(&state->document, string(text), allocator(owner));
                uint32_t end = pyco::text::buffer_length(state->document.editor.buffer);
                pyco::text::editor_set_selection(&state->document.editor, state->view.carets, end, end);
                state->text_hash = caller_hash;
            }
            if (state->document.language != (options.language ? options.language : pyco::text::language_plain()))
            {
                set_code_language(&state->document, options.language);
            }
            set_code_provider(&state->document, options.provider);
            // The cap is the editing core's, applied every frame like every other option the caller
            // may change while the field has the keyboard: a keystroke, a paste, an undo and a
            // completion that would take the text past it are refused whole, and the carets stay
            // where the text is. Erasing the tail behind the editor's back was the first cut, and it
            // left the caret past the end of the buffer.
            pyco::text::editor_options_t editing = state->document.editor.options;
            editing.maximum_length = options.maximum_length;
            pyco::text::editor_set_options(&state->document.editor, editing);

            // The height, in the text area's arithmetic: rows of the *view's* line height, plus
            // the strip a horizontal thumb takes. A growing field counts the rows the line map
            // already has, which is the wrapped count when it wraps - so growth is exact rather
            // than a guess about how the lines will break.
            float32_t line = _code_row_height(builder);
            float32_t padding_y = maximum(0.0f, (metrics.control_height - line) * 0.5f);
            uint32_t rows = options.rows ? options.rows : CODE_FIELD_ROWS;
            if (options.maximum_rows)
            {
                const _code_view_state_t *view = _code_view_state(builder, view_id);
                uint32_t content = view && view->map.total_rows ? view->map.total_rows : pyco::text::buffer_line_count(state->document.editor.buffer);
                rows = clamp(content + 1, rows, maximum(rows, options.maximum_rows));
            }

            _field_decorations_t decorations = {};
            decorations.invalid = options.invalid;
            decorations.read_only = options.read_only;
            decorations.disabled = options.disabled;
            decorations.padding_y = padding_y;
            decorations.value_id = view_id; // the keyboard is the *view's*, one level inside the editor's shell
            float32_t height = (float32_t)rows * line + padding_y * 2.0f + scrollbar_width(builder);
            _field_t frame = _field_begin(builder, named, options.width, height, decorations, where);

            item_t before = interaction(builder, view_id);
            bool reverting = before.focused && state->edited && !options.read_only;

            // Escape is declared on a container item around the view and only while there is
            // something to put back. The view declares it for itself while a completion list is
            // open or several carets are down, and a chord routes innermost-first - so the two
            // never fight: what the view has a use for it takes, and what is left arrives here.
            chord_t escape = {application::key_t::escape, 0};
            item_options_t container = {};
            if (reverting)
            {
                container.keys = &escape;
                container.key_count = 1;
            }
            box_t around = {};
            around.id = "value";
            around.width = grow();
            around.height = grow();
            around.source = where;
            // A *container* item: the editor is declared inside it, so it is on the view's
            // ancestry and a chord the view left alone routes out to it. `item` would have
            // declared a leaf and left the editor a sibling - which is neither an ancestor for
            // the routing nor a level in the id path the frame's border is asked about.
            item_t host = begin_item(builder, around, container, where);

            code_editor_options_t view_options = {};
            view_options.read_only = options.read_only;
            view_options.wrap = options.wrap;
            view_options.no_line_numbers = options.no_line_numbers;
            view_options.no_find = options.no_find;
            view_options.no_scroll_past_end = true; // a field is as tall as its content asked for; a page of nothing under it is an editor's idea
            view_options.no_tab_indent = true;      // a field is one stop in the tab order
            view_options.indent_guides = true;
            view_options.source = where;
            uint64_t before_version = state->document.editor.buffer.version;
            code_editor_event_t edited = code_editor(builder, "code", &state->document, &state->view, view_options, where);

            for (uint32_t index = 0; index < host.key_count; index++)
            {
                if (host.keys[index].key == application::key_t::escape && reverting)
                {
                    pyco::text::editor_revert_to(&state->document.editor, state->view.carets, state->focus_mark);
                    state->edited = false;
                    event.cancelled = true;
                }
            }
            end_box(builder); // the value host
            _field_end(builder, frame, decorations, where);

            if (edited.activated)
            {
                // The mark the revert goes back to, taken once when the keyboard arrives. An undo
                // mark rather than a copy of the text: the history is already there, and a field
                // over a document of any size cannot afford to keep a second one.
                state->focus_mark = pyco::text::editor_undo_mark(state->document.editor);
                state->edited = false;
                state->focused = true;
            }
            bool changed = state->document.editor.buffer.version != before_version || event.cancelled;
            if (changed && !options.read_only)
            {
                state->text_hash = _write_back(state->document, text, capacity);
                state->edited = state->edited || !event.cancelled;
                event.changed = true;
            }
            if (edited.deactivated)
            {
                event.committed = state->edited; // once, on the way out, and only when something changed
                state->edited = false;
                state->focused = false;
            }
            event.activated = edited.activated;
            event.deactivated = edited.deactivated;
            return event;
        }
    } // namespace ui
} // namespace pyco
