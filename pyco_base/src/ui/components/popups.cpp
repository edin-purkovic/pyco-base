// pyco_base/src/ui/components/popups.cpp - popups, menus and dropdowns.
//
// A popup is a floating layer and nothing else. What the imgui version had to arrange by hand -
// measuring the popup before it was drawn so its placement could be decided from its
// unconstrained size, holding it at the display front because a popup that refuses focus is
// never raised, dismissing it itself because the click-outside rule runs through FocusWindow -
// is the core's here: open() records the anchor and the rules, the solve places the root against
// that anchor's rectangle of this frame and caps it to the room, and the resolve closes it on a
// press outside or on Escape. The component is left with the box: a raised, outlined, rounded
// column with the theme's padding.
//
// A menu row is the second thing the port removes. imgui had no way to say "size by content, hit
// the full row", so a row went through the ItemSize / ItemAdd split by hand; here the popup's
// column is `fit` and stretches its children, so the popup is as wide as its widest row and every
// row spans it. And every row reserves the same leading gutter whether or not it fills one, which
// is what makes a menu's labels line up when only some of its rows carry an icon or a check.

#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace ui
    {
        constexpr float32_t MENU_SHORTCUT_GAP_FACTOR = 4.0f; // a menu whose accelerators crowd their labels is unreadable at any width
        constexpr float32_t MENU_SELECTED_ALPHA = 0.65f;     // a selected row's fill, quieter than a press
        constexpr float32_t MENU_CHECK_WIDTH = 1.6f;         // points
        constexpr float32_t MENU_SEPARATOR_LABEL_FACTOR = 0.9f;

        // ---- the layer ---------------------------------------------------------------------

        // A popup's own box. `menu` packs its rows edge to edge - a row's own fill is the
        // highlight, and a gap between two of them would break the run the pointer walks down;
        // `panel` is ordinary content with the spacing a panel uses. Both scroll: the solve
        // caps a floating root to the room on the roomier side, and a menu of forty items has
        // to be reachable rather than clipped.
        //
        // A `menu` sheet is the small control size outright (compact fits
        // the component system), so every menu is compact wherever it is declared - one under a
        // regular toolbar as much as one under a compact one - and its rows, its separators and
        // anything else put in it read that size from the sheet's scope. A theme that opts into
        // large menus (theme_t::large_menus) leaves the sheet the size of the place it is
        // declared, which is what a `panel` sheet always is: ordinary content, at its caller's
        // size. Said here, on the one box every menu-kind sheet is, so no menu can miss it.
        box_t _popup_box(builder_t builder, popup_kind_t kind, float32_t minimum_width)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder); // padding and spacing alone, which no control size changes
            box_t root = {};
            // begin_floating names the root after its layer, so the id here is only the
            // element's *name*: what the inspector's tree calls it, and what a test finds it
            // by. "box" for every menu on the screen would be no name at all.
            root.id = kind == popup_kind_t::menu ? "menu" : "popup";
            if (kind == popup_kind_t::menu && !tokens.large_menus)
            {
                root.control_size = control_size_t::small;
            }
            root.width = fit(minimum_width);
            root.direction = direction_t::column;
            root.gap = points(kind == popup_kind_t::menu ? 0.0f : metrics.spacing_y);
            root.padding = edges(kind == popup_kind_t::menu ? metrics.spacing_y : metrics.padding_x, metrics.spacing_y);
            root.align_x = alignment_t::stretch; // every row spans the widest one: the ItemSize / ItemAdd split, said once
            root.overflow = overflow_t::scroll_y;
            root.scrollbars = true;
            root.style.fill = solid(tokens.background_raised);
            root.style.border = solid(tokens.border);
            root.style.border_width = points(maximum(metrics.border_width, 1.0f)); // the outline is the only thing separating a raised surface from a light theme's page
            root.style.corner_radius = corners(metrics.corner_radius);
            if (tokens.shadow.a > 0.0f)
            {
                root.style.shadow = {.blur = points(POPUP_SHADOW_BLUR), .offset = {0.0f, POPUP_SHADOW_OFFSET}, .color = tokens.shadow};
            }
            return root;
        }

        void _reveal_element(builder_t builder, uint64_t container, uint64_t element)
        {
            element_result_t target = element_result(builder, element);
            if (!target.present || !(target.clip.height > 0.0f))
            {
                return; // it has not been solved yet: there is no window to reveal into
            }
            if (target.refused)
            {
                return; // last frame met a refusal: its rectangles are no ground for a lasting scroll
            }
            // The clip an element is drawn under *is* the container's content box, so the two
            // edges are the whole question and nothing has to be derived from padding.
            float32_t above = target.clip.y - target.rectangle.y;
            float32_t below = target.rectangle.y + target.rectangle.height - (target.clip.y + target.clip.height);
            if (above <= 0.0f && below <= 0.0f)
            {
                return;
            }
            // Last frame's pixels into the container's own points, by the scale the container was
            // solved at: a scroll offset is the container's points.
            float32_t points_per_pixel = 1.0f / element_result(builder, container).scale;
            scroll_offset_t offset = scroll_offset(builder, container);
            offset.y += (above > 0.0f ? -above : below) * (float64_t)points_per_pixel;
            set_scroll_offset(builder, container, {offset.x, maximum(offset.y, 0.0)});
        }

        void open_popup(builder_t builder, const char *id, source_t source)
        {
            PYCO_UNUSED(source);
            // The control that asked for it: the element most recently declared or closed, by
            // the id it is known by - which is the nearest named one, since a control whose
            // outermost box is anonymous is still the thing the popup belongs to.
            open(builder, ui::id(builder, id),
                 {.kind = layer_kind_t::menu, .anchor_id = element_id(builder, last(builder)), .placement = {.gap = POPUP_GAP}});
        }

        void open_popup_at(builder_t builder, const char *id, vector2_t position, source_t source)
        {
            PYCO_UNUSED(source);
            open(builder, ui::id(builder, id), {.kind = layer_kind_t::menu, .anchor_point = position, .at_point = true, .placement = {.gap = 0.0f}}); // at the position given, the window's origin included
        }

        void open_popup_anchored(builder_t builder, const char *id, uint64_t anchor_id, source_t source)
        {
            PYCO_UNUSED(source);
            // The same popup, anchored to an element the caller *names* rather than to the one
            // just declared: a component reports an id for something inside it (a code editor's
            // gutter zone) and nothing of that element is on the caller's own path, so `last`
            // cannot reach it.
            open(builder, ui::id(builder, id), {.kind = layer_kind_t::menu, .anchor_id = anchor_id, .placement = {.gap = POPUP_GAP}});
        }

        bool begin_popup(builder_t builder, const char *id, popup_kind_t kind, source_t source)
        {
            // No geometry: the anchor and the placement open() recorded are kept, and the
            // solve looks the anchor's rectangle up again every frame - so a menu follows the
            // control it belongs to when a scroll moves it.
            return begin_floating(builder, ui::id(builder, id), _popup_box(builder, kind, 0.0f), {}, source);
        }

        void end_popup(builder_t builder)
        {
            end_floating(builder);
        }

        bool is_popup_open(builder_t builder, const char *id)
        {
            return is_open(builder, ui::id(builder, id));
        }

        void close_popup(builder_t builder)
        {
            uint64_t layer = current_layer(builder);
            if (layer)
            {
                close(builder, layer);
            }
        }

        bool begin_context_menu(builder_t builder, const char *id, popup_kind_t kind, source_t source)
        {
            // The previous item's own report. A right-click on a row while another row's menu
            // covers nothing of it moves the menu from one to the other, because `hovered` is
            // geometric and a popup does not block what is under it.
            //
            // At the press's point **of the item**: its pointer in its own
            // points, which the solve places from where the item is drawn in every frame, so the
            // menu rides it through a zoom, a scroll and a placement. `at_point` is what makes the
            // point the item's, and an anchor at the item's own corner as well.
            item_t previous = interaction(builder, last(builder));
            if (previous.right_clicked)
            {
                vector2_t at = {previous.pointer.x / previous.scale, previous.pointer.y / previous.scale};
                open(builder, ui::id(builder, id), {.kind = layer_kind_t::menu, .anchor_id = previous.id, .anchor_point = at, .at_point = true});
            }
            return begin_popup(builder, id, kind, source);
        }

        // ---- menu rows ---------------------------------------------------------------------

        // Every row reserves the gutter whether or not it fills it: a menu whose labels step
        // in and out as its rows gain and lose their check marks is unreadable.
        //
        // `selected` and `highlighted` are different things and both can be on. Selected is
        // "this is the current value" - the check in the gutter. Highlighted is "the keyboard
        // cursor is here", which a menu gets for free (it takes focus and the arrows walk its
        // tab stops) and a combo field's list, whose popup deliberately leaves the keyboard in
        // the field being typed into, drives itself.
        static bool _menu_row(builder_t builder, const shapes::figure_set_t *set, uint32_t index, const _label_t &label,
                              const char *shortcut, bool selected, bool highlighted, bool tab_stop, bool keep_open, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            float32_t gutter = metrics.font_size;

            box_t row = {};
            row.id = label.id;
            row.key = label.key;
            row.height = fixed(metrics.control_height);
            row.direction = direction_t::row;
            row.gap = points(metrics.spacing_x);
            row.padding = edges(metrics.spacing_y, 0.0f);
            row.align_y = alignment_t::center;
            row.source = source;
            item_t probe = interaction(builder, row);
            bool disabled = probe.state == control_state_t::disabled;

            // The keyboard cursor is drawn as strongly as a press: it is where Enter will land,
            // and a hover-weight fill is indistinguishable from the softer one a selected row
            // already carries in a theme where the two tokens are close.
            color_t rest = highlighted ? tokens.surface_active : (selected ? _fade(tokens.surface_active, MENU_SELECTED_ALPHA) : color_t{});
            color_t fill = highlighted ? rest : _state_fill(builder, probe.id, probe.state, rest, tokens.surface_hovered, tokens.surface_active, rest);
            row.style.fill = fill.a > 0.0f ? solid(fill) : paint_t{};
            row.style.corner_radius = corners(metrics.corner_radius);
            row.style.text = solid(disabled ? tokens.text_disabled : tokens.text);

            // A row is a tab stop only in a layer that took the keyboard: that is what the
            // arrows walk. In a layer that left it where it was - a combo field's list, a
            // picker's presets, a list of times - a row that took focus would take it from the
            // field, and a field that has lost the keyboard closes its picker: the press would
            // close the layer before the release could reach the row.
            // A tab stop only where the caller says so *and* only in a layer that holds the
            // keyboard: the same rule every control follows, so a menu_item that ended up in a
            // layer which left the keyboard cannot take it from the field that opened it.
            item_t item = begin_item(builder, row, {.tab_stop = tab_stop && _control_tab_stop(builder, false), .no_focus_ring = true, .role = role_t::menu_item}, source);

            // The gutter: an icon, a check mark, or nothing - and always the same width.
            if (set)
            {
                icon(builder, *set, index, {.size = gutter}, source);
            }
            else
            {
                box_t mark = {};
                mark.width = fixed(gutter);
                mark.height = fixed(gutter);
                mark.source = source;
                element_t glyph = box(builder, mark, source);
                if (selected)
                {
                    render_buffer_t buffer = element_render(builder, glyph);
                    vector2_t tick[3] = {{gutter * 0.18f, gutter * 0.52f}, {gutter * 0.40f, gutter * 0.74f}, {gutter * 0.82f, gutter * 0.26f}};
                    add_stroke(buffer, tick, 3,
                               {.width = points(MENU_CHECK_WIDTH),
                                .cap = shapes::cap_t::round,
                                .join = shapes::join_t::round,
                                .paint = solid(disabled ? tokens.text_disabled : tokens.text)});
                }
            }
            text(builder, label.visible, {.truncate = pyco::text::truncate_t::end}, source);
            if (shortcut && shortcut[0])
            {
                spacer(builder, metrics.spacing_x * MENU_SHORTCUT_GAP_FACTOR);
                spacer(builder);
                // the muted trailing text gives way first: a menu held to its window cuts it at its end
                // before the label loses anything, as a tab's second text goes before its label
                text(builder, shortcut,
                     {.truncate = pyco::text::truncate_t::end,
                      .width = {.kind = extent_kind_t::fit, .shrinks_first = true},
                      .style = {.text = solid(disabled ? tokens.text_disabled : tokens.text_muted)}},
                     source);
            }
            end_box(builder);

            if (item.activated && !keep_open) // a row that toggles leaves its menu open (menu_item_options_t::keep_open)
            {
                close_popup(builder);
            }
            return item.activated;
        }

        bool menu_item(builder_t builder, const char *label, const char *shortcut, bool selected, source_t source)
        {
            return _menu_row(builder, nullptr, 0, _label(builder, label, nullptr), shortcut, selected, false, true, false, source);
        }

        bool menu_item(builder_t builder, const char *label, const menu_item_options_t &options, source_t source)
        {
            return _menu_row(builder, nullptr, 0, _label(builder, label, options.id, options.key), options.shortcut, options.selected, false, true, options.keep_open, source);
        }

        bool menu_item(builder_t builder, const shapes::figure_set_t &set, uint32_t index, const char *label, const char *shortcut,
                       bool selected, source_t source)
        {
            return _menu_row(builder, &set, index, _label(builder, label, nullptr), shortcut, selected, false, true, false, source);
        }

        bool menu_item(builder_t builder, const shapes::figure_set_t &set, uint32_t index, const char *label, const menu_item_options_t &options, source_t source)
        {
            return _menu_row(builder, &set, index, _label(builder, label, options.id, options.key), options.shortcut, options.selected, false, true, options.keep_open, source);
        }

        // A row whose highlight is driven from outside: a combo field's list leaves the
        // keyboard in the field being typed into, so nothing focuses its rows and the field
        // moves the cursor itself.
        bool _menu_row(builder_t builder, const char *label, bool selected, bool highlighted, source_t source)
        {
            return _menu_row(builder, nullptr, 0, _label(builder, label, nullptr), nullptr, selected, highlighted, false, false, source);
        }

        void menu_separator(builder_t builder, const char *label, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            if (label && label[0])
            {
                // A titled separator is the title with a rule beside it: the label is what
                // groups the rows under it, and a second rule above the title would fence the
                // group off from the menu it is part of.
                box_t row = {};
                row.direction = direction_t::row;
                row.gap = points(metrics.spacing_x);
                row.padding = edges(metrics.spacing_y, metrics.spacing_y * 0.5f);
                row.align_y = alignment_t::center;
                row.source = source;
                begin_box(builder, row, source);
                text(builder, label,
                     {.style = {.text = solid(tokens.text_muted), .font_size = points(metrics.font_size * MENU_SEPARATOR_LABEL_FACTOR)}}, source);
                box_t rule = {};
                rule.width = grow();
                rule.height = fixed(pixels(1.0f));
                rule.style.fill = solid(tokens.border);
                rule.source = source;
                box(builder, rule, source);
                end_box(builder);
                return;
            }
            box_t rule = {};
            rule.height = fixed(pixels(1.0f));
            // `border`, never `divider`: divider is every preset's background_recessed value so
            // that a splitter melts into the chrome strips, and a menu's rule is drawn on
            // background_raised - seven values off white on the light presets, which is no rule
            // at all. The same reason a toolbar's separator uses border.
            rule.style.fill = solid(tokens.border);
            rule.source = source;
            // The rule runs the whole popup rather than stopping at its padding: a menu's
            // separator is the full width of the sheet everywhere it is drawn.
            box_t band = {};
            band.padding = edges(0.0f, metrics.spacing_y * 0.5f);
            band.source = source;
            begin_box(builder, band, source);
            box(builder, rule, source);
            end_box(builder);
        }

        // ---- dropdown ------------------------------------------------------------------------

        // The closed control is a field frame with a chevron: it is a value picker, so it reads
        // as an input and not as a button, and it sits in a joined run beside one exactly as
        // a text field does.
        bool begin_dropdown(builder_t builder, const char *label, const char *preview, float32_t width, source_t source)
        {
            return begin_dropdown(builder, label, preview, dropdown_options_t{.width = width}, source);
        }

        bool begin_dropdown(builder_t builder, const char *label, const char *preview, const dropdown_options_t &options, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _field_decorations_t decorations = {};
            decorations.chevron = true;
            decorations.gesture = _field_gesture_t::acts; // the whole frame opens the list; nothing here is typed into
            _field_t field = _field_begin(builder, _label(builder, label, options.id, options.key), options.width, 0.0f, decorations, source);
            bool dimmed = field.state == control_state_t::disabled;
            // The preview is an item: shown as the items are, whole where they are a person's text.
            text(builder, preview && preview[0] ? _label(builder, preview, options.item_id).visible : "",
                 {.truncate = pyco::text::truncate_t::end,
                  .width = grow(),
                  .style = {.text = solid(dimmed ? tokens.text_disabled : tokens.text)}},
                 source);
            _field_result_t trailing = _field_end(builder, field, decorations, source);

            // A press anywhere on the frame opens it, the chevron included - the whole control
            // is the affordance. The layer is named under the control's own id, so two
            // dropdowns in one row never share a list.
            uint64_t layer = child_id(field.surface.id, "popup");
            if ((field.surface.activated || trailing.disclosed) && !is_open(builder, layer))
            {
                open(builder, layer, {.kind = layer_kind_t::menu, .anchor_id = field.surface.id, .placement = {.gap = POPUP_GAP}});
            }
            // Never narrower than the control it belongs to - a list of shorter labels that shrinks
            // away from the field under it reads as a different control - which the solve says in
            // pixels, whatever zoom the field stands in. Said where the layer is
            // declared, so it holds whoever opened it.
            return begin_floating(builder, layer, _popup_box(builder, popup_kind_t::menu, 0.0f), {.anchor_id = field.surface.id, .placement = {.gap = POPUP_GAP}, .no_narrower_than_anchor = true}, source);
        }

        void end_dropdown(builder_t builder)
        {
            end_floating(builder);
        }

        bool dropdown(builder_t builder, const char *label, const char *const *items, uint32_t count, uint32_t *selected, float32_t width, source_t source)
        {
            return dropdown(builder, label, items, count, selected, dropdown_options_t{.width = width}, source);
        }

        bool dropdown(builder_t builder, const char *label, const char *const *items, uint32_t count, uint32_t *selected, const dropdown_options_t &options, source_t source)
        {
            if (!items || !selected)
            {
                set_error("ui::dropdown: items and selected are required");
                return false;
            }
            bool changed = false;
            if (begin_dropdown(builder, label, *selected < count ? items[*selected] : "", options, source))
            {
                for (uint32_t item_index = 0; item_index < count; item_index++)
                {
                    // `item_id` given: a list of a person's texts, each row named by its place
                    menu_item_options_t row = {.selected = item_index == *selected, .key = options.item_id ? (uint64_t)item_index + 1u : 0u, .id = options.item_id};
                    if (menu_item(builder, items[item_index], row, source))
                    {
                        changed = *selected != item_index;
                        *selected = item_index;
                    }
                }
                end_dropdown(builder);
            }
            return changed;
        }
    } // namespace ui
} // namespace pyco
