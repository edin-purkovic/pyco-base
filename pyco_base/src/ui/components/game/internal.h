#pragma once
// pyco_base/src/ui/components/game/internal.h - what the game family's files share, and nothing
// else. Like the rest of `components/`, every file here is built on the
// **public** core - pyco_base.h - plus the tool family's own shared header for the resolved theme
// metrics, which is a reading of the tokens and not a back door. Nothing here reaches into the
// core's internal.h, and if a control needs something the core does not expose the core is given
// it as public API. A skinned button, a panel and a progress bar were written on pyco_base.h
// alone and needed nothing, which is what makes this family the check that the core is enough.
//
// The whole family draws by one rule, and it is `_game_face` below: ask the named style for all
// five states, fall through to a flat default built from the tool tokens when the skin says
// nothing about that name, and blend the five through the core's own state weights. A control
// is therefore the name it asks for plus what it puts inside the box.

#include "../internal.h"

namespace pyco
{
    namespace ui
    {
        namespace game
        {
            // ---- the family's own measures ---------------------------------------------
            // Points, and all of them derived from the theme's control height so that a game
            // screen scales with `theme_t::control_height` exactly as a tool screen does.
            constexpr float32_t GAME_PRESSED_OFFSET = 2.0f;       // the lip: how far a button's content travels between rest and held, measured at three scales
            constexpr float32_t GAME_CURSOR_WIDTH = 12.0f;        // the gutter a list reserves for its cursor mark
            constexpr float32_t GAME_BANNER_HEIGHT_FACTOR = 1.5f; // a banner's height, of the control height: it carries a heading and its art has tall ends
            constexpr float32_t GAME_PADDING_FACTOR = 1.75f;      // a game control breathes wider than an input frame, as a tool button does
            constexpr float32_t GAME_PANEL_PADDING = 12.0f;       // inside a panel, before anything scales it
            constexpr float32_t GAME_TRACK_FACTOR = 0.5f;         // a track's thickness, of the control height
            constexpr float32_t GAME_DIALOG_MEASURE_EM = 24.0f;   // a dialog's width in ems when the caller names none
            constexpr float32_t GAME_TOOLTIP_MEASURE_EM = 22.0f;
            constexpr float32_t GAME_TOOLTIP_GAP = 6.0f;
            constexpr float64_t GAME_TOOLTIP_DELAY = 0.4;      // seconds the pointer rests on the anchor first
            constexpr float32_t GAME_GHOST_DURATION = 0.7f;    // seconds a progress ghost takes to catch a drop
            constexpr float32_t GAME_COUNTER_DURATION = 0.45f; // seconds a counter takes to reach its value
            constexpr float32_t GAME_SPRITE_RATE = 12.0f;      // frames a second, when an animation names none
            constexpr float32_t GAME_PULSE_RATE = 2.0f;        // cycles a second, when a bar names none
            constexpr float32_t GAME_PULSE_DEPTH = 0.45f;      // how much of the fill's alpha the pulse takes at its trough
            constexpr float32_t GAME_FOCUS_OUTLINE = 2.0f;     // the flat default's focused face: a filled outline, never the theme's ring
            constexpr float32_t GAME_DISABLED_ALPHA = 0.45f;
            constexpr float32_t GAME_SLOT_INSET = 0.125f;    // of a slot's side: the room round its picture
            constexpr float32_t GAME_COUNT_PADDING = 0.25f;  // of the theme's horizontal padding: the room either side of a slot's count on its plate
            constexpr float32_t GAME_CARRIED_ALPHA = 0.35f;  // the picture left in the slot a drag in flight came from: gone from here, and not gone
            constexpr float32_t GAME_HAND_OPACITY = 0.95f;   // the hand over something that would take what it carries
            constexpr float32_t GAME_HAND_IDLE_ALPHA = 0.6f; // ... and of that, where nothing under it would
            constexpr float32_t GAME_HAND_OVERLAP = 0.5f;    // of the hand's own size: how far, on the cursor's slot, it stands down into the slot's top
            // **A sprite's rate at most**, frames a second. A step is found by comparing `started + k *
            // period` with the clock in float64, which holds only while a period is far above a float64's step at the
            // clock: below it the two correcting walks take a step for every float64 step it falls short - about 1e14 on
            // the first frame at 1e30 a second - and at a period of 0, an infinity's, they never end. A millisecond is about
            // a thousand of float64's steps (2^-20 s, under a microsecond) until the clock passes 2^32 s, 136 years.
            constexpr float32_t GAME_SPRITE_RATE_MAXIMUM = 1000.0f;

            // The names, fixed and documented in docs/ui.md - the whole contract between a skin
            // and the family. A control takes the caller's `style` when it is set and one of
            // these otherwise, and a variant is the base name plus a suffix (`.checked`,
            // `.selected`), built by `_variant` so the two halves of a control cannot drift.
            constexpr const char *GAME_PANEL = "game.panel";
            constexpr const char *GAME_PANEL_INSET = "game.panel.inset";
            constexpr const char *GAME_BUTTON = "game.button";
            constexpr const char *GAME_BUTTON_PRIMARY = "game.button.primary";
            constexpr const char *GAME_TOGGLE = "game.toggle";
            constexpr const char *GAME_SLIDER_TRACK = "game.slider.track";
            constexpr const char *GAME_SLIDER_FILL = "game.slider.fill";
            constexpr const char *GAME_SLIDER_HANDLE = "game.slider.handle";
            constexpr const char *GAME_PROGRESS_TRACK = "game.progress.track";
            constexpr const char *GAME_PROGRESS_FILL = "game.progress.fill";
            constexpr const char *GAME_PROGRESS_GHOST = "game.progress.ghost";
            constexpr const char *GAME_LIST_ROW = "game.list.row";
            constexpr const char *GAME_LIST_CURSOR = "game.list.cursor";
            constexpr const char *GAME_TAB = "game.tab";
            constexpr const char *GAME_SLOT = "game.slot";
            constexpr const char *GAME_SLOT_COUNT = "game.slot.count";
            constexpr const char *GAME_HAND = "game.hand";
            constexpr const char *GAME_BANNER = "game.banner";
            constexpr const char *GAME_TOOLTIP = "game.tooltip";
            constexpr const char *GAME_DIALOG = "game.dialog";
            constexpr const char *GAME_DIALOG_DIMMER = "game.dialog.dimmer";
            constexpr const char *GAME_TEXT = "game.text";
            constexpr const char *GAME_TEXT_TITLE = "game.text.title";

            // The family's own flavour of a drag from a slot, beside the game's: what the slot
            // showed when its thing was picked up, which is what the hand draws (slots.cpp).
            inline constexpr application::format_name_t GAME_SLOT_FORMAT = application::own_format("game-slot");

            constexpr const char *SUFFIX_CHECKED = ".checked";
            constexpr const char *SUFFIX_SELECTED = ".selected";

            // Is this the name whose flat default is the accent one? **The whole name, never a
            // suffix.** A flat default is what a name the theme says *nothing* about falls through
            // to, so deciding which one by a substring makes a caller's own unrelated style -
            // `hud.primary.face` - silently accent-colored, and a caller cannot see why. The
            // family's contract is the fixed table: a caller that wants the primary flat default
            // names it, and one that wants its own look skins it, which is the whole point.
            bool _primary_button(const char *name);

            // "game.toggle" + ".checked" in the builder's arena. A variant is never spelled out
            // twice: a caller that renames the base renames both halves with it.
            const char *_variant(builder_t builder, const char *name, const char *suffix);

            // Does the theme say anything at all about this name? A first cut asked
            // `fill.kind == unset`, which is right for a face and wrong for `game.text`, whose
            // whole content is the inherited fields - so the question is asked of every field a
            // skin can set rather than of the fill alone.
            bool _style_set(const style_t &style);

            // **A game control's state is not the core's resolved one.** `item_t::state` answers
            // `focused` only under `show_focus`, so a click clears it - right for a tool, where
            // the ring belongs to a keyboard user, and unusable for a game, whose cursor *is*
            // the focus. So: a forced state (the box's own, else the scope's), then disabled,
            // then held, hovered, and `item_t::focused` alone.
            control_state_t _game_state(builder_t builder, const box_t &box, const item_t &resolved);

            // The rule the whole family draws by. `fallback` is CONTROL_STATE_COUNT long and
            // indexed as state_blend_t::weight is ((uint32_t)control_state_t - 1).
            struct _game_face_t
            {
                style_t style;       // what the box is drawn with
                state_blend_t blend; // and the weights behind it: what the lip is weighted by
                bool skinned;        // the theme named this style; false = the flat default
            };
            _game_face_t _game_face(builder_t builder, uint64_t id, const char *name, control_state_t state, const style_t *fallback);
            // The one-state form, for the slots whose only state is `normal` - a panel, a
            // track, a cursor mark, a sheet.
            style_t _game_style(builder_t builder, const char *name, const style_t &fallback);

            // ---- the flat defaults ------------------------------------------------------
            // A game control with no skin is a tool button's colors in a game button's shape:
            // square corners, and the focused state a filled outline rather than the theme's
            // ring. Unskinned is a real look and not an error, which is what lets half of
            // `game_page` be drawn with no asset at all.
            void _flat_button(const theme_t &tokens, const _metrics_t &metrics, bool primary, style_t *by_state);
            void _flat_toggle(const theme_t &tokens, const _metrics_t &metrics, bool checked, style_t *by_state);
            void _flat_handle(const theme_t &tokens, const _metrics_t &metrics, style_t *by_state);
            void _flat_row(const theme_t &tokens, const _metrics_t &metrics, style_t *by_state);
            void _flat_tab(const theme_t &tokens, const _metrics_t &metrics, bool selected, style_t *by_state);
            void _flat_slot(const theme_t &tokens, const _metrics_t &metrics, style_t *by_state);
            style_t _flat_count(const theme_t &tokens, const _metrics_t &metrics); // the plate a slot's count stands on
            style_t _flat_panel(const theme_t &tokens, const _metrics_t &metrics);
            style_t _flat_inset(const theme_t &tokens, const _metrics_t &metrics);
            style_t _flat_fill(const theme_t &tokens, const _metrics_t &metrics);  // a slider's and a progress bar's filled part
            style_t _flat_ghost(const theme_t &tokens, const _metrics_t &metrics); // what a fall leaves behind it
            style_t _flat_cursor(const theme_t &tokens, const _metrics_t &metrics);
            style_t _flat_banner(const theme_t &tokens, const _metrics_t &metrics);
            style_t _flat_sheet(const theme_t &tokens, const _metrics_t &metrics, bool dialog); // a tooltip's and a dialog's
            style_t _flat_text(const theme_t &tokens, const _metrics_t &metrics, bool title);

            // ---- what every control repeats ---------------------------------------------
            bool _edges_set(const edges_t &edges);                     // the twin of the tool family's `_extent_unset`, for the edges a container's options carry
            float32_t _game_height(builder_t builder);                 // the family's control height, in points
            paint_t _game_sprite(builder_t builder, const char *name); // "sheet/name" through the registered sheets; paint_t{} and no error() on a miss, as sprite_paint is
            // The content row inside a face, carrying the lip: two paddings summing to `lip`,
            // the top one weighted by the active state. Opens a box the caller closes.
            void _begin_content(builder_t builder, const _game_face_t &face, float32_t lip, float32_t padding_x, source_t source);
            // The icon half of a label row, whichever of the two forms the caller used.
            void _content_mark(builder_t builder, const char *sprite, const shapes::figure_set_t *figures, uint32_t figure, source_t source);
            // The family's label, drawn in whatever the face folded into the scope.
            void _content_label(builder_t builder, const char *visible, source_t source);
        } // namespace game
    } // namespace ui
} // namespace pyco
