// pyco_base/src/ui/components/game/faces.cpp - the one rule the whole family
// draws by, and the flat defaults it falls through to.
//
// A control here is the *name* it asks for plus what it puts inside the box. `_game_face` asks
// the named style for all five states, falls through to a flat default built from the tool
// tokens when the theme says nothing about that name, and blends the five through the core's own
// state weights - so a skinned button ramps into its hover tint exactly as a tool button ramps
// into its hover fill, and neither the core nor the theme learns what a game is.
//
// Two things here are the family's own and neither is a preference.
//
// **The state is derived, not read.** `item_t::state` answers `focused` only when the keyboard
// put the focus there (`show_focus`), which is right for a tool - the ring belongs to a keyboard
// user and a click must not raise it - and unusable for a game, whose cursor *is* the focus: a
// pause menu whose cursor vanished the moment somebody clicked a row could not be driven from a
// pad at all. So `_game_state` asks the forced state, then disabled, held, hovered, and
// `item_t::focused` on its own.
//
// **Unskinned is a real look.** The flat default is a tool button's colors in a game button's
// shape - square corners, and a focused face that is a filled outline rather than the theme's
// ring - so the family works with no asset, headlessly and in the `nographics` build, and half
// of `game_page` is drawn from nothing but the tokens.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        namespace game
        {
            const char *_variant(builder_t builder, const char *name, const char *suffix)
            {
                return format(builder, "%s%s", name ? name : "", suffix ? suffix : "");
            }

            bool _primary_button(const char *name)
            {
                return name && strcmp(name, GAME_BUTTON_PRIMARY) == 0;
            }

            bool _style_set(const style_t &style)
            {
                if (style.fill.kind != paint_kind_t::unset || style.border.kind != paint_kind_t::unset || style.text.kind != paint_kind_t::unset)
                {
                    return true;
                }
                if (style.border_width.set || style.font_size.set || style.icon_size.set || style.opacity.set)
                {
                    return true;
                }
                if (style.corner_radius.top_left.set || style.corner_radius.top_right.set || style.corner_radius.bottom_right.set || style.corner_radius.bottom_left.set)
                {
                    return true;
                }
                return handle_is_valid(style.face.handle) || style.shadow.color.a > 0.0f;
            }

            control_state_t _game_state(builder_t builder, const box_t &box, const item_t &resolved)
            {
                scope_t inherited = scope(builder);
                control_state_t forced = box.forced_state != control_state_t::automatic ? box.forced_state : inherited.forced_state;
                if (forced != control_state_t::automatic)
                {
                    return forced;
                }
                if (box.disabled || inherited.disabled)
                {
                    return control_state_t::disabled;
                }
                if (resolved.held)
                {
                    return control_state_t::active;
                }
                if (resolved.hovered)
                {
                    return control_state_t::hovered;
                }
                // The one line this whole file is about: the *focus*, not the core's
                // `show_focus` reading of it.
                if (resolved.focused)
                {
                    return control_state_t::focused;
                }
                return control_state_t::normal;
            }

            _game_face_t _game_face(builder_t builder, uint64_t id, const char *name, control_state_t state, const style_t *fallback)
            {
                context_t owner = context(builder);
                style_t faces[CONTROL_STATE_COUNT];
                for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
                {
                    faces[index] = theme_style(owner, name, (control_state_t)(index + 1));
                }
                _game_face_t face = {};
                face.skinned = _style_set(faces[0]);
                if (!face.skinned && fallback)
                {
                    for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
                    {
                        faces[index] = fallback[index];
                    }
                }
                face.blend = animated_state(builder, id, state);
                uint32_t settled = (uint32_t)face.blend.state;
                // A settled blend is the state's own style, which is also what keeps every
                // golden page still: with motion off every frame is settled.
                face.style = face.blend.settled && settled >= 1 && settled <= CONTROL_STATE_COUNT ? faces[settled - 1] : blend_style(face.blend, faces);
                return face;
            }

            style_t _game_style(builder_t builder, const char *name, const style_t &fallback)
            {
                style_t named = theme_style(context(builder), name, control_state_t::normal);
                return _style_set(named) ? named : fallback;
            }

            // ---- the flat defaults ------------------------------------------------------

            static color_t _fade_alpha(color_t color, float32_t alpha)
            {
                color.a *= alpha;
                return color;
            }

            // The shape every flat face shares: square corners, no rounding, and a border only
            // where the token says there is one. The focused face carries the outline that
            // stands in for the ring the family refuses.
            static void _flat_shape(style_t *style, const _metrics_t &metrics, color_t fill, color_t border, color_t label)
            {
                // **From `style_t{}` and not from whatever was there.** A caller builds its five
                // faces on the stack, so a builder that only wrote the fields it cares about would
                // leave `face`, `font_size` and `opacity` as stack garbage - and those are the
                // *inherited* fields, so the garbage reaches every label inside the control
                // through the scope. It presents as text that measures to nothing on some frames
                // and not others, which is the worst shape an uninitialised read can take.
                *style = style_t{};
                style->fill = solid(fill);
                style->border = border.a > 0.0f ? solid(border) : paint_t{};
                style->border_width = border.a > 0.0f ? points(metrics.border_width) : length_t{};
                style->corner_radius = corners(0.0f);
                style->text = solid(label);
            }

            void _flat_button(const theme_t &tokens, const _metrics_t &metrics, bool primary, style_t *by_state)
            {
                color_t rest = primary ? tokens.accent : tokens.button_surface;
                color_t hovered = primary ? tokens.accent_hovered : tokens.button_surface_hovered;
                color_t active = primary ? tokens.accent_active : tokens.button_surface_active;
                color_t label = primary ? tokens.text_on_accent : tokens.text_on_button_surface;
                _flat_shape(&by_state[0], metrics, rest, tokens.border, label);
                _flat_shape(&by_state[1], metrics, hovered, tokens.border, label);
                _flat_shape(&by_state[2], metrics, active, tokens.border, label);
                _flat_shape(&by_state[3], metrics, hovered, tokens.accent, label);
                by_state[3].border_width = points(GAME_FOCUS_OUTLINE); // the cursor, drawn as the control itself rather than as a ring around it
                _flat_shape(&by_state[4], metrics, _fade_alpha(rest, GAME_DISABLED_ALPHA), _fade_alpha(tokens.border, GAME_DISABLED_ALPHA), tokens.text_disabled);
            }

            // **A toggle's words are beside its face, not on it.** The face is the square, and the
            // one text a toggle draws is its label, which stands next to the square on whatever the
            // toggle stands on - a panel, the page - so it is the theme's `text`, checked or not.
            // It was `text_on_accent` while checked, the color for words *on* the accent, which
            // the flat square carries none of: white beside a blue square on both light presets,
            // a label that vanished the moment its toggle was switched on. (A skin that says a
            // text color for `game.toggle.checked` is obeyed as it always was.)
            void _flat_toggle(const theme_t &tokens, const _metrics_t &metrics, bool checked, style_t *by_state)
            {
                color_t rest = checked ? tokens.accent : tokens.surface;
                color_t hovered = checked ? tokens.accent_hovered : tokens.surface_hovered;
                color_t active = checked ? tokens.accent_active : tokens.surface_active;
                color_t label = tokens.text;
                _flat_shape(&by_state[0], metrics, rest, tokens.border, label);
                _flat_shape(&by_state[1], metrics, hovered, tokens.border, label);
                _flat_shape(&by_state[2], metrics, active, tokens.border, label);
                _flat_shape(&by_state[3], metrics, hovered, tokens.accent, label);
                by_state[3].border_width = points(GAME_FOCUS_OUTLINE);
                _flat_shape(&by_state[4], metrics, _fade_alpha(rest, GAME_DISABLED_ALPHA), _fade_alpha(tokens.border, GAME_DISABLED_ALPHA), tokens.text_disabled);
            }

            void _flat_handle(const theme_t &tokens, const _metrics_t &metrics, style_t *by_state)
            {
                _flat_button(tokens, metrics, false, by_state);
            }

            void _flat_row(const theme_t &tokens, const _metrics_t &metrics, style_t *by_state)
            {
                // A row at rest paints nothing: the well behind it is the list's. Focused, it
                // is filled in the accent, because in a game the focused row **is** the cursor.
                _flat_shape(&by_state[0], metrics, color_t{}, color_t{}, tokens.text);
                _flat_shape(&by_state[1], metrics, tokens.surface_hovered, color_t{}, tokens.text);
                _flat_shape(&by_state[2], metrics, tokens.surface_active, color_t{}, tokens.text);
                _flat_shape(&by_state[3], metrics, tokens.accent, color_t{}, tokens.text_on_accent);
                _flat_shape(&by_state[4], metrics, color_t{}, color_t{}, tokens.text_disabled);
            }

            void _flat_tab(const theme_t &tokens, const _metrics_t &metrics, bool selected, style_t *by_state)
            {
                if (selected)
                {
                    _flat_button(tokens, metrics, true, by_state);
                    return;
                }
                _flat_shape(&by_state[0], metrics, tokens.background_recessed, tokens.border, tokens.text_muted);
                _flat_shape(&by_state[1], metrics, tokens.surface_hovered, tokens.border, tokens.text);
                _flat_shape(&by_state[2], metrics, tokens.surface_active, tokens.border, tokens.text);
                _flat_shape(&by_state[3], metrics, tokens.surface_hovered, tokens.accent, tokens.text);
                by_state[3].border_width = points(GAME_FOCUS_OUTLINE);
                _flat_shape(&by_state[4], metrics, _fade_alpha(tokens.background_recessed, GAME_DISABLED_ALPHA), color_t{}, tokens.text_disabled);
            }

            // **A panel has to be distinguishable from what it sits on, and neither its fill nor
            // its outline can be relied on alone.** `background_raised` *is* the page color on
            // the library's own default preset and on both light ones, and `border_width` is 0 on
            // the two presets whose controls are flat - so a panel taking both from the tokens
            // comes out invisible on the preset the library opens in. The outline is therefore at
            // least one point here, exactly as `_flat_sheet`'s is and for the same reason. A
            // button needs no such rule: its fill is a control color and never the ground - which
            // is a theme's to keep true, and every preset is held to it (`test_ui_theme_presets`:
            // a control at rest is not the ground it stands on). So where the family's flat faces
            // are measured against their grounds there is no exception, and no rule here stands
            // in for a palette's.
            // **A count reads whatever picture it stands over**, so it stands on a plate of its
            // own and never on the picture: the slot's resting ground, **opaque** - a see-through
            // one is as readable as the picture under it is dark - with the theme's text on it,
            // the pair a slot at rest is drawn in. A corner cut out of the picture, and on an
            // empty corner of a slot at rest nothing but the digits.
            style_t _flat_count(const theme_t &tokens, const _metrics_t &metrics)
            {
                style_t style = {};
                _flat_shape(&style, metrics, tokens.background_recessed, color_t{}, tokens.text);
                return style;
            }

            // **An inset the page does not swallow**, as the inset panel is: the recessed ground
            // with an outline never thinner than a pixel - `background_recessed` is the page's own
            // color on some presets and `border_width` is 0 on the flat ones, and a slot drawn
            // from both alone is an empty square nobody can see. Under the pointer and held it is
            // a control's plate, and under a drag it takes it wears that hovered plate; the
            // cursor is the accent's outline, drawn as the slot itself.
            void _flat_slot(const theme_t &tokens, const _metrics_t &metrics, style_t *by_state)
            {
                _flat_shape(&by_state[0], metrics, tokens.background_recessed, tokens.border, tokens.text);
                _flat_shape(&by_state[1], metrics, tokens.button_surface_hovered, tokens.border, tokens.text_on_button_surface);
                _flat_shape(&by_state[2], metrics, tokens.button_surface_active, tokens.border, tokens.text_on_button_surface);
                _flat_shape(&by_state[3], metrics, tokens.background_recessed, tokens.accent, tokens.text);
                _flat_shape(&by_state[4], metrics, _fade_alpha(tokens.background_recessed, GAME_DISABLED_ALPHA), _fade_alpha(tokens.border, GAME_DISABLED_ALPHA), tokens.text_disabled);
                for (uint32_t state = 0; state < CONTROL_STATE_COUNT; state++)
                {
                    by_state[state].border_width = points(maximum(metrics.border_width, 1.0f));
                }
                by_state[3].border_width = points(GAME_FOCUS_OUTLINE);
            }

            style_t _flat_panel(const theme_t &tokens, const _metrics_t &metrics)
            {
                style_t style = {};
                _flat_shape(&style, metrics, tokens.background_raised, tokens.border, tokens.text);
                style.border_width = points(maximum(metrics.border_width, 1.0f));
                style.text = paint_t{}; // a panel says nothing about its content's color
                return style;
            }

            style_t _flat_inset(const theme_t &tokens, const _metrics_t &metrics)
            {
                style_t style = {};
                _flat_shape(&style, metrics, tokens.background_recessed, tokens.border, tokens.text);
                style.border_width = points(maximum(metrics.border_width, 1.0f));
                style.text = paint_t{};
                return style;
            }

            style_t _flat_fill(const theme_t &tokens, const _metrics_t &metrics)
            {
                PYCO_UNUSED(metrics);
                style_t style = {};
                style.fill = solid(tokens.accent);
                return style;
            }

            style_t _flat_ghost(const theme_t &tokens, const _metrics_t &metrics)
            {
                PYCO_UNUSED(metrics);
                style_t style = {};
                // What a fall leaves behind it. `danger` rather than a faded accent, because the
                // ghost is only ever seen when the value dropped and what it says is "this much
                // was lost" - which is the whole reason a health bar has one.
                style.fill = solid(_fade_alpha(tokens.danger, 0.55f));
                return style;
            }

            style_t _flat_cursor(const theme_t &tokens, const _metrics_t &metrics)
            {
                PYCO_UNUSED(metrics);
                style_t style = {};
                // The mark sits in the focused row's own gutter, over that row's fill - which is
                // the accent - so it is drawn in the color a theme keeps readable on the accent
                // by construction. In the accent itself it vanished into the row it marks, on
                // every preset, and the first `game_page` render pictured no mark at all.
                style.fill = solid(tokens.text_on_accent);
                return style;
            }

            // A plate in the accent with its title on top: unskinned a banner is still a banner,
            // and the accent is the one token guaranteed to read against `text_on_accent` on every
            // preset by construction - which a title plate needs more than anything here, since it
            // is the one thing on the screen a person reads first.
            style_t _flat_banner(const theme_t &tokens, const _metrics_t &metrics)
            {
                style_t style = {};
                style.fill = solid(tokens.accent);
                style.text = solid(tokens.text_on_accent);
                style.corner_radius = corners(metrics.corner_radius);
                return style;
            }

            style_t _flat_sheet(const theme_t &tokens, const _metrics_t &metrics, bool dialog)
            {
                style_t style = {};
                style.fill = solid(tokens.background_raised);
                // The outline is `border` and never `divider`: on a light preset a raised
                // surface is the page color and the outline is the only thing separating them.
                style.border = solid(tokens.border);
                style.border_width = points(maximum(metrics.border_width, 1.0f));
                style.corner_radius = corners(dialog ? metrics.corner_radius_large : metrics.corner_radius);
                if (tokens.shadow.a > 0.0f)
                {
                    style.shadow = {.blur = points(dialog ? 24.0f : 12.0f), .offset = {0.0f, dialog ? 6.0f : 3.0f}, .color = tokens.shadow};
                }
                return style;
            }

            // **An unset `game.text` means "inherit", not "the theme's text color".** A skin says
            // its text look once, on a container - `game.panel`, `game.dialog`, `game.tooltip` -
            // and `style_t`'s inherited fields carry it down to every label inside. A flat default
            // that named `tokens.text` here would override exactly that, so a label inside a
            // skinned dialog would come out in the theme's grey however the skin painted the
            // sheet. Unskinned the scope *is* the theme, so nothing is lost by saying nothing.
            // The title's default is its **size** alone, for the same reason.
            style_t _flat_text(const theme_t &tokens, const _metrics_t &metrics, bool title)
            {
                PYCO_UNUSED(tokens);
                style_t style = {};
                if (title)
                {
                    style.font_size = points(metrics.heading_size);
                }
                return style;
            }

            // ---- what every control repeats ---------------------------------------------

            bool _edges_set(const edges_t &edges)
            {
                return edges.left.set || edges.top.set || edges.right.set || edges.bottom.set;
            }

            float32_t _game_height(builder_t builder)
            {
                return _metrics(builder).control_height;
            }

            paint_t _game_sprite(builder_t builder, const char *name)
            {
                return name && *name ? sprite_paint(context(builder), name) : paint_t{};
            }

            void _begin_content(builder_t builder, const _game_face_t &face, float32_t lip, float32_t padding_x, source_t source)
            {
                // **The lip is two paddings summing to a constant, not an offset.**
                // `box_t::motion` is "ease into the place the solve gives you" and cannot carry
                // one; two paddings that sum to `lip` move the content down by `lip * weight`
                // while the face's own box keeps its size, so the hit box cannot move with it.
                float32_t weight = face.blend.weight[(uint32_t)control_state_t::active - 1];
                box_t content = {};
                content.id = "content"; // named so a case (and the inspector) can measure the lip against the face that does not move
                content.direction = direction_t::row;
                content.gap = points(_metrics(builder).spacing_x);
                content.align_x = alignment_t::center;
                content.align_y = alignment_t::center;
                content.padding = {points(padding_x), points(lip * weight), points(padding_x), points(lip * (1.0f - weight))};
                content.source = source;
                begin_box(builder, content, source);
            }

            void _content_mark(builder_t builder, const char *sprite_name, const shapes::figure_set_t *figures, uint32_t figure, source_t source)
            {
                paint_t paint = _game_sprite(builder, sprite_name);
                if (paint.kind != paint_kind_t::unset)
                {
                    float32_t size = icon_size(builder);
                    box(builder, {.id = "mark", .width = fixed(size), .height = fixed(size), .style = {.fill = paint}}, source);
                    return;
                }
                if (figures)
                {
                    icon(builder, *figures, figure, {}, source);
                }
            }

            void _content_label(builder_t builder, const char *visible, source_t source)
            {
                if (visible && *visible)
                {
                    ui::text(builder, visible, {.truncate = pyco::text::truncate_t::end, .id = "label"}, source);
                }
            }
        } // namespace game
    } // namespace ui
} // namespace pyco
