// pyco_base/src/ui/components/chrome.cpp - the window's chrome.
//
// The titlebar, the two toolbar variants, the actionbar rail and the statusbar. Each is a band
// in `background_recessed` (a toolbar in `toolbar_background`) with a `chrome_border` rule along
// its content-facing edge and a padded run of ordinary components inside it. Two boxes, so that
// the rule spans the whole band while the content keeps the strip's padding - the imgui version
// drew that rule by hand into the child window's draw list, before its trailing reservation
// pushed a clip, precisely so it would not stop where the trailing group began.
//
// What the port removes here is the whole one-frame-late apparatus. A trailing group -
// `titlebar_right`, `toolbar_right`, `actionbar_bottom`, `statusbar_right` - is a **growing
// spacer**: the solver packs what follows against the far edge, so nothing is measured from last
// frame, nothing is held back from the leading content by a clip, and a strip that first appears
// is right on its first frame. `_reserve_trailing`, `_begin_trailing`, `_end_trailing`, the four
// storage keys behind them and the "one frame late the first time" note all go.
//
// `toolbar_items`' overflow is the solver's collapsing row: the items that do not fit are hidden
// lowest-priority-first, the last declared first among equals, and what was hidden is read back
// next frame through `element_result(...).hidden`. The overflow control is declared only once
// something *has* been hidden - so a bar that fits carries no "..." - and it is `never_collapse`,
// so it is never itself the thing that folds. The menu is opened by a press, always a frame after
// the layout that hid the items, so its contents are exact.
//
// And a window drag is the core's: a strip declared with `box_t::window_drag` records its solved
// rectangle minus its items', and `titlebar_drag_at` answers the window's hit test from that copy
// between frames. Geometry only, and latched at the press - both of those are OS facts about
// AppKit and SDL, not imgui facts, so they are unchanged.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        constexpr float32_t ACTIONBAR_WIDTH_FACTOR = 1.25f; // a rail is wider than a toolbar is tall: its icons are its labels
        constexpr float32_t ACTIONBAR_GLYPH_FACTOR = 0.52f; // just over half the rail's width
        // **An item's letters' room**: as wide as this many glyphs - the letters stand in for a figure, so the
        // figure's own size (`icon_size`) is their measure, not the square's. At the default rail 1.8 x 0.52 = 0.94 of the
        // square's inner width: an ordinary pair ("TP", "HE") is drawn at full size, and the widest ("WM", 1.87 em in Inter)
        // at about 96%, inside the square with a margin as a figure's own. A glyph an app makes past about 55% of its rail
        // sees the letters past the square where a figure past 100% would be - one rule.
        constexpr float32_t ACTIONBAR_LETTERS_ROOM = 1.8f;
        static_assert(ACTIONBAR_LETTERS_ROOM * ACTIONBAR_GLYPH_FACTOR < 1.0f, "an item's letters at the default rail stay inside its square");
        // **A tile**, every length of it a fraction of its side, and the side of the figure's size - so a
        // wider rail scales the tile as it scales the figure. At the default rail's 21-point figure: a 29-point tile in a
        // 40-point square, 7-point corners, a 17-point figure or 13-point letters inside, an outline as heavy as Tabler's 2 / 24 stroke.
        constexpr float32_t ACTIONBAR_TILE_FACTOR = 1.4f;           // the side over the figure's size: the mark's own presence, the square's hover round it
        constexpr float32_t ACTIONBAR_TILE_CORNER_FACTOR = 0.25f;   // the corner radius over the side
        constexpr float32_t ACTIONBAR_TILE_FIGURE_FACTOR = 0.6f;    // a figure on a tile, over the side
        constexpr float32_t ACTIONBAR_TILE_LETTERS_FACTOR = 0.46f;  // letters on a tile, over the side
        constexpr float32_t ACTIONBAR_TILE_LETTERS_ROOM = 0.80f;    // the widest the letters run, over the side; smaller past it
        constexpr float32_t ACTIONBAR_TILE_EDGE_FACTOR = 0.0625f;   // an outline's width over the side: the figure's line weight
        constexpr float32_t ACTIONBAR_TILE_TINT_ALPHA = 0.14f;      // a tinted tile at rest, of the color's own alpha
        constexpr float32_t ACTIONBAR_TILE_TINT_LIT_ALPHA = 0.26f;  // ... lit
        constexpr float32_t ACTIONBAR_TILE_SOLID_ALPHA = 0.85f;     // a solid tile at rest; lit, the color whole
        constexpr float32_t ACTIONBAR_TILE_EDGE_ALPHA = 0.70f;      // an outlined tile's edge at rest; lit, the color whole
        constexpr float32_t ACTIONBAR_TILE_EDGE_FILL_ALPHA = 0.12f; // ... and lit, its fill
        static_assert(ACTIONBAR_TILE_FACTOR * ACTIONBAR_GLYPH_FACTOR < 1.0f, "a tile at the default rail stays inside its square");
        static_assert(ACTIONBAR_TILE_LETTERS_ROOM < 1.0f - 2.0f * ACTIONBAR_TILE_EDGE_FACTOR, "a tile's letters stay inside its edge");
        constexpr float32_t TOOLBAR_LABEL_PADDING = 1.75f;   // a labelled control breathes more than an icon does
        constexpr float32_t TOOLBAR_SEPARATOR_FACTOR = 0.6f; // of the row height
        constexpr float32_t STATUSBAR_SEPARATOR_FACTOR = 0.9f;
        constexpr float32_t TOOLBAR_ACCENT_HEIGHT = 2.0f;   // the selected control's underline, points
        constexpr float32_t TOOLBAR_COMPACT_INSET = 3.0f;   // the plate inside the full-height block
        constexpr float32_t TOOLBAR_CHEVRON_FACTOR = 0.75f; // of the label's size: the disclosure mark is quieter than the glyph beside it
        constexpr float32_t BADGE_PADDING = 3.0f;           // points either side of a count
        constexpr float32_t STATUSBAR_HOVER_ALPHA = 0.08f;  // `text` at low alpha: the wash sits on background_recessed, which a theme may share with every surface
        constexpr float32_t STATUSBAR_ACTIVE_ALPHA = 0.14f; //
        constexpr const char *TOOLBAR_ITEMS_NAME = "toolbar items";
        constexpr const char *TOOLBAR_OVERFLOW_NAME = "##toolbar overflow";

        // ---- the strips --------------------------------------------------------------------

        enum class _strip_edge_t : uint32_t
        {
            bottom = 0, // a titlebar, a toolbar: the rule sits under it
            top,        // a statusbar
            right,      // an actionbar
        };

        // One device pixel, in points: what a hairline rule is written in when it has to be an
        // *extent* rather than a length (a band is a fixed thickness that includes it).
        static float32_t _hairline(builder_t builder)
        {
            float32_t factor = scale(builder);
            return factor > 0.0f ? 1.0f / factor : 1.0f;
        }

        // The thickness of a band carrying `content`: the content, the strip's padding either
        // side of it, and the rule along its edge.
        static float32_t _strip_thickness(builder_t builder, float32_t content)
        {
            const theme_t &tokens = theme(builder);
            return content + _metrics(builder).spacing_y * 2.0f + (tokens.chrome_border.a > 0.0f ? _hairline(builder) : 0.0f);
        }

        static void _strip_rule(builder_t builder, bool vertical, source_t source)
        {
            const theme_t &tokens = theme(builder);
            if (!(tokens.chrome_border.a > 0.0f))
            {
                return;
            }
            box_t rule = {};
            rule.width = vertical ? fixed(pixels(1.0f)) : grow();
            rule.height = vertical ? grow() : fixed(pixels(1.0f));
            rule.style.fill = solid(tokens.chrome_border);
            rule.source = source;
            box(builder, rule, source);
        }

        // A band plus the padded run inside it. Two boxes are open when this returns; _end_strip
        // closes both, with the rule between them for a bottom or right edge.
        static void _begin_strip(builder_t builder, const char *id, float32_t thickness, _strip_edge_t edge, edges_t padding, color_t fill, bool window_drag, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            bool vertical = edge == _strip_edge_t::right;
            box_t band = {};
            band.id = id;
            band.direction = vertical ? direction_t::row : direction_t::column;
            band.width = vertical ? fixed(thickness) : grow();
            band.height = vertical ? grow() : fixed(thickness);
            band.style.fill = solid(fill.a > 0.0f ? fill : tokens.background_recessed);
            band.window_drag = window_drag;
            band.source = source;
            begin_box(builder, band, source);
            if (edge == _strip_edge_t::top)
            {
                _strip_rule(builder, false, source);
            }
            box_t run = {};
            run.id = "content";
            run.width = grow();
            run.height = grow();
            run.direction = vertical ? direction_t::column : direction_t::row;
            run.gap = points(vertical ? metrics.spacing_y : metrics.spacing_x);
            run.padding = padding;
            run.align_x = vertical ? alignment_t::stretch : alignment_t::start;
            run.align_y = vertical ? alignment_t::start : alignment_t::center;
            run.overflow = overflow_t::clip; // a strip never scrolls: what does not fit is the caller's problem, and toolbar_items folds instead
            run.source = source;
            begin_box(builder, run, source);
        }

        static void _end_strip(builder_t builder, _strip_edge_t edge, source_t source)
        {
            end_box(builder); // the run
            if (edge != _strip_edge_t::top)
            {
                _strip_rule(builder, edge == _strip_edge_t::right, source);
            }
            end_box(builder); // the band
        }

        // ---- the heights an app lays out around --------------------------------------------

        float32_t toolbar_height(builder_t builder)
        {
            return _strip_thickness(builder, _resolved_control_height(builder, control_size_t::normal));
        }

        float32_t statusbar_height(builder_t builder)
        {
            return _strip_thickness(builder, _editing_line_height(builder));
        }

        float32_t actionbar_width(builder_t builder)
        {
            return _strip_thickness(builder, (float32_t)(int32_t)(_resolved_control_height(builder, control_size_t::normal) * ACTIONBAR_WIDTH_FACTOR + 0.5f));
        }

        float32_t titlebar_height(builder_t builder)
        {
            // The OS gives a height in window points, which is the API's unit here too. Where
            // it gives none - a borderless window with no system bar at all - the bar is
            // pyco base's to size, and a toolbar's height is the right measure for it.
            application::titlebar_metrics_t metrics = application::titlebar_metrics(window(context(builder)));
            return metrics.height > 0.0f ? metrics.height : toolbar_height(builder);
        }

        // ---- the titlebar ------------------------------------------------------------------

        void begin_titlebar(builder_t builder, source_t source)
        {
            application::titlebar_metrics_t metrics = application::titlebar_metrics(window(context(builder)));
            float32_t height = metrics.height > 0.0f ? metrics.height : toolbar_height(builder);
            // A titlebar's controls are the small variant: the bar's height is the window
            // manager's, not the theme's, and a full-height control leaves no margin inside it.
            push_control_size(builder, control_size_t::small);
            _metrics_t small = _metrics(builder);
            float32_t rule = theme(builder).chrome_border.a > 0.0f ? _hairline(builder) : 0.0f;
            float32_t padding_y = maximum((height - rule - small.control_height) * 0.5f, 0.0f);
            _begin_strip(builder, "titlebar", height, _strip_edge_t::bottom,
                         {points(maximum(small.padding_x, metrics.left_inset)), points(padding_y), points(small.padding_x), points(padding_y)},
                         {}, true, source);
        }

        void end_titlebar(builder_t builder)
        {
            _end_strip(builder, _strip_edge_t::bottom, here());
            pop_control_size(builder);
        }

        void titlebar_right(builder_t builder)
        {
            spacer(builder); // what follows is packed against the far edge; nothing is measured from last frame
        }

        // ---- the toolbars ------------------------------------------------------------------

        // A compact bar is a bar of small controls - that is what the variant means - so the
        // scope's control size is what says which variant a control on it is drawing for. It
        // is pushed by begin_toolbar and read here, so nothing has to be carried between them.
        static bool _toolbar_compact(builder_t builder)
        {
            return scope(builder).control_size == control_size_t::small;
        }

        // The height a toolbar control's face fills: the control row, or in the compact variant
        // the whole bar between its edges.
        static float32_t _toolbar_face(builder_t builder)
        {
            _metrics_t metrics = _metrics(builder);
            const theme_t &tokens = theme(builder);
            if (_toolbar_compact(builder) && tokens.toolbar_compact_height > 0.0f)
            {
                return tokens.toolbar_compact_height;
            }
            return metrics.control_height;
        }

        // How far a compact bar's plate is held off the band, on every side. The plates are
        // inset vertically so a run of them reads as buttons rather than as one block, and the
        // bar's own ends take the same number: a first plate flush with the band's edge while
        // its neighbours float inside it is the one asymmetry a person sees.
        static float32_t _toolbar_compact_inset(builder_t builder)
        {
            float32_t face = _toolbar_face(builder);
            return minimum(TOOLBAR_COMPACT_INSET, face * 0.25f);
        }

        void begin_toolbar(builder_t builder, float32_t height, source_t source)
        {
            // The control size is pushed by *both* variants - normal here, small for compact -
            // so that end_toolbar always has one to pop, and so that a regular bar declared
            // inside a small-control scope is still a regular bar. It is also what a control on
            // the bar reads to know which variant it is drawing for.
            push_control_size(builder, control_size_t::normal);
            _metrics_t metrics = _metrics(builder);
            float32_t bar = height > 0.0f ? height : _strip_thickness(builder, metrics.control_height);
            _begin_strip(builder, "toolbar", bar, _strip_edge_t::bottom, edges(metrics.padding_x, metrics.spacing_y), theme(builder).toolbar_background, false, source);
        }

        void begin_toolbar(builder_t builder, toolbar_variant_t variant, float32_t height, source_t source)
        {
            if (variant != toolbar_variant_t::compact)
            {
                begin_toolbar(builder, height, source);
                return;
            }
            // Small controls, pushed before the strip so that everything on the bar - a slider,
            // a dropdown, a search field - is sized to fit inside it.
            push_control_size(builder, control_size_t::small);
            float32_t face = _toolbar_face(builder);
            float32_t rule = theme(builder).chrome_border.a > 0.0f ? _hairline(builder) : 0.0f;
            float32_t bar = height > 0.0f ? height : face + rule;
            // The ends take the same inset the plates do, so the first and last controls sit
            // inside the band exactly as their neighbours do. Vertically the bar is exactly as
            // tall as its plates and the inset is theirs, so the strip adds none of its own.
            _begin_strip(builder, "toolbar", bar, _strip_edge_t::bottom, edges(_toolbar_compact_inset(builder), 0.0f), theme(builder).toolbar_background, false, source);
        }

        void end_toolbar(builder_t builder)
        {
            _end_strip(builder, _strip_edge_t::bottom, here());
            pop_control_size(builder); // both variants pushed one
        }

        void toolbar_right(builder_t builder)
        {
            spacer(builder);
        }

        void toolbar_separator(builder_t builder, source_t source)
        {
            _metrics_t metrics = _metrics(builder);
            box_t rule = {};
            rule.width = fixed(pixels(1.0f));
            rule.height = fixed((float32_t)(int32_t)(metrics.control_height * TOOLBAR_SEPARATOR_FACTOR + 0.5f));
            // `border`, not `divider`: this rule sits *inside* a filled band, and every preset
            // sets its quiet divider to the same value as background_recessed. A rule nobody
            // can see is not a rule.
            rule.style.fill = solid(theme(builder).border);
            rule.source = source;
            box(builder, rule, source);
        }

        // A count pill beside a glyph: the icon's height, its own text inside it. Measured against
        // the **icon** size and not the text size, because that is what it decorates - on a rail,
        // whose width is what scales its glyphs, a badge pinned to the interface's text size would
        // shrink away from the picture it belongs to. On a toolbar the two are the same number.
        static void _chrome_badge(builder_t builder, const char *label, source_t source)
        {
            const theme_t &tokens = theme(builder);
            float32_t glyph = icon_size(builder);
            box_t count = {};
            count.height = fixed(glyph);
            count.width = fit(glyph);
            count.padding = edges(BADGE_PADDING, 0.0f);
            count.align_x = alignment_t::center;
            count.align_y = alignment_t::center;
            count.style.fill = solid(tokens.accent);
            count.style.corner_radius = pill();
            count.style.text = solid(tokens.text_on_accent);
            count.source = source;
            begin_box(builder, count, source);
            text(builder, label, {.style = {.font_size = points(glyph * 0.8f)}}, source);
            end_box(builder);
        }

        // One toolbar control: the face every toolbar_button / toolbar_toggle / toolbar_items
        // entry is drawn through, so the bar has one look whatever put a control on it. Ghost
        // treatment - hover and press take the surface fills - with a selected regular control
        // adding an accent bar along its bottom edge and a selected compact one being just its
        // plate. In a group the plate squares its corners and the run rounds the cluster, which
        // is `scope_t::joined` doing what it does everywhere else in the set.
        static item_t _toolbar_control(builder_t builder, const toolbar_button_t &button, bool selected, bool disabled, uint64_t key, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            bool compact = _toolbar_compact(builder);
            bool joined = scope(builder).joined;
            float32_t face = _toolbar_face(builder);
            float32_t inset = compact ? _toolbar_compact_inset(builder) : 0.0f;
            _label_t named = _label(builder, button.label, button.id, key);
            const char *visible = button.show_label && button.label ? named.visible : "";
            bool labelled = *visible != 0;
            bool has_icon = button.set != nullptr;
            bool badged = button.badge && button.badge[0] != 0;
            if (!button.label || !button.label[0])
            {
                // The label is the control's id and its tooltip, so it is required even for an
                // icon-only control ("##close" draws nothing and still names it). Without one
                // the item is anonymous: never hot, never focused, and a frame diagnostic.
                set_error("ui::toolbar_button: a control needs a label - it is the id and the tooltip");
                return {};
            }
            if (!has_icon && !labelled)
            {
                set_error("ui::toolbar_button: a control needs an icon or a visible label");
                return {};
            }
            bool icon_only = !labelled && !badged && !button.menu;

            box_t block = {};
            block.id = named.id;
            block.key = named.key;
            block.width = fit();
            block.height = grow(); // the strip's run: the control row in a regular bar, the whole bar in a compact one
            block.padding = edges(0.0f, inset);
            block.disabled = disabled;
            block.source = source;
            control_state_t state = interaction(builder, block).state;
            item_t item = begin_item(builder, block,
                                     {.tab_stop = _control_tab_stop(builder, state == control_state_t::disabled), .cursor = application::cursor_t::pointer, .role = role_t::button, .label = button.label},
                                     source);

            color_t selected_fill = selected ? _fade(tokens.surface_active, state == control_state_t::disabled ? _disabled_alpha() : 1.0f) : color_t{};
            color_t fill = selected ? selected_fill
                                    : _state_fill(builder, item.id, state, {}, tokens.surface_hovered, tokens.surface_active);
            color_t label_color = button.tint.a > 0.0f ? button.tint : tokens.text;
            if (state == control_state_t::disabled)
            {
                label_color = button.tint.a > 0.0f ? _fade(button.tint, SECONDARY_GLYPH_ALPHA) : tokens.text_disabled;
            }
            box_t plate = {};
            plate.width = fit(icon_only ? face : 0.0f); // icon-only: a square of the face
            plate.height = grow();
            plate.direction = direction_t::row;
            plate.gap = points(metrics.spacing_x);
            plate.padding = edges(icon_only ? 0.0f : metrics.padding_x * (labelled ? TOOLBAR_LABEL_PADDING : 1.0f), 0.0f);
            plate.align_x = alignment_t::center;
            plate.align_y = alignment_t::center;
            plate.style.fill = fill.a > 0.0f ? solid(fill) : paint_t{};
            plate.style.corner_radius = corners(joined ? 0.0f : metrics.corner_radius);
            plate.style.text = solid(label_color);
            plate.source = source;
            begin_box(builder, plate, source);
            if (has_icon)
            {
                icon(builder, *button.set, button.icon, {}, source);
            }
            if (labelled)
            {
                text(builder, visible, {.truncate = pyco::text::truncate_t::end}, source);
            }
            if (badged)
            {
                _chrome_badge(builder, button.badge, source);
            }
            if (button.menu)
            {
                uint32_t chevron = 0;
                if (icon_index(builtin_icons(), "chevron-down", &chevron))
                {
                    icon(builder, builtin_icons(), chevron, {.size = metrics.font_size * TOOLBAR_CHEVRON_FACTOR}, source);
                }
            }
            end_box(builder);

            if (selected && !compact)
            {
                // The regular bar's accent underline. Absolute, so it spans the block's whole
                // width rather than the plate's padded content, and offset by the face height
                // the block was given - the number is the component's, not last frame's.
                box_t accent = {};
                accent.position = position_t::absolute;
                accent.offset = {0.0f, face - TOOLBAR_ACCENT_HEIGHT};
                accent.width = percent(1.0f);
                accent.height = fixed(TOOLBAR_ACCENT_HEIGHT);
                accent.style.fill = solid(state == control_state_t::disabled ? tokens.text_disabled : tokens.accent);
                accent.source = source;
                box(builder, accent, source);
            }
            end_box(builder);
            if (button.label && button.label[0] != 0)
            {
                tooltip(builder, button.shortcut && button.shortcut[0] != 0 ? format(builder, "%s  %s", named.name, button.shortcut) : named.name,
                        {}, source);
            }
            return item;
        }

        bool toolbar_button(builder_t builder, const toolbar_button_t &button, source_t source)
        {
            return _toolbar_control(builder, button, false, false, 0, source).activated;
        }

        bool toolbar_toggle_button(builder_t builder, const toolbar_button_t &button, bool selected, source_t source)
        {
            return _toolbar_control(builder, button, selected, false, 0, source).activated;
        }

        bool toolbar_toggle(builder_t builder, const toolbar_button_t &button, bool *value, source_t source)
        {
            if (!value)
            {
                return false;
            }
            if (_toolbar_control(builder, button, *value, false, 0, source).activated)
            {
                *value = !*value;
                return true;
            }
            return false;
        }

        void begin_toolbar_group(builder_t builder, source_t source)
        {
            _metrics_t metrics = _metrics(builder);
            box_t group = {};
            group.direction = direction_t::row;
            group.gap = points(0.0f); // segments touch
            group.height = grow();
            group.joined = true; // the members square their corners and leave the shape to the run
            group.overflow = overflow_t::clip;
            group.style.corner_radius = corners(metrics.corner_radius);
            group.source = source;
            begin_box(builder, group, source);
        }

        void end_toolbar_group(builder_t builder)
        {
            end_box(builder);
        }

        bool toolbar_items(builder_t builder, const toolbar_item_t *items, uint32_t count, uint32_t *clicked, source_t source)
        {
            if (!items || !clicked)
            {
                set_error("ui::toolbar_items: items and clicked are required");
                return false;
            }
            _metrics_t metrics = _metrics(builder);
            uint64_t row = id(builder, TOOLBAR_ITEMS_NAME);
            // What the solve hid last frame. The overflow control is declared only once
            // something has been hidden, so a bar that fits carries no "..." - and once it is
            // there it never folds itself, which is what keeps the two states apart.
            bool overflowed = false;
            for (uint32_t index = 0; index < count && !overflowed; index++)
            {
                if (items[index].separator)
                {
                    continue;
                }
                overflowed = element_result(builder, child_id(row, items[index].button.id ? items[index].button.id : items[index].button.label, index + 1)).hidden;
            }

            box_t line = {};
            line.id = TOOLBAR_ITEMS_NAME;
            line.direction = direction_t::row;
            line.gap = points(metrics.spacing_x);
            line.height = grow();
            // The controls are `grow` and fill the row either way; a separator is a short fixed
            // rule and would hang from the top edge on the default alignment. The strip's own
            // run centres for the same reason - this row is between the two.
            line.align_y = alignment_t::center;
            line.collapse = true; // the children that do not fit are hidden, the last declared first
            line.source = source;
            begin_box(builder, line, source);
            bool activated = false;
            for (uint32_t index = 0; index < count; index++)
            {
                const toolbar_item_t &item = items[index];
                if (item.separator)
                {
                    toolbar_separator(builder, source);
                    continue;
                }
                if (_toolbar_control(builder, item.button, item.selected, item.disabled, index + 1, source).activated)
                {
                    *clicked = index;
                    activated = true;
                }
            }
            if (overflowed)
            {
                uint32_t dots = 0;
                icon_index(builtin_icons(), "dots-vertical", &dots);
                box_t keep = {};
                keep.never_collapse = true; // the one control that never folds: it is what the folding leads to
                keep.height = grow();
                keep.source = source;
                begin_box(builder, keep, source);
                // Anchored to the control itself and not to `last`: a toolbar control declares
                // its own tooltip after its box, so the element most recently closed here is
                // that tooltip's root whenever one is up.
                item_t overflow = _toolbar_control(builder, {.label = "More actions", .set = &builtin_icons(), .icon = dots}, false, false, 0, source);
                if (overflow.activated)
                {
                    open(builder, ui::id(builder, TOOLBAR_OVERFLOW_NAME),
                         {.kind = layer_kind_t::menu, .anchor_id = overflow.id, .placement = {.gap = POPUP_GAP}});
                }
                if (begin_popup(builder, TOOLBAR_OVERFLOW_NAME, popup_kind_t::menu, source))
                {
                    for (uint32_t index = 0; index < count; index++)
                    {
                        const toolbar_item_t &item = items[index];
                        if (item.separator)
                        {
                            continue;
                        }
                        if (!element_result(builder, child_id(row, item.button.id ? item.button.id : item.button.label, index + 1)).hidden)
                        {
                            continue; // it is on the bar
                        }
                        // A disabled command is a disabled row: the scope disables the item, so
                        // it takes no press and draws disabled, exactly as it does on the bar.
                        begin_box(builder, {.key = index + 1, .width = grow(), .align_x = alignment_t::stretch, .disabled = item.disabled, .source = source}, source);
                        // named as on the bar: by its label, or by its id and place where the label is text
                        menu_item_options_t said = {.shortcut = item.button.shortcut, .selected = item.selected, .key = item.button.id ? (uint64_t)index + 1u : 0u, .id = item.button.id};
                        bool taken = item.button.set ? menu_item(builder, *item.button.set, item.button.icon, item.button.label, said, source) : menu_item(builder, item.button.label, said, source);
                        end_box(builder);
                        if (taken)
                        {
                            *clicked = index;
                            activated = true;
                        }
                    }
                    end_popup(builder);
                }
                end_box(builder);
            }
            end_box(builder);
            return activated;
        }

        // ---- the actionbar -----------------------------------------------------------------

        // A rail item is a square the full width of the rail. The width is not known where the
        // item is declared - it is the app's - so the height is a measure: the solve asks for a
        // height at the width it produced, and the answer is that width. No state, no frame of
        // lag, and an app that widens the rail gets bigger targets without saying so twice.
        static vector2_t _square_measure(void *user_data, const measure_request_t &request)
        {
            PYCO_UNUSED(user_data);
            return {0.0f, request.axis == axis_t::y ? request.known_width : 0.0f};
        }

        void begin_actionbar(builder_t builder, float32_t width, float32_t icon_size, source_t source)
        {
            _metrics_t metrics = _metrics(builder);
            float32_t rail = width > 0.0f ? width : actionbar_width(builder);
            float32_t rule = theme(builder).chrome_border.a > 0.0f ? _hairline(builder) : 0.0f;
            float32_t glyph = icon_size > 0.0f ? icon_size : (float32_t)(int32_t)((rail - rule - metrics.spacing_y * 2.0f) * ACTIONBAR_GLYPH_FACTOR + 0.5f);
            _begin_strip(builder, "actionbar", rail, _strip_edge_t::right, edges(metrics.spacing_y, metrics.spacing_y), {}, false, source);
            // The glyph size travels to the items as the scope's **icon** size, which is what an
            // icon with no size of its own takes - so a rail's width really is what scales it.
            // Not the font size: a rail is a strip of pictures and the text that belongs to it is
            // a badge's count and a tooltip's sheet, neither of which is drawn at icon size.
            box_t sized = {};
            sized.id = "items";
            sized.width = grow();
            sized.height = grow();
            sized.direction = direction_t::column;
            sized.gap = points(metrics.spacing_y);
            sized.align_x = alignment_t::stretch;
            sized.style.icon_size = points(glyph);
            sized.source = source;
            begin_box(builder, sized, source);
        }

        void end_actionbar(builder_t builder)
        {
            end_box(builder); // the sized column
            _end_strip(builder, _strip_edge_t::right, here());
        }

        void actionbar_bottom(builder_t builder)
        {
            spacer(builder);
        }

        // The letters given, bounded: read up to MAXIMUM_ACTIONBAR_LETTERS_BYTES - never past them - and cut
        // back to a codepoint's start, stepping back while the first byte left out continues the one before it. A span of
        // the caller's text, borrowed for the call: the text element copies what it draws, by this length.
        static string_t _actionbar_letters(const char *letters)
        {
            if (!letters)
            {
                return {};
            }
            size_t length = strnlen(letters, MAXIMUM_ACTIONBAR_LETTERS_BYTES + 1);
            if (length > MAXIMUM_ACTIONBAR_LETTERS_BYTES)
            {
                length = MAXIMUM_ACTIONBAR_LETTERS_BYTES;
                while (length > 0 && ((uint8_t)letters[length] & 0xC0u) == 0x80u)
                {
                    length--;
                }
            }
            return {letters, (uint32_t)length};
        }

        // **One item, a figure or letters in its place**: `set` null for letters. Everything but what stands in
        // the middle is the one item's - the square, its states, the color's rule, the badge and the marker.
        static bool _actionbar_item(builder_t builder, const shapes::figure_set_t *set, uint32_t index, const char *letters, const char *label, bool selected, const actionbar_item_options_t &options,
                                    source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            // The library's one label rule: what is before "##" is the tooltip and the accessible name, the
            // whole label the id - or, with `id` given, the label is a person's text, all of it said, naming nothing.
            _label_t named = _label(builder, label, options.id, options.key);
            box_t square = {};
            square.id = named.id;
            square.key = named.key;
            square.width = grow();
            square.height = fit(); // from the measure leaf inside it
            square.source = source;
            item_t probe = interaction(builder, square);
            control_state_t state = probe.state;
            // Muted at rest, full strength when selected or under the pointer: a rail is a
            // navigation list, and only the place you are and the place you are pointing at
            // should carry weight.
            color_t glyph = tokens.text_muted;
            if (state == control_state_t::disabled)
            {
                glyph = tokens.text_disabled;
            }
            else if (selected || state != control_state_t::normal)
            {
                glyph = tokens.text;
            }
            if (!selected)
            {
                color_t square_fill = _state_fill(builder, probe.id, state, {}, tokens.surface_hovered, tokens.surface_hovered);
                if (square_fill.a > 0.0f)
                {
                    square.style.fill = solid(square_fill);
                    square.style.corner_radius = corners(metrics.corner_radius);
                }
            }
            square.style.text = solid(glyph);
            item_t item = begin_item(builder, square,
                                     {.tab_stop = _control_tab_stop(builder, state == control_state_t::disabled), .cursor = application::cursor_t::pointer, .role = role_t::tab, .label = named.name}, source);
            // The one flow child, and the only thing the square's fit height is measured from:
            // a leaf whose height is the width the solve gave it. A `measure` answers for a
            // leaf, so what goes *in* the square is absolute over it.
            box(builder, {.width = grow(), .height = fit(), .measure = {_square_measure, nullptr}, .source = source}, source);
            box_t over = {};
            over.position = position_t::absolute;
            over.width = percent(1.0f);
            over.height = percent(1.0f);
            over.align_x = alignment_t::center;
            over.align_y = alignment_t::center;
            over.source = source;
            begin_box(builder, over, source);
            // An app's own color is the icon's alone: kept in every state, faded where
            // disabled as a tinted toolbar glyph is; {} paints in the square's text, the rail's own.
            icon_options_t drawn = {};
            color_t mark = glyph; // the mark's color, which a tile takes as its own
            if (options.icon_color.a > 0.0f)
            {
                mark = state == control_state_t::disabled ? _fade(options.icon_color, SECONDARY_GLYPH_ALPHA) : options.icon_color;
                drawn.paint = solid(mark);
            }
            // The mark's size and its letters' room: the figure's own, or on a tile fractions of the tile's side.
            float32_t figure = icon_size(builder);
            float32_t mark_size = figure;
            float32_t room = figure * ACTIONBAR_LETTERS_ROOM;
            if (options.tile != actionbar_tile_t::none)
            {
                bool lit = state != control_state_t::disabled && (selected || state != control_state_t::normal);
                float32_t side = (float32_t)(int32_t)(figure * ACTIONBAR_TILE_FACTOR + 0.5f);
                box_t plate = {};
                plate.id = "tile";
                plate.width = fixed(side);
                plate.height = fixed(side);
                plate.align_x = alignment_t::center;
                plate.align_y = alignment_t::center;
                plate.style.corner_radius = corners(side * ACTIONBAR_TILE_CORNER_FACTOR);
                plate.source = source;
                switch (options.tile)
                {
                case actionbar_tile_t::none:
                    break;
                case actionbar_tile_t::tinted:
                    plate.style.fill = solid(_fade(mark, lit ? ACTIONBAR_TILE_TINT_LIT_ALPHA : ACTIONBAR_TILE_TINT_ALPHA));
                    break;
                case actionbar_tile_t::solid:
                {
                    plate.style.fill = solid(lit ? mark : _fade(mark, ACTIONBAR_TILE_SOLID_ALPHA));
                    color_t on_tile = _contrast_text(mark);
                    on_tile.a = mark.a; // faded with the color where disabled
                    drawn.paint = solid(on_tile);
                    break;
                }
                case actionbar_tile_t::outlined:
                    plate.style.border = solid(lit ? mark : _fade(mark, ACTIONBAR_TILE_EDGE_ALPHA));
                    plate.style.border_width = points(side * ACTIONBAR_TILE_EDGE_FACTOR);
                    if (lit)
                    {
                        plate.style.fill = solid(_fade(mark, ACTIONBAR_TILE_EDGE_FILL_ALPHA));
                    }
                    break;
                }
                begin_box(builder, plate, source);
                mark_size = side * (set ? ACTIONBAR_TILE_FIGURE_FACTOR : ACTIONBAR_TILE_LETTERS_FACTOR);
                room = side * ACTIONBAR_TILE_LETTERS_ROOM;
            }
            if (set)
            {
                drawn.size = options.tile != actionbar_tile_t::none ? mark_size : 0.0f; // 0: the rail's icon size, the scope's
                icon(builder, *set, index, drawn, source);
            }
            else if (string_t shown = _actionbar_letters(letters); shown.length > 0)
            {
                // The letters at the mark's size in the ui's face, on one line, in the mark's color (the square's text, the
                // app's own as the figure's, or a solid tile's): measured once, and made smaller only where wider than their room.
                float32_t pixels = maximum(scale(builder), 0.001f);
                pyco::text::text_style_t style = {};
                style.face = face(builder);
                style.pixel_size = mark_size * pixels;
                float32_t width = pyco::text::measure(text_context(context(builder)), style, shown).x / pixels;
                text_options_t written = {};
                written.style.font_size = points(width > room ? mark_size * room / width : mark_size);
                written.style.text = drawn.paint; // {}: the square's text, inherited
                text(builder, shown, written, source);
            }
            if (options.tile != actionbar_tile_t::none)
            {
                end_box(builder); // the tile
            }
            end_box(builder);
            if (options.badge && options.badge[0] != 0)
            {
                // Bottom right of the glyph, not top right: a count belongs to the picture it
                // sits on, and on a narrow rail the top corner is where the glyph itself is.
                box_t corner = {};
                corner.position = position_t::absolute;
                corner.width = percent(1.0f);
                corner.height = percent(1.0f);
                corner.padding = edges(metrics.spacing_y * 0.5f);
                corner.align_x = alignment_t::end;
                corner.align_y = alignment_t::end;
                corner.source = source;
                begin_box(builder, corner, source);
                _chrome_badge(builder, options.badge, source);
                end_box(builder);
            }
            // The selected marker is a bar on the rail's leading edge rather than a fill: the
            // rail is already a filled band, and a second fill on it reads as a button. Inside
            // the item, so it is the item's height at the item's place - and offset back by the
            // strip's padding, so it sits on the *rail's* edge and not floating inside it.
            if (selected)
            {
                box_t marker = {};
                marker.position = position_t::absolute;
                marker.offset = {-metrics.spacing_y, 0.0f};
                marker.width = fixed(TOOLBAR_ACCENT_HEIGHT);
                marker.height = percent(1.0f);
                marker.style.fill = solid(tokens.accent);
                marker.source = source;
                box(builder, marker, source);
            }
            end_box(builder);
            // A rail is a column down the left edge, so its tooltips go beside the item and
            // not under it - below would put the sheet over the next item down.
            tooltip(builder, named.name, {.side = side_t::right}, source);
            return item.activated;
        }

        bool actionbar_item(builder_t builder, const shapes::figure_set_t &set, uint32_t index, const char *label, bool selected, const actionbar_item_options_t &options, source_t source)
        {
            return _actionbar_item(builder, &set, index, nullptr, label, selected, options, source);
        }

        bool actionbar_item(builder_t builder, const char *letters, const char *label, bool selected, const actionbar_item_options_t &options, source_t source)
        {
            return _actionbar_item(builder, nullptr, 0, letters, label, selected, options, source);
        }

        // ---- the statusbar -----------------------------------------------------------------

        void begin_statusbar(builder_t builder, float32_t height, source_t source)
        {
            float32_t bar = height > 0.0f ? height : _strip_thickness(builder, _editing_line_height(builder));
            // Flush at the ends: the corner blocks own them, the way VS Code's remote block does.
            _begin_strip(builder, "statusbar", bar, _strip_edge_t::top, edges(0.0f, 0.0f), {}, false, source);
        }

        void end_statusbar(builder_t builder)
        {
            _end_strip(builder, _strip_edge_t::top, here());
        }

        void statusbar_right(builder_t builder)
        {
            spacer(builder);
        }

        // The face of one statusbar item. The hover wash is `text` at low alpha rather than
        // `surface_hovered`, because it sits on `background_recessed` and every preset is free
        // to collapse its surfaces onto that value - the Default one does; a wash of the text
        // color reads on any of them. Warning and error keep their color in every state - the
        // color is the message.
        static _face_t _statusbar_face(const theme_t &tokens, statusbar_item_kind_t kind, control_state_t state)
        {
            _face_t face = {};
            if (kind == statusbar_item_kind_t::accent)
            {
                color_t fill = state == control_state_t::hovered  ? tokens.accent_hovered
                               : state == control_state_t::active ? tokens.accent_active
                                                                  : tokens.accent;
                face.fill = solid(_fade(fill, state == control_state_t::disabled ? _disabled_alpha() : 1.0f));
                face.label = solid(_fade(tokens.text_on_accent, state == control_state_t::disabled ? 0.5f : 1.0f));
                return face;
            }
            if (state == control_state_t::hovered)
            {
                face.fill = solid(_fade(tokens.text, STATUSBAR_HOVER_ALPHA));
            }
            else if (state == control_state_t::active)
            {
                face.fill = solid(_fade(tokens.text, STATUSBAR_ACTIVE_ALPHA));
            }
            color_t label = kind == statusbar_item_kind_t::warning                                  ? tokens.warning
                            : kind == statusbar_item_kind_t::error                                  ? tokens.error
                            : state == control_state_t::hovered || state == control_state_t::active ? tokens.text
                                                                                                    : tokens.text_muted;
            face.label = solid(_fade(label, state == control_state_t::disabled ? 0.5f : 1.0f));
            return face;
        }

        static bool _statusbar_item(builder_t builder, const shapes::figure_set_t *set, uint32_t index, const char *label, const statusbar_item_options_t &options, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            statusbar_item_kind_t kind = options.kind;
            _label_t named = _label(builder, label, options.id, options.key);
            const char *visible = label ? named.visible : "";
            if (!set && !*visible)
            {
                set_error("ui::statusbar_item: an item needs an icon or a visible label");
                return false;
            }
            box_t block = {};
            block.id = options.id || label ? named.id : "##icon";
            // An item with no name of its own - no label and no `id` - falls back to its icon,
            // which separates two icon-only items unless they carry the *same* icon, and that is
            // the one case `key` is there for.
            block.key = options.key ? options.key : (options.id || label ? 0u : (uint64_t)index + 1u);
            block.width = fit(options.width);
            block.height = grow(); // the item fills the bar, the way VS Code's do
            block.direction = direction_t::row;
            block.gap = points(metrics.spacing_x * 0.5f);
            block.padding = edges(metrics.padding_x, 0.0f);
            block.align_x = alignment_t::center;
            block.align_y = alignment_t::center;
            block.source = source;
            item_t block_probe = interaction(builder, block);
            control_state_t state = block_probe.state;
            _face_t face = {};
            {
                state_blend_t blend = animated_state(builder, block_probe.id, state);
                if (blend.settled)
                {
                    face = _statusbar_face(tokens, kind, state);
                }
                else
                {
                    _face_t faces[CONTROL_STATE_COUNT];
                    for (uint32_t state_index = 0; state_index < CONTROL_STATE_COUNT; state_index++)
                    {
                        faces[state_index] = _statusbar_face(tokens, kind, (control_state_t)(state_index + 1));
                    }
                    face = _blend_faces(blend, faces);
                }
            }
            block.style.fill = face.fill;
            block.style.text = face.label;
            item_t item = begin_item(builder, block,
                                     {.tab_stop = _control_tab_stop(builder, state == control_state_t::disabled), .cursor = application::cursor_t::pointer, .role = role_t::button, .label = label ? named.name : nullptr},
                                     source);
            if (set)
            {
                icon(builder, *set, index, {}, source);
            }
            if (*visible)
            {
                text(builder, visible, {.truncate = pyco::text::truncate_t::end}, source);
            }
            end_box(builder);
            return item.activated;
        }

        bool statusbar_item(builder_t builder, const char *label, statusbar_item_kind_t kind, float32_t width, uint64_t key, source_t source)
        {
            return statusbar_item(builder, label, statusbar_item_options_t{.kind = kind, .width = width, .key = key}, source);
        }

        bool statusbar_item(builder_t builder, const shapes::figure_set_t &set, uint32_t icon_index, const char *label, statusbar_item_kind_t kind, float32_t width, uint64_t key, source_t source)
        {
            return _statusbar_item(builder, &set, icon_index, label, {.kind = kind, .width = width, .key = key}, source);
        }

        bool statusbar_item(builder_t builder, const char *label, const statusbar_item_options_t &options, source_t source)
        {
            if (!label)
            {
                set_error("ui::statusbar_item: a text item needs a label");
                return false;
            }
            return _statusbar_item(builder, nullptr, 0, label, options, source);
        }

        bool statusbar_item(builder_t builder, const shapes::figure_set_t &set, uint32_t icon_index, const char *label, const statusbar_item_options_t &options, source_t source)
        {
            return _statusbar_item(builder, &set, icon_index, label, options, source);
        }

        void statusbar_separator(builder_t builder, source_t source)
        {
            box_t rule = {};
            rule.width = fixed(pixels(1.0f));
            rule.height = fixed((float32_t)(int32_t)(_editing_line_height(builder) * STATUSBAR_SEPARATOR_FACTOR + 0.5f));
            rule.style.fill = solid(theme(builder).border); // `border`, not `divider`: it sits inside a filled band
            rule.source = source;
            box(builder, rule, source);
        }
    } // namespace ui
} // namespace pyco
