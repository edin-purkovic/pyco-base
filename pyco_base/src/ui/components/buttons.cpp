// pyco_base/src/ui/components/buttons.cpp - buttons and checks.
//
// A button is an item, a style from the theme's tokens for its kind and state, and a row of
// children - an icon, a label - that inherit the face's text color from the scope. There is no
// cursor to move, no rectangle to compute and no clipping to arrange: the box says row, centre,
// one control row tall, and the solver does the rest.
//
// The state a face is painted in is read *before* the box is handed over - interaction(builder,
// box) answers from the resolve, which ran at begin, for the box about to be declared and folds
// its own disabled and forced state exactly as item() will - so a hover is never a frame late,
// no control needs a child to carry its paint, and what a control paints for is what it is then
// told.

#include "internal.h"
#include <string.h>
#include <ctype.h> // toupper: an avatar's initials

namespace pyco
{
    namespace ui
    {
        constexpr float32_t DISABLED_FILL_ALPHA = 0.45f;
        constexpr float32_t BUTTON_PADDING_FACTOR = 1.75f; // buttons breathe wider than input frames
        constexpr float32_t CHECK_BOX_FACTOR = 0.625f;     // of the control row: control_height alone resizes the whole set
        constexpr float32_t CHECK_MARK_WIDTH = 1.6f;       // points
        constexpr float32_t BADGE_PADDING_X = 7.0f;        // a badge is content-sized: it sits inside a line of text
        constexpr float32_t BADGE_PADDING_Y = 2.5f;
        constexpr float32_t BADGE_FONT_FACTOR = 0.85f;
        constexpr float32_t GROUP_INSET = 1.0f;       // points between a segmented track's edge and its segments' fills; the segments' radius is the track's less this
        constexpr float32_t SPLIT_SEAM_ALPHA = 0.25f; // a black seam over a solid accent or danger face, which has no border color to draw one in

        float32_t _disabled_alpha() { return DISABLED_FILL_ALPHA; }

        color_t _fade(color_t color, float32_t alpha)
        {
            color.a *= alpha;
            return color;
        }

        color_t _contrast_text(color_t fill)
        {
            float32_t luminance = 0.2126f * fill.r + 0.7152f * fill.g + 0.0722f * fill.b;
            return luminance > 0.55f ? color_t{0.1f, 0.1f, 0.1f, 1.0f} : color_t{1.0f, 1.0f, 1.0f, 1.0f};
        }

        // The three paints of a face, each blended by the core. There is no settled branch here
        // on purpose: `blend_paint` answers a settled blend with the state's own paint, so one
        // would be a second copy of the core's index rule for no gain - every caller already
        // takes its own settled path, which is where the saving is, because that path builds no
        // array of faces at all.
        _face_t _blend_faces(const state_blend_t &blend, const _face_t *by_state)
        {
            paint_t fills[CONTROL_STATE_COUNT];
            paint_t borders[CONTROL_STATE_COUNT];
            paint_t labels[CONTROL_STATE_COUNT];
            for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
            {
                fills[index] = by_state[index].fill;
                borders[index] = by_state[index].border;
                labels[index] = by_state[index].label;
            }
            _face_t face = {};
            face.fill = blend_paint(blend, fills);
            face.border = blend_paint(blend, borders);
            face.label = blend_paint(blend, labels);
            return face;
        }

        _face_t _animated_button_face(builder_t builder, uint64_t id, button_kind_t kind, control_state_t state)
        {
            const theme_t &tokens = theme(builder);
            state_blend_t blend = animated_state(builder, id, state);
            if (blend.settled)
            {
                return _button_face(tokens, kind, state); // the frames that are not ramping cost nothing
            }
            _face_t faces[CONTROL_STATE_COUNT];
            for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
            {
                faces[index] = _button_face(tokens, kind, (control_state_t)(index + 1));
            }
            return _blend_faces(blend, faces);
        }

        color_t _state_color(builder_t builder, uint64_t id, control_state_t state, const color_t *by_state)
        {
            return blend_color(animated_state(builder, id, state), by_state);
        }

        color_t _state_fill(builder_t builder, uint64_t id, control_state_t state, color_t rest, color_t hovered, color_t active, color_t disabled)
        {
            const color_t by_state[CONTROL_STATE_COUNT] = {rest, hovered, active, rest, disabled};
            return _state_color(builder, id, state, by_state);
        }

        _face_t _button_face(const theme_t &tokens, button_kind_t kind, control_state_t state)
        {
            color_t rest, hovered, active, label;
            color_t outline = {};
            switch (kind)
            {
            case button_kind_t::primary:
                rest = tokens.accent;
                hovered = tokens.accent_hovered;
                active = tokens.accent_active;
                label = tokens.text_on_accent;
                break;
            case button_kind_t::danger:
                rest = tokens.danger;
                hovered = tokens.danger_hovered;
                active = tokens.danger_active;
                label = tokens.text_on_danger;
                break;
            case button_kind_t::ghost:
                rest = {};
                hovered = tokens.surface_hovered;
                active = tokens.surface_active;
                label = tokens.text;
                break;
            case button_kind_t::secondary:
            default:
                rest = tokens.button_surface;
                hovered = tokens.button_surface_hovered;
                active = tokens.button_surface_active;
                label = tokens.text_on_button_surface;
                outline = tokens.border;
                break;
            }
            bool disabled = state == control_state_t::disabled;
            color_t fill = rest;
            switch (state)
            {
            case control_state_t::hovered:
                fill = hovered;
                break;
            case control_state_t::active:
                fill = active;
                break;
            case control_state_t::disabled:
                fill = _fade(rest, DISABLED_FILL_ALPHA);
                break;
            default:
                break;
            }
            _face_t face = {};
            face.fill = solid(fill);
            face.border = outline.a > 0.0f ? solid(_fade(outline, disabled ? DISABLED_FILL_ALPHA : 1.0f)) : paint_t{};
            // Disabled: the kind's own label at half strength, not theme.text_disabled - the
            // fill dims toward the background, and a light accent dims to a light grey a
            // mid-grey label would vanish into. Halving the label keeps it readable whichever
            // way the fill went.
            face.label = solid(disabled ? _fade(label, 0.5f) : label);
            return face;
        }

        // "Save##2" is a second Save; "##close" is an icon-only square. The whole string names
        // the control, the half before the marker is drawn. With no marker the caller's own
        // pointer is returned, so the common case copies nothing.
        const char *_visible_label(builder_t builder, const char *label)
        {
            if (!label)
            {
                return "";
            }
            const char *marker = strstr(label, "##");
            if (!marker)
            {
                return label;
            }
            if (marker == label)
            {
                return "";
            }
            return format(builder, "%.*s", (int32_t)(marker - label), label);
        }

        _label_t _label(builder_t builder, const char *label, const char *id, uint64_t key)
        {
            _label_t read = {};
            read.key = key;
            if (id)
            {
                read.visible = label ? label : "";
                read.id = id;
            }
            else
            {
                read.visible = _visible_label(builder, label);
                read.id = label;
            }
            read.name = read.visible;
            return read;
        }

        // The width of a border, as a style length: unset when the face has no border, so a
        // borderless face has no border width to draw with either.
        static length_t _border_width(const _face_t &face, const _metrics_t &metrics)
        {
            return face.border.kind != paint_kind_t::unset ? points(metrics.border_width) : length_t{};
        }

        // ---- buttons ---------------------------------------------------------------------

        // The shared face: an item one control row tall, painted for its state, whose children
        // are centred on a row and inherit the label color. The caller declares them and closes
        // the box. An icon-only button is square - a control row on both axes, with no
        // horizontal padding to push its one child off centre - which is what a toolbar and a
        // titlebar want.
        struct _button_result_t
        {
            item_t item;
            _face_t face;
            const char *visible; // the label's drawn half
        };

        static _button_result_t _begin_button(builder_t builder, const _label_t &label, const button_options_t &options, bool icon_only, source_t source)
        {
            _metrics_t metrics = _metrics(builder);
            box_t frame = {};
            frame.id = label.id;
            frame.key = label.key;
            frame.width = options.width > 0.0f ? fixed(options.width) : (icon_only ? fixed(metrics.control_height) : fit());
            frame.height = fixed(metrics.control_height);
            frame.direction = direction_t::row;
            frame.gap = points(metrics.spacing_x);
            frame.padding = edges(icon_only ? 0.0f : metrics.padding_x * BUTTON_PADDING_FACTOR, 0.0f);
            frame.align_x = alignment_t::center;
            frame.align_y = alignment_t::center;
            frame.disabled = options.disabled;
            frame.source = options.source; // unset: begin_item falls back to `source`
            item_t resolved = interaction(builder, frame);
            control_state_t state = resolved.state;
            _face_t face = _animated_button_face(builder, resolved.id, options.kind, state);
            frame.style.fill = face.fill;
            frame.style.border = face.border;
            frame.style.border_width = _border_width(face, metrics);
            frame.style.corner_radius = corners(metrics.corner_radius);
            if (scope(builder).joined)
            {
                // A segment of a run: the outline and the outer corners are the run's, and its
                // own would round a corner in the middle of the shape. A button keeps its fill,
                // which is what tells it apart from the field beside it.
                frame.style.corner_radius = corners(0.0f);
                frame.style.border = paint_t{};
                frame.style.border_width = points(0.0f);
            }
            frame.style.text = face.label; // the label and the icon inherit it
            _button_result_t result = {};
            result.visible = label.visible;
            // The tooltip is the accessible name only where the label draws nothing: "Save"
            // stays "Save" whatever its tooltip says.
            // A tab stop, as a button is in every desktop toolkit: the core's focus ring shows
            // for a keyboard user only, and a focused item already activates on Enter and
            // Space. A disabled one is not in the order at all.
            result.item = begin_item(builder, frame,
                                     {.tab_stop = _control_tab_stop(builder, state == control_state_t::disabled), .cursor = application::cursor_t::pointer, .role = role_t::button, .label = *result.visible ? nullptr : options.tooltip},
                                     source);
            result.face = face;
            return result;
        }

        bool button(builder_t builder, const char *label, const button_options_t &options, source_t source)
        {
            _button_result_t face = _begin_button(builder, _label(builder, label, options.id, options.key), options, false, source);
            if (*face.visible)
            {
                text(builder, face.visible, {.truncate = pyco::text::truncate_t::end}, source);
            }
            end_box(builder);
            tooltip(builder, options.tooltip, {}, source); // the button is `last` here: nothing has been declared since it closed
            return face.item.activated;
        }

        bool button(builder_t builder, const char *label, button_kind_t kind, float32_t width, source_t source)
        {
            return button(builder, label, {.kind = kind, .width = width}, source);
        }

        // The same face; only what goes inside it differs.
        bool icon_button(builder_t builder, const shapes::figure_set_t &set, uint32_t index, const char *label,
                         const button_options_t &options, source_t source)
        {
            _label_t named = _label(builder, label, options.id, options.key);
            const char *visible = named.visible;
            _button_result_t face = _begin_button(builder, named, options, !*visible, source);
            icon(builder, set, index, {}, source);
            if (*visible)
            {
                text(builder, visible, {.truncate = pyco::text::truncate_t::end}, source);
            }
            end_box(builder);
            tooltip(builder, options.tooltip, {}, source); // an icon-only button is the one that most needs one
            return face.item.activated;
        }

        // Two items in one shape: the label part and the arrow part, joined by a seam. Each is
        // a button of its own - they hover and press separately - and the run is one joined
        // group as every group in the set is: the outline and the radius belong to the run, the
        // halves are fills with their outer corners rounded to nest inside it, and the seam is
        // a hairline element between them, never a line at a guessed height.
        bool split_button(builder_t builder, const char *label, bool *menu, const button_options_t &options, source_t source)
        {
            _metrics_t metrics = _metrics(builder);
            const theme_t &tokens = theme(builder);
            if (menu)
            {
                *menu = false;
            }
            float32_t arrow_width = metrics.control_height;
            // The outline is drawn by the run's own rect, which the frame emits before its
            // children's - so the halves sit inside it by the run's padding, or they paint over
            // it. A face with no outline pads nothing and the halves fill the run.
            _face_t outline = _button_face(tokens, options.kind, control_state_t::normal);
            float32_t inset = outline.border.kind != paint_kind_t::unset ? metrics.border_width : 0.0f;
            float32_t half_radius = metrics.corner_radius - inset > 0.0f ? metrics.corner_radius - inset : 0.0f;

            box_t run = {};
            _label_t named = _label(builder, label, options.id, options.key);
            run.id = named.id;
            run.key = named.key;
            run.direction = direction_t::row;
            // A width is the whole control's; anything under the arrow's own width plus the
            // outline would leave the label part no room at all, so that is the floor.
            float32_t minimum_width = arrow_width + 2.0f * inset;
            run.width = options.width > 0.0f ? fixed(options.width > minimum_width ? options.width : minimum_width) : fit();
            run.height = fixed(metrics.control_height);
            run.padding = edges(inset);
            run.disabled = options.disabled;
            run.source = options.source;
            // The run is no item, so its state is its own disabled and the scope's forced state
            // and nothing else - exactly what its outline and the seam fade with.
            item_t run_resolved = interaction(builder, run);
            control_state_t run_state = run_resolved.state;
            _face_t run_face = _animated_button_face(builder, run_resolved.id, options.kind, run_state);
            bool disabled = run_state == control_state_t::disabled;
            // The run's own fill shows only where the halves do not paint: under the seam and
            // in the outline's inset. A translucent seam is then over the button, never over
            // the page behind it.
            run.style.fill = run_face.fill;
            run.style.border = run_face.border;
            run.style.border_width = _border_width(run_face, metrics);
            run.style.corner_radius = corners(metrics.corner_radius);
            begin_box(builder, run, source);

            box_t main = {};
            main.id = "main";
            main.width = options.width > 0.0f ? grow() : fit(); // a grow() child measures as nothing in a fit parent
            main.height = grow();
            main.direction = direction_t::row;
            main.padding = edges(metrics.padding_x * BUTTON_PADDING_FACTOR, 0.0f);
            main.align_x = alignment_t::center;
            main.align_y = alignment_t::center;
            main.source = run.source;
            item_t main_resolved = interaction(builder, main);
            _face_t main_face = _animated_button_face(builder, main_resolved.id, options.kind, main_resolved.state);
            main.style.fill = main_face.fill;
            main.style.corner_radius = {points(half_radius), {}, {}, points(half_radius)}; // the run's leading corners only
            main.style.text = main_face.label;
            const char *visible = named.visible;
            item_t main_item = begin_item(builder, main,
                                          {.tab_stop = _control_tab_stop(builder, disabled), .cursor = application::cursor_t::pointer, .role = role_t::button, .label = *visible ? nullptr : options.tooltip},
                                          source);
            text(builder, visible, {.truncate = pyco::text::truncate_t::end}, source);
            end_box(builder);
            // One tooltip per half rather than one for the run: the run is a box and only an
            // item is ever hovered, and a sheet centred under the half the pointer is on is
            // what a person reads it against anyway. A floating root contributes nothing to
            // the row it is declared in.
            tooltip(builder, options.tooltip, {}, source);

            // The seam: the border color for the surface family (a ghost run has no fill for
            // a translucent line to darken), a translucent black over a solid accent or danger
            // face - the legacy rule, keyed on the kind.
            bool surface_family = options.kind == button_kind_t::secondary || options.kind == button_kind_t::ghost;
            color_t seam = surface_family ? tokens.border : color_t{0.0f, 0.0f, 0.0f, SPLIT_SEAM_ALPHA};
            box_t rule = {};
            rule.width = fixed(pixels(1.0f));
            rule.height = grow();
            rule.style.fill = solid(_fade(seam, disabled ? DISABLED_FILL_ALPHA : 1.0f));
            rule.source = run.source;
            box(builder, rule, source);

            box_t arrow = {};
            arrow.id = "arrow";
            arrow.width = fixed(arrow_width);
            arrow.height = grow();
            arrow.align_x = alignment_t::center;
            arrow.align_y = alignment_t::center;
            arrow.source = run.source;
            item_t arrow_resolved = interaction(builder, arrow);
            _face_t arrow_face = _animated_button_face(builder, arrow_resolved.id, options.kind, arrow_resolved.state);
            arrow.style.fill = arrow_face.fill;
            arrow.style.corner_radius = {{}, points(half_radius), points(half_radius), {}}; // the trailing corners
            arrow.style.text = arrow_face.label;
            item_t arrow_item = begin_item(builder, arrow, {.tab_stop = _control_tab_stop(builder, disabled), .cursor = application::cursor_t::pointer, .role = role_t::button}, source);
            uint32_t chevron = 0;
            if (icon_index(builtin_icons(), "chevron-down", &chevron))
            {
                icon(builder, builtin_icons(), chevron, {}, source);
            }
            end_box(builder);
            tooltip(builder, options.tooltip, {}, source);

            end_box(builder);
            if (menu)
            {
                *menu = arrow_item.activated;
            }
            return main_item.activated;
        }

        // A segmented control: one row of items on a recessed track, the selected one filled.
        // One segment is always selected, so this is a radio group that reads as a button run.
        // `set` and `icons` null: labels alone. Given, `icons[index]` of `set` is drawn before
        // the segment's label in the segment's own text color, as an icon button's is.
        static bool _button_group(builder_t builder, const shapes::figure_set_t *set, const uint32_t *icons, const char *const *labels, uint32_t count, uint32_t *selected,
                                  const button_options_t &options, source_t source)
        {
            if (!labels || !count || !selected)
            {
                return false;
            }
            _metrics_t metrics = _metrics(builder);
            const theme_t &tokens = theme(builder);
            bool changed = false;
            box_t track = {};
            // `id` given, the labels are text: the run is named by it, each segment by its place
            track.id = options.id ? options.id : labels[0];
            track.key = options.key;
            track.direction = direction_t::row;
            track.width = options.width > 0.0f ? fixed(options.width) : fit(); // the whole control's, inset and outline included
            track.height = fixed(metrics.control_height);
            track.padding = edges(GROUP_INSET);
            track.disabled = options.disabled;
            track.source = options.source;
            // The track is no item: its state is its own disabled and the scope's forced state,
            // which is what its fill and outline fade with - and every segment's, since a
            // segment inherits both.
            bool disabled = interaction(builder, track).state == control_state_t::disabled;
            float32_t alpha = disabled ? DISABLED_FILL_ALPHA : 1.0f;
            track.style.fill = solid(_fade(tokens.surface, alpha));
            track.style.border = solid(_fade(tokens.border, alpha));
            track.style.border_width = points(metrics.border_width);
            track.style.corner_radius = corners(metrics.corner_radius);
            begin_box(builder, track, source);
            for (uint32_t index = 0; index < count; index++)
            {
                bool active = index == *selected;
                box_t segment = {};
                _label_t named = _label(builder, labels[index], options.id ? "segment" : nullptr, index + 1);
                segment.id = named.id;
                segment.key = named.key;                               // two segments may say the same thing
                segment.width = options.width > 0.0f ? grow() : fit(); // a grow() child measures as nothing in a fit parent
                segment.height = grow();
                segment.padding = edges(metrics.padding_x, 0.0f);
                segment.direction = direction_t::row;
                segment.gap = points(metrics.spacing_x * 0.5f); // an icon and its label, read as one thing
                segment.align_x = alignment_t::center;
                segment.align_y = alignment_t::center;
                segment.source = track.source;
                item_t segment_resolved = interaction(builder, segment);
                control_state_t state = segment_resolved.state;
                color_t fills[CONTROL_STATE_COUNT];
                for (uint32_t fill_index = 0; fill_index < CONTROL_STATE_COUNT; fill_index++)
                {
                    control_state_t fill_state = (control_state_t)(fill_index + 1);
                    bool lit = fill_state == control_state_t::hovered || fill_state == control_state_t::active;
                    color_t fill = active ? tokens.surface_active : (lit ? tokens.surface_hovered : color_t{});
                    fills[fill_index] = fill.a > 0.0f ? _fade(fill, alpha) : color_t{};
                }
                color_t fill = _state_color(builder, segment_resolved.id, state, fills);
                segment.style.fill = fill.a > 0.0f ? solid(fill) : paint_t{};
                segment.style.corner_radius = corners(metrics.corner_radius - GROUP_INSET > 0.0f ? metrics.corner_radius - GROUP_INSET : 0.0f);
                segment.style.text = solid(state == control_state_t::disabled ? tokens.text_disabled : (active ? tokens.text : tokens.text_muted));
                item_t item = begin_item(builder, segment, {.tab_stop = _control_tab_stop(builder, disabled), .cursor = application::cursor_t::pointer, .role = role_t::radio}, source);
                if (set && icons && icons[index] < set->count)
                {
                    icon(builder, *set, icons[index], {}, source);
                }
                if (*named.visible)
                {
                    text(builder, named.visible, {.truncate = pyco::text::truncate_t::end}, source);
                }
                end_box(builder);
                tooltip(builder, options.tooltip, {}, source); // the group's, under whichever segment is hovered: the track is a box, and only an item is hovered
                if (item.activated && !active)
                {
                    *selected = index;
                    changed = true;
                }
            }
            end_box(builder);
            return changed;
        }

        bool button_group(builder_t builder, const char *const *labels, uint32_t count, uint32_t *selected, const button_options_t &options, source_t source)
        {
            return _button_group(builder, nullptr, nullptr, labels, count, selected, options, source);
        }

        bool button_group(builder_t builder, const shapes::figure_set_t &set, const uint32_t *icons, const char *const *labels, uint32_t count, uint32_t *selected,
                          const button_options_t &options, source_t source)
        {
            return icons ? _button_group(builder, &set, icons, labels, count, selected, options, source) : false;
        }

        // ---- checks ----------------------------------------------------------------------

        // The box-and-label row every check control shares: one item over both, one control
        // row tall with the glyph centred in it - the height every other control in the set
        // takes, so a check box lines up with the field beside it and sits in the middle of a
        // property row rather than at the top of it. The glyph is a fraction of that height
        // and is never what the row is measured by.
        struct _check_t
        {
            item_t item;
            element_t glyph;
            bool disabled;
            float32_t size;
        };

        static _check_t _begin_check(builder_t builder, const char *label, float32_t glyph_width, role_t role, source_t source)
        {
            _metrics_t metrics = _metrics(builder);
            float32_t glyph_height = (float32_t)(int32_t)(metrics.control_height * CHECK_BOX_FACTOR + 0.5f);
            box_t row = {};
            row.id = label;
            row.height = fixed(metrics.control_height);
            row.direction = direction_t::row;
            row.gap = points(metrics.spacing_x);
            row.align_y = alignment_t::center;
            row.source = source;
            bool disabled = interaction(builder, row).state == control_state_t::disabled;
            row.style.text = solid(disabled ? theme(builder).text_disabled : theme(builder).text);
            _check_t check = {};
            check.item = begin_item(builder, row, {.tab_stop = _control_tab_stop(builder, disabled), .cursor = application::cursor_t::pointer, .role = role}, source);
            check.disabled = disabled;
            check.size = glyph_height;
            box_t glyph = {};
            glyph.width = fixed(glyph_width > 0.0f ? glyph_width : glyph_height);
            glyph.height = fixed(glyph_height);
            glyph.source = source;
            check.glyph = box(builder, glyph, source);
            return check;
        }

        static void _end_check(builder_t builder, const char *label, source_t source)
        {
            const char *visible = _visible_label(builder, label);
            if (*visible)
            {
                text(builder, visible, {}, source);
            }
            end_box(builder);
        }

        static color_t _check_fill(const theme_t &tokens, control_state_t state, bool checked)
        {
            color_t fill = checked ? tokens.surface_active : tokens.surface;
            if (state == control_state_t::hovered)
            {
                fill = tokens.surface_hovered;
            }
            else if (state == control_state_t::active)
            {
                fill = tokens.surface_active;
            }
            return _fade(fill, state == control_state_t::disabled ? DISABLED_FILL_ALPHA : 1.0f);
        }

        static color_t _animated_check_fill(builder_t builder, uint64_t id, const theme_t &tokens, control_state_t state, bool checked)
        {
            color_t fills[CONTROL_STATE_COUNT];
            for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
            {
                fills[index] = _check_fill(tokens, (control_state_t)(index + 1), checked);
            }
            return _state_color(builder, id, state, fills);
        }

        bool checkbox(builder_t builder, const char *label, bool *value, source_t source)
        {
            if (!value)
            {
                return false;
            }
            _metrics_t metrics = _metrics(builder);
            const theme_t &tokens = theme(builder);
            _check_t check = _begin_check(builder, label, 0.0f, role_t::checkbox, source);
            bool pressed = check.item.activated;
            if (pressed)
            {
                *value = !*value;
            }
            render_buffer_t buffer = element_render(builder, check.glyph);
            style_t face = {};
            face.fill = solid(_animated_check_fill(builder, check.item.id, tokens, check.item.state, *value));
            face.border = solid(_fade(tokens.border, check.disabled ? DISABLED_FILL_ALPHA : 1.0f));
            face.border_width = points(metrics.border_width);
            face.corner_radius = corners(metrics.corner_radius);
            add_rect(buffer, {0.0f, 0.0f, check.size, check.size}, face);
            if (*value)
            {
                float32_t size = check.size;
                vector2_t mark[3] = {{size * 0.26f, size * 0.53f}, {size * 0.43f, size * 0.70f}, {size * 0.74f, size * 0.32f}};
                add_stroke(buffer, mark, 3,
                           {.width = points(CHECK_MARK_WIDTH),
                            .cap = shapes::cap_t::round,
                            .join = shapes::join_t::round,
                            .paint = solid(check.disabled ? tokens.text_disabled : tokens.text)});
            }
            _end_check(builder, label, source);
            return pressed;
        }

        bool radio(builder_t builder, const char *label, uint32_t *selection, uint32_t value, source_t source)
        {
            if (!selection)
            {
                return false;
            }
            _metrics_t metrics = _metrics(builder);
            const theme_t &tokens = theme(builder);
            _check_t check = _begin_check(builder, label, 0.0f, role_t::radio, source);
            bool changed = check.item.activated && *selection != value;
            if (changed)
            {
                *selection = value;
            }
            bool active = *selection == value;
            float32_t size = check.size;
            render_buffer_t buffer = element_render(builder, check.glyph);
            style_t face = {};
            face.fill = solid(_animated_check_fill(builder, check.item.id, tokens, check.item.state, active));
            face.border = solid(_fade(tokens.border, check.disabled ? DISABLED_FILL_ALPHA : 1.0f));
            face.border_width = points(metrics.border_width);
            face.corner_radius = corners(size * 0.5f); // a circle is a rectangle rounded to its half extent
            add_rect(buffer, {0.0f, 0.0f, size, size}, face);
            if (active)
            {
                float32_t dot = size * 0.45f;
                style_t centre = {};
                centre.fill = solid(check.disabled ? tokens.text_disabled : tokens.text);
                centre.corner_radius = corners(dot * 0.5f);
                add_rect(buffer, {(size - dot) * 0.5f, (size - dot) * 0.5f, dot, dot}, centre);
            }
            _end_check(builder, label, source);
            return changed;
        }

        bool toggle(builder_t builder, const char *label, bool *value, source_t source)
        {
            if (!value)
            {
                return false;
            }
            _metrics_t metrics = _metrics(builder);
            const theme_t &tokens = theme(builder);
            float32_t track_height = (float32_t)(int32_t)(metrics.control_height * CHECK_BOX_FACTOR + 0.5f);
            float32_t track_width = (float32_t)(int32_t)(track_height * 1.8f);
            _check_t check = _begin_check(builder, label, track_width, role_t::toggle, source);
            bool pressed = check.item.activated;
            if (pressed)
            {
                *value = !*value;
            }
            float32_t alpha = check.disabled ? DISABLED_FILL_ALPHA : 1.0f;
            color_t tracks[CONTROL_STATE_COUNT];
            for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
            {
                control_state_t track_state = (control_state_t)(index + 1);
                tracks[index] = *value ? (track_state == control_state_t::hovered  ? tokens.accent_hovered
                                          : track_state == control_state_t::active ? tokens.accent_active
                                                                                   : tokens.accent)
                                       : (track_state == control_state_t::hovered  ? tokens.surface_hovered
                                          : track_state == control_state_t::active ? tokens.surface_active
                                                                                   : tokens.surface);
            }
            color_t track = _state_color(builder, check.item.id, check.item.state, tracks);
            color_t knob = *value ? tokens.text_on_accent : tokens.text_muted;
            render_buffer_t buffer = element_render(builder, check.glyph);
            style_t face = {};
            face.fill = solid(_fade(track, alpha));
            face.corner_radius = corners(track_height * 0.5f);
            if (!*value)
            {
                face.border = solid(_fade(tokens.border, alpha));
                face.border_width = points(metrics.border_width);
            }
            add_rect(buffer, {0.0f, 0.0f, track_width, track_height}, face);
            float32_t inset = 2.5f;
            float32_t knob_size = track_height - inset * 2.0f;
            float32_t knob_x = *value ? track_width - inset - knob_size : inset;
            style_t handle = {};
            handle.fill = solid(_fade(knob, alpha));
            handle.corner_radius = corners(knob_size * 0.5f);
            add_rect(buffer, {knob_x, inset, knob_size, knob_size}, handle);
            _end_check(builder, label, source);
            return pressed;
        }

        // ---- link, badge, avatar ---------------------------------------------------------

        bool link(builder_t builder, const char *label, source_t source)
        {
            const theme_t &tokens = theme(builder);
            box_t frame = {};
            frame.id = label;
            frame.source = source;
            control_state_t state = interaction(builder, frame).state;
            bool underline = state == control_state_t::hovered || state == control_state_t::active;
            frame.style.text = solid(state == control_state_t::disabled ? tokens.text_disabled : tokens.link);
            item_t item = begin_item(builder, frame,
                                     {.tab_stop = _control_tab_stop(builder, state == control_state_t::disabled), .cursor = application::cursor_t::pointer, .role = role_t::link}, source);
            text(builder, _visible_label(builder, label), {}, source);
            if (underline)
            {
                // A rule element under the text, not a line drawn at a guessed baseline: the
                // column fits the text, so a grow() rule across it is exactly as wide as the
                // label, at any size and in any face.
                box_t rule = {};
                rule.width = grow();
                rule.height = fixed(pixels(1.0f));
                rule.style.fill = solid(tokens.link);
                rule.source = source;
                box(builder, rule, source);
            }
            end_box(builder);
            return item.activated;
        }

        // Content-sized, not a fraction of the control row: a badge sits inside a line of text
        // or on a tab, and its job is to be exactly as wide as what it says. `pill()` is a
        // radius past half the smaller extent, which the draw clamps - so it stays a pill at
        // any size without the height being known here.
        element_t badge(builder_t builder, const char *label, badge_kind_t kind, source_t source)
        {
            const theme_t &tokens = theme(builder);
            color_t fill = tokens.surface_active;
            color_t label_color = tokens.text;
            switch (kind)
            {
            case badge_kind_t::accent:
                fill = tokens.accent;
                label_color = tokens.text_on_accent;
                break;
            case badge_kind_t::success:
                fill = tokens.success;
                label_color = _contrast_text(tokens.success);
                break;
            case badge_kind_t::warning:
                fill = tokens.warning;
                label_color = _contrast_text(tokens.warning);
                break;
            case badge_kind_t::error:
                fill = tokens.error;
                label_color = _contrast_text(tokens.error);
                break;
            case badge_kind_t::neutral:
            default:
                break;
            }
            box_t frame = {};
            frame.padding = edges(BADGE_PADDING_X, BADGE_PADDING_Y);
            frame.align_x = alignment_t::center;
            frame.align_y = alignment_t::center;
            frame.style.fill = solid(fill);
            frame.style.corner_radius = pill();
            frame.style.text = solid(label_color);
            frame.style.font_size = points(_metrics(builder).font_size * BADGE_FONT_FACTOR);
            frame.source = source;
            element_t element = begin_box(builder, frame, source);
            text(builder, _visible_label(builder, label), {}, source);
            end_box(builder);
            return element;
        }

        // Initials in a circle, the fill hashed from the name so the same person keeps the
        // same color everywhere without a table of them. The hash and the saturation are the
        // imgui engine's exactly, so a name is the same color in both galleries.
        element_t avatar(builder_t builder, const char *name, float32_t size, source_t source)
        {
            float32_t extent = size > 0.0f ? size : _metrics(builder).control_height;
            const char *text_name = name ? name : "";
            float32_t hue = (float32_t)(hash_fnv1a_32(text_name) % 360u);
            color_t fill = color_from_hsv(hue, 0.5f, 0.55f);
            // The first codepoint of the first two words, whatever script they are in: "Édin
            // Purković" is ÉP, not DP. Only an ASCII letter has a case the C library knows.
            char initials[9] = {}; // two codepoints of up to four bytes, terminated
            uint32_t written = 0;
            uint32_t taken = 0;
            bool at_word = true;
            string_t name_text = string(text_name);
            for (uint32_t offset = 0; offset < name_text.length && taken < 2;)
            {
                uint32_t codepoint = 0;
                offset = pyco::text::decode(name_text, offset, &codepoint);
                if (codepoint == ' ' || codepoint == '\t' || codepoint == '-' || codepoint == '_')
                {
                    at_word = true;
                    continue;
                }
                if (!at_word)
                {
                    continue;
                }
                at_word = false;
                if (codepoint < 0x80)
                {
                    codepoint = (uint32_t)toupper((int32_t)codepoint);
                }
                written += pyco::text::encode(codepoint, initials + written);
                taken++;
            }
            box_t frame = {};
            frame.width = fixed(extent);
            frame.height = fixed(extent);
            frame.align_x = alignment_t::center;
            frame.align_y = alignment_t::center;
            frame.style.fill = solid(fill);
            frame.style.corner_radius = corners(extent * 0.5f);
            frame.style.text = solid({1.0f, 1.0f, 1.0f, 1.0f});
            frame.style.font_size = points(extent * 0.4f);
            frame.source = source;
            element_t element = begin_box(builder, frame, source);
            text(builder, initials, {}, source);
            end_box(builder);
            return element;
        }
    } // namespace ui
} // namespace pyco
