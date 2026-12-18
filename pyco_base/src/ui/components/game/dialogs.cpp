// pyco_base/src/ui/components/game/dialogs.cpp - the family's two floating
// sheets.
//
// Both are the core's layers with the family's paint on them and nothing else new. The tooltip is
// a `tooltip` layer anchored to the element before it, with the same dwell and the same "a forced
// `hovered` scope shows one without a pointer" rule the tool family's has - a golden page and a
// gallery have no pointer, and that escape is the only way either can picture one. The dialog is
// a `modal` layer, so the blocking, the Tab trap and the Escape path are the core's.
//
// The **dimmer** is the one thing worth stating. A modal layer is already dimmed by the core with
// `theme_t::shadow`, so the family's own `game.dialog.dimmer` is a wash *over* that, and its flat
// default is therefore **nothing at all**: unskinned, the core's dim is the whole of it, and a
// game that wants only its skin's wash ships a theme whose `shadow` is transparent. One dimmer
// drawn twice would be the alternative, and a skin cannot subtract.
//
// East and Escape are the same key by the time they arrive here (the core maps a pad's east onto
// Escape), and the chord is declared on the sheet only while nothing is open on top of it, so a
// menu dismissed inside the dialog does not cancel the dialog.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        namespace game
        {
            constexpr const char *DIALOG_NAMESPACE = "ui.game.dialog"; // a dialog sits nowhere, so its name is not a path - the same rule ui::open_modal follows
            constexpr const char *DIALOG_SHEET = "sheet";
            constexpr const char *DIALOG_BACKDROP = "dimmer";
            constexpr const char *TOOLTIP_LAYER = "game tooltip";
            static const chord_t DIALOG_ESCAPE = {application::key_t::escape, 0};

            // ---- tooltip -------------------------------------------------------------------

            // The family's dwell is the tool family's (`_tooltip_dwell`, components/internal.h): the
            // press that puts it away until the pointer leaves, the forced `hovered` - with its own delay
            // and under a state kind of its own, so the two families' entries never meet.
            static state_kind_t _dwell_kind(builder_t builder)
            {
                return register_state(context(builder), "ui.game.tooltip", sizeof(_tooltip_dwell_t), alignof(_tooltip_dwell_t), state_lifetime_t::while_declared);
            }

            void tooltip(builder_t builder, const char *value, const tooltip_options_t &options, source_t source)
            {
                if (!value || !*value)
                {
                    return; // what lets every control pass its caller's tooltip through unguarded
                }
                element_t anchored = last(builder);
                uint64_t anchor = element_id(builder, anchored);
                if (!anchor)
                {
                    return;
                }
                uint64_t layer = child_id(anchor, TOOLTIP_LAYER);
                if (!_tooltip_dwell(builder, anchor, interaction(builder, anchored), _dwell_kind(builder), GAME_TOOLTIP_DELAY, source))
                {
                    return; // a layer nobody declares is closed by the next begin: the tooltip kind's own rule
                }
                const theme_t &tokens = theme(builder);
                _metrics_t metrics = _metrics(builder);
                float32_t arrow = tokens.tooltip_arrow; // the core draws it: only the solve knows the side the placement resolved to and where the anchor fell along it
                floating_options_t geometry = {};
                geometry.anchor_id = anchor;
                geometry.placement = {.side = options.side, .align = alignment_t::center, .gap = options.gap > 0.0f ? options.gap : GAME_TOOLTIP_GAP};
                geometry.arrow = arrow;
                if (!is_open(builder, layer))
                {
                    open(builder, layer, {.kind = layer_kind_t::tooltip, .anchor_id = anchor, .placement = geometry.placement, .arrow = arrow});
                }
                box_t sheet = {};
                sheet.id = TOOLTIP_LAYER;
                sheet.width = fit(0.0f, metrics.font_size * GAME_TOOLTIP_MEASURE_EM);
                sheet.direction = direction_t::column;
                sheet.gap = points(metrics.spacing_y);
                sheet.padding = edges(metrics.padding_x, metrics.spacing_y);
                sheet.style = _game_style(builder, options.style ? options.style : GAME_TOOLTIP, _flat_sheet(tokens, metrics, false));
                sheet.source = source;
                if (!begin_floating(builder, layer, sheet, geometry, source))
                {
                    return;
                }
                // fit rather than grow: the sheet is a fit box and a grow child inside one has
                // nothing to grow into. A fit child is held to the sheet's width, so the
                // line wraps where the sheet stops, and a word wider than it is broken inside it:
                // the library's tooltip's rule, a tooltip being where a name is read whole.
                game::label(builder, value, {.wrap = pyco::text::wrap_t::word_then_character}, source);
                end_floating(builder);
            }

            // ---- dialog --------------------------------------------------------------------

            static uint64_t _dialog_id(builder_t builder, const char *id) // under the frame's seed, as a modal's: a window's
            {
                return child_id(child_id(frame_seed(builder), DIALOG_NAMESPACE), id ? id : "");
            }

            void open_dialog(builder_t builder, const char *id, source_t source)
            {
                PYCO_UNUSED(source);
                open(builder, _dialog_id(builder, id), {.kind = layer_kind_t::modal});
            }

            bool is_dialog_open(builder_t builder, const char *id)
            {
                return is_open(builder, _dialog_id(builder, id));
            }

            bool begin_dialog(builder_t builder, const char *id, event_t *event, const dialog_options_t &options, source_t source)
            {
                if (event)
                {
                    *event = {};
                }
                uint64_t layer = _dialog_id(builder, id);
                vector2_t window = frame_size(builder);
                box_t root = {};
                root.id = "game dialog layer";
                root.width = fixed(window.x);
                root.height = fixed(window.y);
                root.align_x = alignment_t::center;
                root.align_y = alignment_t::center;
                if (!begin_floating(builder, layer, root, {}, source))
                {
                    return false;
                }
                const theme_t &tokens = theme(builder);
                _metrics_t metrics = _metrics(builder);

                // The family's own wash, over the core's. Its flat default is nothing, so an
                // unskinned dialog is dimmed exactly once - and it is an *item* when a press on
                // it means something, so the dismissal is read from the item's own report.
                style_t dimmer = _game_style(builder, options.dimmer_style ? options.dimmer_style : GAME_DIALOG_DIMMER, style_t{});
                box_t wash = {};
                wash.id = DIALOG_BACKDROP;
                wash.width = percent(1.0f);
                wash.height = percent(1.0f);
                wash.position = position_t::absolute;
                wash.style = dimmer;
                wash.source = source;
                if (options.dismiss_on_backdrop)
                {
                    item_t backdrop = item(builder, wash, {}, source);
                    if (backdrop.pressed)
                    {
                        close(builder, layer); // on the press, as every dismissal is
                    }
                }
                else if (_style_set(dimmer))
                {
                    box(builder, wash, source);
                }

                float32_t width = options.width > 0.0f ? options.width : metrics.font_size * GAME_DIALOG_MEASURE_EM;
                float32_t room = maximum(window.x - GAME_PANEL_PADDING * 2.0f, 0.0f);
                box_t sheet = {};
                sheet.id = DIALOG_SHEET;
                sheet.width = fixed(width < room ? width : room);
                sheet.height = fit(0.0f, maximum(window.y - GAME_PANEL_PADDING * 2.0f, 0.0f));
                sheet.direction = direction_t::column;
                sheet.gap = points(metrics.spacing_y);
                sheet.padding = edges(GAME_PANEL_PADDING);
                sheet.style = _game_style(builder, options.style ? options.style : GAME_DIALOG, _flat_sheet(tokens, metrics, true));
                sheet.source = source;
                item_options_t gesture = {};
                gesture.no_focus_ring = true;
                if (!options.keep_on_escape && is_innermost_layer(builder, layer))
                {
                    gesture.keys = &DIALOG_ESCAPE;
                    gesture.key_count = 1;
                }
                item_t sheet_item = begin_item(builder, sheet, gesture, source);
                // Escape and a press on the wash were decided above and by the core, which has
                // closed the layer already; this is what turns that into an answer the caller is
                // told about rather than a dialog quietly vanishing.
                bool cancelled = key(sheet_item, DIALOG_ESCAPE) || interaction(builder, child_id(layer, DIALOG_BACKDROP)).pressed;
                if (cancelled)
                {
                    close(builder, layer);
                }
                if (event)
                {
                    event->cancelled = cancelled;
                }
                if (options.title && *options.title)
                {
                    game::label(builder, options.title, {.style = GAME_TEXT_TITLE}, source);
                }
                return true;
            }

            void end_dialog(builder_t builder)
            {
                end_box(builder); // the sheet
                end_floating(builder);
            }
        } // namespace game
    } // namespace ui
} // namespace pyco
