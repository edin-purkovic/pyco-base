// pyco_base/src/ui/components/modals.cpp - modals and dialogs.
//
// A modal is a `modal`-kind floating layer, and the kind carries most of it: the core blocks hit
// testing beneath it, dims the frame with the theme's shadow, takes the keyboard to the layer's
// first tab stop, traps Tab inside it, and never closes it by itself - which is the whole point,
// because a dialog asks a question and dismissing it *is* an answer.
//
// The layer's root is the **window**, not the sheet. Three things fall out of that, and each of
// them was a piece of hand-work in the imgui version: the sheet is centred with plain alignment
// rather than by a placement rule; its maximum height is written down (the window less a margin)
// instead of being a cap the placement discovers; and the dimmed page behind it is an item, so
// `dismiss_on_backdrop` is a press like any other press instead of "the pointer is not over the
// window imgui thinks is hovered".
//
// Escape and Enter are declared on the sheet, and only while nothing is open on top of it -
// `is_innermost_layer`. A chord declared on an item is routed before the core dismisses a layer,
// and the routing walks *out* of the layer the focused element is in, so a dialog that declared
// Escape unconditionally would cancel itself when a menu opened inside it was dismissed. That one
// question replaces `_modal_owns_keys`, the dismissed flag in the modal window's imgui storage,
// and the OpenPopupStack / BeginPopupStack arithmetic behind both.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        constexpr float32_t MODAL_MEASURE_EM = 23.0f;      // the default width: about 46 characters, the measure copy is readable at
        constexpr float32_t MODAL_PADDING_FACTOR = 1.75f;  // a dialog breathes more than a control does
        constexpr float32_t MODAL_BARE_EDGE_ALPHA = 0.35f; // of `border`: a bare sheet's edge where the theme's chrome is flush
        constexpr float32_t MODAL_MARGIN = 24.0f;          // points of the window kept clear, so a tall dialog scrolls rather than touching the edges
        constexpr float32_t MODAL_SHADOW_BLUR = 32.0f;     //
        constexpr float32_t MODAL_SHADOW_OFFSET = 8.0f;    //
        constexpr const char *MODAL_SHEET_NAME = "modal";  // the sheet, under the layer's id: what dialog_buttons asks about
        constexpr const char *MODAL_BACKDROP_NAME = "backdrop";
        constexpr const char *PROMPT_FIELD_LABEL = "##prompt"; // draws no label: the dialog's message is the label
        constexpr const char *MODAL_NAMESPACE = "ui.modal";    // the seed every modal name hangs off

        // A modal is named in the **frame**, not in the tree. Every other id here is the hash
        // of its path, because every other thing an id names sits somewhere: a control is where
        // it is declared and a popup is anchored to the control it was opened after, so the two
        // calls are written side by side and the path is what tells two rows of a list apart. A
        // modal sits nowhere - its root is the window - and the two calls are never side by
        // side: the button that opens it is in a row, a toolbar, a menu, and the dialog is
        // declared at the end of the function, outside all of them. A path-relative name turns
        // that ordinary shape into a layer opened under one id and declared under another,
        // which the core then closes for want of anyone declaring it: a dialog that never
        // appears, with nothing said. Frame-global, the same shape works, and the case a path
        // would have separated - one component used twice, each with its own "delete?" - now
        // collides on one id, which is a duplicate_id diagnostic the moment both are open. A
        // silent nothing becomes a loud something, which is the right way round.
        //
        // The seed is a namespace of its own so that a modal's name can never collide with a
        // box declared at the top of a frame, and it is arithmetic on child_id - the public
        // rule for "the id a child of this would get", asked here about a parent that is not an
        // element at all. Under the frame's seed, since a modal is a window's: two windows of a
        // share group showing a modal of one name are showing two.
        static uint64_t _modal_id(builder_t builder, const char *id)
        {
            return child_id(child_id(frame_seed(builder), MODAL_NAMESPACE), id ? id : "");
        }

        // Declared on the sheet so that they route from whatever inside it has the keyboard.
        // Enter is not "the accept button's": a focused button activates on Enter before the
        // walk reaches an ancestor, which is exactly right - Enter on a focused Cancel cancels.
        constexpr uint32_t MODAL_CHORD_COUNT = 3;
        static const chord_t MODAL_CHORDS[MODAL_CHORD_COUNT] = {
            {application::key_t::escape, 0},
            {application::key_t::enter, 0},
            {application::key_t::keypad_enter, 0},
        };

        void open_modal(builder_t builder, const char *id, source_t source)
        {
            PYCO_UNUSED(source);
            open(builder, _modal_id(builder, id), {.kind = layer_kind_t::modal});
        }

        bool is_modal_open(builder_t builder, const char *id)
        {
            return is_open(builder, _modal_id(builder, id));
        }

        void close_modal(builder_t builder)
        {
            uint64_t layer = current_layer(builder);
            if (layer)
            {
                close(builder, layer);
            }
        }

        bool begin_modal(builder_t builder, const char *id, const modal_t &modal, source_t source)
        {
            uint64_t layer = _modal_id(builder, id);
            vector2_t window = frame_size(builder);
            box_t root = {};
            root.id = "modal layer"; // the element's name only: begin_floating gives the root the layer's id
            root.width = fixed(window.x);
            root.height = fixed(window.y);
            root.align_x = alignment_t::center;
            root.align_y = alignment_t::center;
            if (!begin_floating(builder, layer, root, {}, source))
            {
                return false;
            }

            // The dimmed page, as an item, and only when a press on it means something - so
            // that dialog_buttons can read "was it dismissed" from the item's own report
            // instead of being told. Declared first: every item in the sheet sits over it,
            // since the hit is the last declared element whose rectangle contains the pointer.
            if (modal.dismiss_on_backdrop)
            {
                item_t backdrop = item(builder, {.id = MODAL_BACKDROP_NAME, .width = percent(1.0f), .height = percent(1.0f), .position = position_t::absolute}, {}, source);
                if (backdrop.pressed)
                {
                    close(builder, layer); // on the press, as every dismissal is: a drag begun inside the dialog and let go outside it is not one
                }
            }

            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            // **A bare sheet is chrome** (modal_t::bare): its edge is the chrome's - `chrome_border` where the theme draws
            // its chrome's edges; where its chrome is flush, `border` at MODAL_BARE_EDGE_ALPHA, a line that still parts the
            // sheet from the dimmed page and is quiet enough for a flat theme. It keeps that edge's width alone for its
            // padding, so a filled child at its edge never covers it.
            color_t edge = tokens.border;
            if (modal.bare)
            {
                edge = tokens.chrome_border.a > 0.0f ? tokens.chrome_border : _fade(tokens.border, MODAL_BARE_EDGE_ALPHA);
            }
            float32_t border = maximum(metrics.border_width, 1.0f);
            float32_t padding = modal.bare ? border : metrics.padding_x * MODAL_PADDING_FACTOR;
            float32_t width = modal.width > 0.0f ? modal.width : metrics.font_size * MODAL_MEASURE_EM;
            float32_t room = window.x - MODAL_MARGIN * 2.0f;
            box_t sheet = {};
            sheet.id = MODAL_SHEET_NAME;
            sheet.width = fixed(width < room ? width : maximum(room, 0.0f));
            sheet.height = fit(0.0f, maximum(window.y - MODAL_MARGIN * 2.0f, 0.0f)); // too tall for the window and it scrolls
            sheet.direction = direction_t::column;
            sheet.gap = points(modal.bare ? 0.0f : metrics.spacing_y);
            sheet.padding = edges(padding);
            sheet.overflow = overflow_t::scroll_y;
            sheet.scrollbars = true;
            sheet.style.fill = solid(modal.bare ? tokens.background : tokens.background_raised);
            sheet.style.border = solid(edge);
            sheet.style.border_width = points(border);
            sheet.style.corner_radius = corners(metrics.corner_radius_large);
            if (tokens.shadow.a > 0.0f)
            {
                sheet.style.shadow = {.blur = points(MODAL_SHADOW_BLUR), .offset = {0.0f, MODAL_SHADOW_OFFSET}, .color = tokens.shadow};
            }
            item_options_t keys = {};
            if (is_innermost_layer(builder, layer))
            {
                keys.keys = MODAL_CHORDS;
                keys.key_count = MODAL_CHORD_COUNT;
            }
            keys.no_focus_ring = true; // the sheet is the frame around the dialog, never the thing focus is shown on
            item_t taken = begin_item(builder, sheet, keys, source);
            if (key(taken, MODAL_CHORDS[0]))
            {
                close(builder, layer);
            }

            // Shown whole: a title names nothing - the modal is named by its own name - so a "##" in it is a
            // person's text, "Save changes to a##b.txt?", never a marker.
            const char *title = modal.title && !modal.bare ? modal.title : ""; // a bare sheet's content is all the caller's
            if (*title)
            {
                heading(builder, title, {.padding = {.top = points(0.0f)}}, source); // a heading's own space above it is the sheet's padding here
                // `border`, never `divider`: divider is every preset's background_recessed
                // value so that a splitter melts into the chrome strips, and this rule sits on
                // background_raised - seven values off white on the light presets, which is no
                // rule at all. The same reason a menu's rule uses it.
                box(builder, {.width = grow(), .height = fixed(pixels(1.0f)), .style = {.fill = solid(tokens.border)}, .source = source}, source);
            }
            return true;
        }

        void end_modal(builder_t builder)
        {
            end_box(builder);      // the sheet
            end_floating(builder); // the layer
        }

        // ---- the dialogs -------------------------------------------------------------------

        dialog_result_t dialog_buttons(builder_t builder, const char *accept_label, const char *cancel_label, button_kind_t accept_kind, source_t source)
        {
            uint64_t layer = current_layer(builder);
            uint64_t sheet = child_id(layer, MODAL_SHEET_NAME);
            item_t modal_item = interaction(builder, sheet);
            _metrics_t metrics = _metrics(builder);
            // A null label is the default one; "" is how a caller leaves a button out.
            accept_label = accept_label ? accept_label : "OK";
            cancel_label = cancel_label ? cancel_label : "Cancel";
            bool has_accept = accept_label[0] != 0;
            bool has_cancel = cancel_label[0] != 0;

            spacer(builder, metrics.spacing_y);
            // Laid out from the trailing edge: the primary action is the last thing in the
            // dialog, where the eye ends up and where every desktop convention puts it.
            begin_box(builder, {.id = "dialog buttons", .width = grow(), .direction = direction_t::row, .gap = points(metrics.spacing_x), .align_x = alignment_t::end}, source);
            bool cancelled = has_cancel && button(builder, cancel_label, {.kind = button_kind_t::secondary, .source = source}, source);
            uint64_t accept_id = has_accept ? id(builder, accept_label) : 0;
            bool accepted = has_accept && button(builder, accept_label, {.kind = accept_kind, .source = source}, source);
            end_box(builder);

            // The primary action answers the keyboard when there is nothing better to give it
            // to, so a dialog with only buttons in it answers Return straight away. A **weak**
            // request: it lands only if nothing asked outright this frame and nothing holds the
            // keyboard, so a field in the dialog wins whatever order the two were declared in -
            // which is the only order a caller can write, since the row comes last.
            if (accept_id)
            {
                focus_default(builder, accept_id);
            }

            if (has_accept && (key(modal_item, MODAL_CHORDS[1]) || key(modal_item, MODAL_CHORDS[2])))
            {
                accepted = true;
            }
            // Escape and a press on the dimmed page were decided in begin_modal, which has
            // closed the layer already; this is what turns that into an answer the caller is
            // told about rather than a dialog quietly vanishing.
            if (key(modal_item, MODAL_CHORDS[0]) || interaction(builder, child_id(layer, MODAL_BACKDROP_NAME)).pressed)
            {
                cancelled = true;
            }
            if (accepted)
            {
                close(builder, layer);
                return dialog_result_t::accepted;
            }
            if (cancelled)
            {
                close(builder, layer);
                return dialog_result_t::cancelled;
            }
            return dialog_result_t::none;
        }

        dialog_result_t confirm_dialog(builder_t builder, const char *id, const dialog_t &dialog, source_t source)
        {
            dialog_result_t result = dialog_result_t::none;
            if (begin_modal(builder, id, {.title = dialog.title, .width = dialog.width, .dismiss_on_backdrop = dialog.dismiss_on_backdrop}, source))
            {
                if (dialog.message && dialog.message[0] != 0)
                {
                    text_wrapped(builder, dialog.message, {}, source);
                }
                result = dialog_buttons(builder, dialog.accept_label, dialog.cancel_label, dialog.accept_kind, source);
                end_modal(builder);
            }
            return result;
        }

        dialog_result_t prompt_dialog(builder_t builder, const char *id, const dialog_t &dialog, char *text, size_t capacity, source_t source)
        {
            if (!text || capacity == 0)
            {
                set_error("ui::prompt_dialog: a text buffer is required");
                return dialog_result_t::none;
            }
            dialog_result_t result = dialog_result_t::none;
            if (begin_modal(builder, id, {.title = dialog.title, .width = dialog.width, .dismiss_on_backdrop = dialog.dismiss_on_backdrop}, source))
            {
                if (dialog.message && dialog.message[0] != 0)
                {
                    text_wrapped(builder, dialog.message, {}, source);
                }
                // The frame carries the look and the element inside it carries the keyboard,
                // so what is focused is the field's value element - child_id, the same
                // question a field's own frame asks about it.
                field_event_t event = text_field(builder, PROMPT_FIELD_LABEL, text, capacity,
                                                 {.select_all_on_focus = true, .auto_focus = true, .source = source}, source);
                result = dialog_buttons(builder, dialog.accept_label, dialog.cancel_label,
                                        dialog.accept_kind == button_kind_t::secondary ? button_kind_t::primary : dialog.accept_kind, source);
                if (event.committed && result == dialog_result_t::none)
                {
                    close_modal(builder); // Enter committed in the field, before the row saw it
                    result = dialog_result_t::accepted;
                }
                end_modal(builder);
            }
            return result;
        }
    } // namespace ui
} // namespace pyco
