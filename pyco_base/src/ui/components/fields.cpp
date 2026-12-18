// pyco_base/src/ui/components/fields.cpp - the shared field frame and
// the fields that are only text.
//
// One anatomy for every field in the library - [swatch | icon | prefix] value [suffix | icon |
// steppers | clear | chevron] - drawn once, so that a field is only "what goes in the middle"
// and a search field is a preset over a text field rather than a control of its own. The
// leading slot has a second life as the field's **door**: a color field opens its picker from
// the swatch, a date field from the calendar glyph and a time field from the clock, each of
// them a zone the frame's full height rather than a chevron at the other end.
//
// On the imgui engine this was arithmetic: the trailing edge measured twice (once to hold the
// room back, once to fill it), a content rectangle handed to the caller, a hit target the value
// had to stop short of so it did not swallow the clear button's clicks. Here it is a row box.
// The decorations are its children, the value is the grow child between them, the solver places
// them, and an earlier item cannot swallow a later one's press because they do not overlap.
//
// The frame is the item and the value element inside it carries the keyboard - the shape the tag
// input already has. That is what lets a press anywhere in the padding put the caret in the
// value, and what makes the border, not a ring around the value, say which field has the
// keyboard.
//
// And one rule lives here for every field whose value is not text and is typed as text - a
// color's hex, a number: `_typed_value`, the text in the store under the value's own element,
// printed from the value only where nobody is typing it or somebody else moved it. It is said
// where it is declared (internal.h).

#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace ui
    {
        constexpr float32_t FIELD_INNER_GAP = 4.0f;      // points between a field's parts, as the imgui engine's ItemInnerSpacing was
        constexpr float32_t ACCENT_LINE_WIDTH = 3.0f;    // points: the strip down the leading edge
        constexpr float32_t FIELD_MARK_WIDTH = 1.2f;     // points: the clear cross and the steppers
        constexpr float32_t CHEVRON_WIDTH = 1.5f;        // points
        constexpr float32_t CLEAR_CROSS_FACTOR = 0.25f;  // of the control square, to each arm's end
        constexpr float32_t SWATCH_CHECKER_SIZE = 0.25f; // of the swatch, the alpha check's square
        constexpr uint32_t TEXT_AREA_ROWS = 3;           // rows a text area shows when the caller does not say

        // ---- the marks ---------------------------------------------------------------------

        static void _mark(render_buffer_t buffer, vector2_t from, vector2_t to, color_t color, float32_t width)
        {
            vector2_t line[2] = {from, to};
            stroke_t stroke = {};
            stroke.paint = solid(color);
            stroke.width = points(width);
            add_stroke(buffer, line, 2, stroke);
        }

        static void _cross(render_buffer_t buffer, vector2_t center, float32_t arm, color_t color)
        {
            _mark(buffer, {center.x - arm, center.y - arm}, {center.x + arm, center.y + arm}, color, FIELD_MARK_WIDTH);
            _mark(buffer, {center.x - arm, center.y + arm}, {center.x + arm, center.y - arm}, color, FIELD_MARK_WIDTH);
        }

        static void _chevron(render_buffer_t buffer, vector2_t center, float32_t size, color_t color)
        {
            float32_t half = size * 0.5f;
            vector2_t arms[3] = {{center.x - half, center.y - half * 0.5f}, {center.x, center.y + half * 0.5f}, {center.x + half, center.y - half * 0.5f}};
            stroke_t stroke = {};
            stroke.paint = solid(color);
            stroke.width = points(CHEVRON_WIDTH);
            stroke.join = shapes::join_t::round;
            stroke.cap = shapes::cap_t::round;
            add_stroke(buffer, arms, 3, stroke);
        }

        // A color sample. The check under a translucent one is neutral greys rather than
        // theme tokens: its whole job is to be recognisably not-the-color, whatever the theme
        // is and whatever the color turns out to be.
        void _swatch(builder_t builder, render_buffer_t buffer, float32_t size, color_t color, color_t border, float32_t radius, float32_t alpha)
        {
            style_t plate = {};
            plate.corner_radius = corners(minimum(radius, size * 0.5f));
            if (color.a < 1.0f)
            {
                _checkerboard(builder, buffer, {0.0f, 0.0f, size, size}, maximum(2.0f, size * SWATCH_CHECKER_SIZE), plate.corner_radius, alpha);
            }
            plate.fill = solid({color.r, color.g, color.b, color.a * alpha});
            plate.border = solid({border.r, border.g, border.b, border.a * alpha});
            plate.border_width = pixels(1.0f);
            add_rect(buffer, {0.0f, 0.0f, size, size}, plate);
        }

        void _swatch_empty(render_buffer_t buffer, float32_t size, color_t border, float32_t radius, float32_t alpha)
        {
            add_rect(buffer, {0.0f, 0.0f, size, size}, {.border = solid({border.r, border.g, border.b, border.a * alpha}), .border_width = pixels(1.0f), .corner_radius = corners(minimum(radius, size * 0.5f))});
        }

        // ---- the frame ---------------------------------------------------------------------
        // What the frame promises. A text-taking field keeps the caret even when it is
        // read-only: a read-only value is still selected and copied - `copy` is the one
        // clipboard command the editing core allows there - and the frame is where that
        // selection is begun, so the arrow would be the lie. Read-only turns the other two off
        // instead, because a dropdown that will not open and a number that will not scrub are
        // exactly what the hand and the axis promise.
        static application::cursor_t _field_cursor(const _field_decorations_t &decorations)
        {
            if (decorations.gesture == _field_gesture_t::types)
            {
                return application::cursor_t::text;
            }
            if (decorations.read_only)
            {
                return application::cursor_t::arrow;
            }
            return decorations.gesture == _field_gesture_t::acts ? application::cursor_t::pointer : application::cursor_t::resize_ew;
        }

        // A trailing control: a square item that draws one mark. They sit outermost, against
        // the frame's edge, with the decorations inside them - where a button is easiest to hit,
        // and where the value never has to stop short of anything.
        enum class _control_t : uint32_t
        {
            clear = 0,
            chevron,
            minus,
            plus,
            browse,
        };

        static item_t _field_control(builder_t builder, const char *name, _control_t kind, float32_t square, bool disabled, source_t source)
        {
            const theme_t &tokens = theme(builder);
            box_t box = {};
            box.id = name;
            box.width = fixed(square);
            box.height = fixed(square);
            box.disabled = disabled;
            box.source = source;
            item_options_t options = {};
            options.cursor = application::cursor_t::pointer;
            options.no_blur = true;       // a stepper acts on the field beside it: the keyboard stays where it is
            options.no_focus_ring = true; // the ring belongs to the field, not to a control inside it
            options.repeat = kind == _control_t::minus || kind == _control_t::plus;
            options.role = role_t::button;
            options.label = name;
            item_t taken = item(builder, box, options, source);

            color_t color = taken.state == control_state_t::disabled ? tokens.text_disabled : (taken.hovered ? tokens.text : tokens.text_muted);
            render_buffer_t buffer = element_render(builder, taken.element);
            vector2_t center = {square * 0.5f, square * 0.5f};
            float32_t arm = square * CLEAR_CROSS_FACTOR;
            switch (kind)
            {
            case _control_t::clear:
                _cross(buffer, center, arm, color);
                break;
            case _control_t::chevron:
                _chevron(buffer, center, square * 0.5f, color);
                break;
            case _control_t::plus:
                _mark(buffer, {center.x, center.y - arm}, {center.x, center.y + arm}, color, FIELD_MARK_WIDTH);
                _mark(buffer, {center.x - arm, center.y}, {center.x + arm, center.y}, color, FIELD_MARK_WIDTH);
                break;
            case _control_t::browse:
            {
                // a picture where the others are a mark: what the dialog it opens is of
                uint32_t folder = 0;
                if (icon_index(builtin_icons(), "folder-open", &folder))
                {
                    add_icon(buffer, builtin_icons(), folder, {0.0f, 0.0f}, square, solid(color));
                }
                break;
            }
            case _control_t::minus:
            default:
                _mark(buffer, {center.x - arm, center.y}, {center.x + arm, center.y}, color, FIELD_MARK_WIDTH);
                break;
            }
            return taken;
        }

        // A trailing toggle: its letters in a small square that lights while on - the accent's ground and the
        // text's color - and takes the press without the keyboard, as the other trailing controls do.
        static bool _field_toggle(builder_t builder, const field_toggle_t &toggle, float32_t square, bool disabled, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            box_t box = {};
            box.id = toggle.id;
            box.height = fixed(square + 2.0f);
            box.padding = edges(2.0f, 0.0f);
            box.align_y = alignment_t::center;
            box.disabled = disabled;
            box.source = source;
            item_options_t options = {};
            options.cursor = application::cursor_t::pointer;
            options.no_blur = true;       // a search's option: the keyboard stays in the field being typed into
            options.no_focus_ring = true; // the ring belongs to the field
            options.role = role_t::button;
            options.label = toggle.tooltip;
            item_t before = interaction(builder, box);
            color_t ground = toggle.on ? tokens.accent : (before.hovered ? tokens.text_muted : color_t{});
            ground.a *= toggle.on ? 0.35f : 0.18f;
            box.style.fill = solid(ground);
            box.style.corner_radius = corners(metrics.corner_radius * 0.5f);
            item_t taken = begin_item(builder, box, options, source);
            color_t ink = taken.state == control_state_t::disabled ? tokens.text_disabled : (toggle.on || taken.hovered ? tokens.text : tokens.text_muted);
            text(builder, toggle.letters, {.style = {.text = solid(ink), .font_size = points(square * 0.8f)}, .source = source}, source);
            end_box(builder);
            if (toggle.tooltip)
            {
                tooltip(builder, toggle.tooltip, {}, source);
            }
            return taken.clicked;
        }

        // The picture a value has of itself in the leading slot: the plate its field draws - a
        // reference's thumbnail, a curve, a gradient - or a color's sample. **One function, for
        // the door and for the picture that is no door**: the two stood here as the same lines
        // twice, and the second copy is where the sample lost the room after it that the plate
        // had been given (below).
        static void _leading_picture(builder_t builder, const _field_decorations_t &decorations, float32_t square, float32_t alpha, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            if (decorations.leading_draw)
            {
                element_t plate = box(builder, {.id = "thumbnail", .width = fixed(square), .height = fixed(square), .source = source}, source);
                decorations.leading_draw(element_render(builder, plate), square, alpha, decorations.leading_user_data);
                return;
            }
            element_t plate = box(builder, {.id = "swatch", .width = fixed(square), .height = fixed(square), .source = source}, source);
            if (decorations.swatch_empty)
            {
                _swatch_empty(element_render(builder, plate), square, tokens.border, metrics.corner_radius, alpha);
            }
            else
            {
                _swatch(builder, element_render(builder, plate), square, *decorations.swatch, tokens.border, metrics.corner_radius, alpha);
            }
        }

        _field_t _field_begin(builder_t builder, const _label_t &label, float32_t width, float32_t height, const _field_decorations_t &decorations, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            float32_t square = metrics.font_size;

            _field_t field = {};
            field.height = height > 0.0f ? height : metrics.control_height;

            box_t frame = {};
            frame.id = label.id;
            frame.key = label.key;
            frame.width = width > 0.0f ? fixed(width) : grow();
            frame.height = fixed(field.height);
            frame.direction = direction_t::row;
            frame.gap = points(FIELD_INNER_GAP);
            // A leading zone is the full left end of the field, so the frame gives up its leading
            // padding and the zone carries it instead - the target then starts at the frame's own
            // edge rather than inside it. The frame clips, so the zone's square corners are
            // trimmed to its rounding exactly, the same way the accent strip's are.
            bool leading_zone = decorations.leading_opens && (decorations.swatch || decorations.leading_set || decorations.leading_draw);
            frame.padding = {points(leading_zone ? 0.0f : metrics.padding_x), points(decorations.padding_y), points(metrics.padding_x), points(decorations.padding_y)};
            frame.align_y = alignment_t::center;
            frame.disabled = decorations.disabled;
            // The frame clips: the accent strip is the frame's own shape drawn into its buffer
            // and trimmed to a strip, which is the only way its corner can agree with the
            // frame's - a rounded rectangle three points wide can round by one and a half.
            frame.overflow = overflow_t::clip;
            frame.source = source;

            // Both answers before anything is declared: what state the frame is in - which
            // folds a scope forcing one, and is where `disabled` really comes from - and
            // whether the element inside it has the keyboard. Asked here rather than inside
            // the label row because that row is anonymous, so it does not change the id path.
            bool joined = scope(builder).joined; // asked before anything is declared: the run is this element's parent
            item_t probe = interaction(builder, frame);
            field.value_id = decorations.value_id ? decorations.value_id : child_id(id(builder, label.id, label.key), "value");
            item_t value_before = interaction(builder, field.value_id);
            bool dimmed = probe.state == control_state_t::disabled;
            field.focused = !dimmed && (value_before.focused || value_before.state == control_state_t::focused);
            bool hovered = probe.hovered && !decorations.read_only;
            field.state = dimmed ? control_state_t::disabled : (probe.state != control_state_t::normal ? probe.state : (hovered ? control_state_t::hovered : control_state_t::normal));
            // A field being pressed is a caret being placed, so a forced `active` reads as
            // "this field has the keyboard" exactly as a forced `focused` does.
            if (field.state == control_state_t::focused || field.state == control_state_t::active)
            {
                field.state = control_state_t::normal;
                field.focused = true;
            }
            // **A text drag the value takes lights the frame as the keyboard does**, wherever in
            // the frame it is held (`drop_onto`, below). The value is the drop target and says
            // "here" with a caret; the core's highlight on it would be a second box inside this
            // one, so it asks for none and the frame is what shows which field the text is about
            // to land in.
            bool lit = field.focused || (!dimmed && value_before.drag_over);

            const char *visible = label.visible;
            // A member of a run draws no label: the members are one control, and a label
            // between two of them would break the packing. It is still the id, so nothing
            // else about the member changes.
            field.label = !joined && visible && visible[0] ? visible : nullptr;
            if (field.label)
            {
                box_t row = {};
                row.width = width > 0.0f ? fit() : grow(); // a grow row inside a fit parent measures as nothing
                row.direction = direction_t::row;
                row.gap = points(metrics.spacing_x);
                row.align_y = alignment_t::center;
                row.style.text = dimmed ? solid(tokens.text_disabled) : paint_t{};
                row.source = source;
                begin_box(builder, row, source);
            }

            item_options_t surface = {};
            surface.no_blur = true; // a press on the padding puts the caret in the value; it must not blur it first
            surface.no_focus_ring = true;
            surface.drop_target = decorations.drop_target; // what the field takes whole; the highlight is the core's, on this frame
            // **One control from its border in, for a drop as for a press.** A drag the frame does
            // not take itself is the value's wherever in the frame it is held - the padding, the
            // clear mark, a chevron, the leading zone - or the frame would light only in the band
            // its value fills and a drop on the rest of it would go nowhere. Said unconditionally:
            // a value that takes nothing (read-only, a number's, one that is no editing element)
            // declares no target, and the walk goes on outward as it did.
            surface.drop_onto = field.value_id;
            surface.cursor = _field_cursor(decorations);
            surface.role = role_t::group;

            float32_t alpha = dimmed ? _disabled_alpha() : 1.0f;
            color_t fill = _state_fill(builder, probe.id, field.state, tokens.surface, tokens.surface_hovered, tokens.surface, tokens.surface);
            // An invalid field has to read as invalid in a flat theme too, so its outline is a
            // point wide even where border_width is 0: the token says how borders look, not
            // whether a refused value may go unmarked. The same for the focused border - which
            // field has the keyboard is not decoration.
            float32_t outline = decorations.invalid ? maximum(metrics.border_width, 1.0f)
                                                    : (lit ? maximum(maximum(metrics.border_width, tokens.focus_ring_width), 1.0f) : metrics.border_width);
            color_t edge = decorations.invalid ? tokens.error : (lit ? tokens.focus_ring : tokens.border);
            frame.style.fill = solid(_fade(fill, alpha));
            frame.style.border = solid(_fade(edge, alpha));
            frame.style.border_width = points(outline);
            frame.style.corner_radius = corners(metrics.corner_radius);
            if (joined)
            {
                // A segment of a run draws only its fill: the outline and the outer corners
                // are the run's, and its own would put a border on every seam and round a
                // corner in the middle of the shape. Two exceptions, both of which the run's
                // shared outline cannot say: which member refused its value, and which one has
                // the keyboard.
                frame.style.corner_radius = corners(0.0f);
                if (!decorations.invalid && !lit)
                {
                    frame.style.border = paint_t{};
                    frame.style.border_width = points(0.0f);
                }
            }
            frame.style.text = dimmed ? solid(tokens.text_disabled) : paint_t{};
            field.surface = begin_item(builder, frame, surface, source);

            if (decorations.accent_line.a > 0.0f)
            {
                // The whole frame's shape, clipped to the strip: a rectangle three points wide
                // cannot carry the frame's corner radius, and a square corner beside a rounded
                // one is exactly what the eye picks out. Any width past twice the radius draws
                // the same left corners, so this needs nothing the solve has not decided yet.
                render_buffer_t buffer = element_render(builder, field.surface.element);
                style_t strip = {};
                strip.fill = solid(_fade(decorations.accent_line, alpha));
                strip.corner_radius = corners(metrics.corner_radius);
                clip_push(buffer, {0.0f, 0.0f, ACCENT_LINE_WIDTH, field.height});
                add_rect(buffer, {0.0f, 0.0f, maximum(metrics.corner_radius * 2.0f, ACCENT_LINE_WIDTH), field.height}, strip);
                clip_pop(buffer);
            }

            color_t muted = dimmed ? tokens.text_disabled : tokens.text_muted;
            // The room a door keeps after its picture, before the value begins. One number for
            // the zone and for a picture that is no door (below), so the two cannot drift.
            float32_t door_room = metrics.spacing_x * 0.75f;
            if (leading_zone)
            {
                // What the value *is* is what a person aims at to choose one - the color, the
                // calendar, the clock - so that is the control the layer opens from, and not a
                // chevron eight points wide at the far end. A zone the full height of the row
                // carries it: the target is the whole left end of the field, and it lights up
                // under the pointer the way any other control does.
                box_t zone = {};
                zone.id = "leading";
                zone.width = fit(square);
                zone.height = grow();
                zone.padding = {points(metrics.padding_x), points(0.0f), points(door_room), points(0.0f)};
                zone.align_x = alignment_t::center;
                zone.align_y = alignment_t::center;
                zone.disabled = decorations.disabled;
                zone.source = source;
                item_options_t taking = {};
                taking.cursor = application::cursor_t::pointer;
                taking.no_blur = true;       // it acts on the field beside it: the keyboard stays where it is
                taking.no_focus_ring = true; // the ring belongs to the field, not to a control inside it
                taking.role = role_t::button;
                taking.label = decorations.leading_label;
                // `state` and not `hovered`: it is the resolved one, which folds a scope's forced
                // state in - so a gallery and a golden image picture the zone lit without a
                // pointer, the same escape every other control in the set keeps. Read before the
                // box is handed over, or the fill would be a frame behind the pointer.
                control_state_t zone_state = interaction(builder, id(builder, "leading")).state;
                if (zone_state == control_state_t::hovered || zone_state == control_state_t::active)
                {
                    color_t wash = tokens.text;
                    wash.a = (zone_state == control_state_t::active ? LEADING_ZONE_ACTIVE : LEADING_ZONE_HOVER) * alpha;
                    zone.style.fill = solid(wash); // square: the frame's clip rounds its outer corners to match
                }
                item_t taken = begin_item(builder, zone, taking, source);
                field.leading_disclosed = taken.clicked;
                if (decorations.leading_draw || decorations.swatch)
                {
                    _leading_picture(builder, decorations, square, alpha, source);
                }
                else
                {
                    // The glyph is the door's face, so it answers the pointer as the chevron it
                    // replaces did: `text` under it, `text_muted` at rest.
                    color_t tint = dimmed ? tokens.text_disabled : (zone_state == control_state_t::normal ? tokens.text_muted : tokens.text);
                    icon(builder, *decorations.leading_set, decorations.leading_icon, {.size = square, .paint = solid(tint), .id = "icon", .source = source}, source);
                }
                end_box(builder);
            }
            else
            {
                if (decorations.leading_draw || decorations.swatch)
                {
                    // **A value does not move because its door is locked.** This picture is a
                    // door wherever its field has a layer to open - a reference field's plate, a
                    // color's sample - and stands here only because this one is read-only,
                    // disabled, has nothing to pick from or was told to open nothing. So it keeps
                    // the room it has as a door: the same box around the same picture, less
                    // everything that made it a control - no item, no wash, no hand. A column of
                    // slots, some of them locked, is where six points of drift show. The plate
                    // was given this and the sample was not, its lines being
                    // a second copy: a color field with `no_popup` stood its hex six points left
                    // of every other color field's until the two were one function.
                    begin_box(builder, {.padding = {points(0.0f), points(0.0f), points(door_room), points(0.0f)}, .source = source}, source);
                    _leading_picture(builder, decorations, square, alpha, source);
                    end_box(builder);
                }
                if (decorations.leading_set)
                {
                    icon(builder, *decorations.leading_set, decorations.leading_icon, {.size = square, .paint = solid(muted), .id = "leading", .source = source}, source);
                }
            }
            if (decorations.leading_text && decorations.leading_text[0])
            {
                text(builder, decorations.leading_text, {.style = {.text = solid(muted)}, .id = "prefix", .source = source}, source);
            }
            return field;
        }

        _field_result_t _field_end(builder_t builder, const _field_t &field, const _field_decorations_t &decorations, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            bool disabled = field.state == control_state_t::disabled;
            color_t muted = disabled ? tokens.text_disabled : tokens.text_muted;
            float32_t square = metrics.font_size;
            _field_result_t result = {};

            // Reading order left to right, which is the reverse of the imgui version's walk
            // inward from the edge: a suffix, then an icon, then the steppers, the clear button
            // and the chevron outermost.
            if (decorations.trailing_text && decorations.trailing_text[0])
            {
                text(builder, decorations.trailing_text, {.style = {.text = solid(muted)}, .id = "suffix", .source = source}, source);
            }
            if (decorations.trailing_set)
            {
                color_t tint = decorations.invalid && !disabled ? tokens.error : muted;
                icon(builder, *decorations.trailing_set, decorations.trailing_icon, {.size = square, .paint = solid(tint), .id = "trailing", .source = source}, source);
            }
            for (uint32_t index = 0; index < decorations.toggle_count && index < FIELD_TOGGLES; index++)
            {
                if (_field_toggle(builder, decorations.toggles[index], square, decorations.disabled, source))
                {
                    result.toggled |= 1u << index;
                }
            }
            if (decorations.steppers)
            {
                // `pressed`, not `clicked`: a stepper is what a held finger repeats, and a
                // repeat tick is delivered as another press. Minus first, so the pair reads
                // minus-plus left to right.
                if (_field_control(builder, "minus", _control_t::minus, square, decorations.disabled, source).pressed)
                {
                    result.stepped = -1;
                }
                if (_field_control(builder, "plus", _control_t::plus, square, decorations.disabled, source).pressed)
                {
                    result.stepped = 1;
                }
            }
            if (decorations.clear_button && decorations.has_value)
            {
                result.cleared = _field_control(builder, "clear", _control_t::clear, square, decorations.disabled, source).clicked;
            }
            if (decorations.chevron)
            {
                result.disclosed = _field_control(builder, "chevron", _control_t::chevron, square, decorations.disabled, source).clicked;
            }
            if (decorations.browse)
            {
                result.browsed = _field_control(builder, "browse", _control_t::browse, square, decorations.disabled, source).clicked;
            }
            end_box(builder); // the frame

            // The whole frame is the click target: every desktop text box puts the caret in
            // when its padding is clicked, and a press that landed on the value or on a
            // trailing control was that item's, not the frame's.
            if (field.surface.clicked)
            {
                focus(builder, field.value_id, focus_reason_t::pointer); // a press: no ring
            }
            if (field.label)
            {
                text(builder, field.label, {.source = source}, source);
                end_box(builder); // the row
            }
            return result;
        }

        void _field_auto_focus(builder_t builder, uint64_t value_id, bool wanted, bool now, bool disabled)
        {
            if (!disabled && (now || (wanted && !element_result(builder, value_id).present)))
            {
                focus(builder, value_id); // the first frame this field is drawn, or the frame the app said
            }
        }

        // ---- a value that is not text, typed as text ---------------------------------------
        // The rule is said where it is declared (internal.h). What is here is how it is kept.

        // The text and the two values, all of it bytes: the struct has no padding either, so an
        // entry is compared whole and written only on a frame it is another than the one read -
        // an idle field costs the store a read.
        struct _typed_state_t
        {
            char text[TYPED_VALUE_TEXT];     // what the element is handed, and what it left there
            uint8_t known[TYPED_VALUE_SIZE]; // the value as it stood when this field last ran: another one is someone else's - or, the frame after this field wrote, that write as its caller holds it
            uint8_t start[TYPED_VALUE_SIZE]; // the value as the keyboard found it, or as someone else last set it: what Escape puts back
            bool has_known;
            bool wrote; // the last call left other bytes than it found: what is handed in next is that write as its caller holds it
        };
        static_assert(sizeof(_typed_state_t) == TYPED_VALUE_TEXT + 2 * TYPED_VALUE_SIZE + 2, "a typed value's entry is compared as bytes: no padding in it");

        static state_kind_t _typed_kind(context_t owner)
        {
            return register_state(owner, "ui.typed_value", sizeof(_typed_state_t), alignof(_typed_state_t), state_lifetime_t::while_declared);
        }

        _typed_result_t _typed_value(builder_t builder, uint64_t value_id, const _typed_value_t &value, const _editing_options_t &editing)
        {
            _typed_result_t result = {};
            PYCO_ASSERT(value.value && value.print && value.parse);
            PYCO_ASSERT(value.size > 0 && value.size <= TYPED_VALUE_SIZE);
            state_kind_t kind = _typed_kind(context(builder));
            const _typed_state_t *before = (const _typed_state_t *)state(builder, value_id, kind);
            _typed_state_t now = {};
            if (before)
            {
                now = *before;
            }
            // Asked before the element is declared: the text is the person's only while someone
            // can be typing it.
            bool has_keyboard = interaction(builder, value_id).focused;
            // A value that is not the one this field last left was set by something else - the
            // app, a picker's square dragged under a focused hex, a stepper - and is followed,
            // typing or not, with Escape from then on going back to *it*: the same frames the
            // editing element moves its own undo mark, since the text it is handed is another.
            // **Unless this field wrote last frame**: then it is that write as its caller holds
            // it - through a narrower type, a clamp, a conversion, a rule of the app's - and it is
            // the field's own. Nothing is printed for it and `start` stays where it is; its bytes
            // become `known` below, as every frame's do.
            bool another = now.has_known && memcmp(now.known, value.value, value.size) != 0;
            bool someone_else = another && !now.wrote;
            if (!before || !has_keyboard || someone_else)
            {
                memset(now.text, 0, sizeof(now.text));
                value.print(value.value, now.text, sizeof(now.text), value.user_data);
                now.text[sizeof(now.text) - 1] = 0;
                memset(now.start, 0, sizeof(now.start));
                memcpy(now.start, value.value, value.size);
            }
            // **What the element is handed.** `now.text` is the entry's own bytes on every frame
            // nothing above printed - and the entry holds the array exactly as the element left
            // it the frame before, because a frame that leaves it otherwise writes the entry
            // (below). So the element, which reads an array that is not what it last read or wrote
            // as the caller changing the value behind it, can read that only on a frame this
            // function printed: one where somebody else did.
            result.typed = _editing(builder, "value", 0, now.text, sizeof(now.text), editing);

            uint8_t held[TYPED_VALUE_SIZE] = {};
            memcpy(held, value.value, value.size);
            bool read_a_value = false; // a text that changed this frame, and read as a value
            if (result.typed.cancelled)
            {
                // Escape. The element put its text back; this puts the value back - the value
                // and not a reading of that text, which is the value only to as many places as it
                // is printed with. And the text is that value's printing from here on, whatever
                // the element went back to: the two are one in every case but a value somebody
                // else set whose printing was the very text being typed, where the element had
                // seen no other array and kept the mark it had.
                memcpy(value.value, now.start, value.size);
                memset(now.text, 0, sizeof(now.text));
                value.print(value.value, now.text, sizeof(now.text), value.user_data);
                now.text[sizeof(now.text) - 1] = 0;
            }
            else if (result.typed.changed)
            {
                // Only a text that changed is read. A text nobody touched is a printing of the
                // value, and reading it back writes the printing over the value: a field that
                // only took the keyboard would have changed what it shows.
                alignas(TYPED_VALUE_SIZE) uint8_t read[TYPED_VALUE_SIZE] = {};
                memcpy(read, value.value, value.size);
                if (value.parse(now.text, read, value.user_data))
                {
                    memcpy(value.value, read, value.size);
                    read_a_value = true;
                }
            }
            // `changed` is the value's: its bytes are other than they were. **But over a stand-in**
            // (`idle_text`, a multi-selection's) the element says `changed` for an edit whatever it
            // left, and where that edit reads as a value this says it too - the very value held,
            // typed over the dash, is the one edit that sets them all. A text that reads as none
            // has no value to give the selection yet, and says nothing.
            bool value_moved = memcmp(held, value.value, value.size) != 0;
            result.changed = value_moved || (editing.idle_text != nullptr && read_a_value);

            // `known` is the value as it stands when this field has run: what the next call is
            // handed is held against it, and another one is somebody else's. The frame after a
            // write it is not asked - `wrote` answers first, the value handed in then being that
            // write as its caller holds it - which is why, on a frame that writes, keeping the
            // value left and keeping the value found are the same function.
            memset(now.known, 0, sizeof(now.known));
            memcpy(now.known, value.value, value.size);
            now.has_known = true;
            now.wrote = value_moved; // of the bytes: an edit over a stand-in that left them is no write to be read back
            if (!before || memcmp(before, &now, sizeof(now)) != 0)
            {
                _typed_state_t *kept = (_typed_state_t *)write_state(builder, value_id, kind);
                if (kept)
                {
                    *kept = now;
                }
            }
            return result;
        }

        void _typed_value_forget(builder_t builder, uint64_t value_id)
        {
            release_state(builder, value_id, _typed_kind(context(builder)));
        }

        // ---- the fields that are only text -------------------------------------------------

        static _field_decorations_t _text_field_decorations(const text_field_options_t &options, const char *text)
        {
            _field_decorations_t decorations = {};
            decorations.leading_set = options.leading_set;
            decorations.leading_icon = options.leading_icon;
            decorations.leading_text = options.leading_text;
            decorations.trailing_set = options.trailing_set;
            decorations.trailing_icon = options.trailing_icon;
            decorations.trailing_text = options.trailing_text;
            decorations.clear_button = options.clear_button && !options.read_only;
            decorations.has_value = text[0] != 0 && !options.mixed;
            decorations.invalid = options.invalid;
            decorations.read_only = options.read_only;
            decorations.disabled = options.disabled;
            decorations.accent_line = options.accent_line;
            decorations.toggles = options.toggles;
            decorations.toggle_count = minimum(options.toggle_count, FIELD_TOGGLES);
            return decorations;
        }

        void _field_toggle_chords(builder_t builder, const field_toggle_t *toggles, uint32_t toggle_count, chord_t *reserved, uint32_t *count, field_toggle_t *shown)
        {
            for (uint32_t index = 0; index < toggle_count && index < FIELD_TOGGLES; index++)
            {
                shown[index] = toggles[index];
                const chord_t &chord = toggles[index].chord;
                if (chord.key == application::key_t::none)
                {
                    continue;
                }
                reserved[(*count)++] = chord;
                char name[64];
                if (toggles[index].tooltip && application::chord_label(chord.key, chord.modifiers, name, sizeof(name)))
                {
                    shown[index].tooltip = format(builder, "%s (%s)", toggles[index].tooltip, name);
                }
            }
        }

        uint32_t _field_toggles_chorded(const field_toggle_t *toggles, uint32_t toggle_count, const key_event_t *unhandled, uint32_t unhandled_count)
        {
            uint32_t chorded = 0;
            for (uint32_t event_index = 0; event_index < unhandled_count; event_index++)
            {
                for (uint32_t index = 0; index < toggle_count && index < FIELD_TOGGLES; index++)
                {
                    const chord_t &chord = toggles[index].chord;
                    if (chord.key != application::key_t::none && unhandled[event_index].key == chord.key && unhandled[event_index].modifiers == chord.modifiers)
                    {
                        chorded ^= 1u << index; // typed twice in a frame, it is two presses: back where it was
                    }
                }
            }
            return chorded;
        }

        field_event_t text_field(builder_t builder, const char *label, char *text, size_t capacity, const text_field_options_t &options, source_t source)
        {
            field_event_t event = {};
            if (!text || capacity == 0)
            {
                set_error("ui: text_field: a text buffer is required");
                return event;
            }
            source_t where = options.source.file ? options.source : source;
            _field_decorations_t decorations = _text_field_decorations(options, text);
            // The toggles' chords, declared by the value and handed back unhandled: a toggle's press, never an edit. The
            // tooltips name them.
            chord_t reserved[FIELD_TOGGLES] = {};
            uint32_t reserved_count = 0;
            field_toggle_t shown[FIELD_TOGGLES] = {};
            _field_toggle_chords(builder, decorations.toggles, decorations.toggle_count, reserved, &reserved_count, shown);
            decorations.toggles = decorations.toggle_count ? shown : nullptr;
            _field_t field = _field_begin(builder, _label(builder, label, options.id, options.key), options.width, 0.0f, decorations, where);

            _editing_options_t editing = {};
            editing.placeholder = options.placeholder;
            // A multi-selection has no value to show: the em dash stands in until the field is
            // edited, and the first edit - like select-all on focus - replaces the whole value
            // rather than adding to one of them.
            editing.idle_text = options.mixed ? FIELD_MIXED_TEXT : nullptr;
            editing.width = grow();
            editing.read_only = options.read_only;
            editing.password = options.password;
            editing.select_all_on_focus = options.select_all_on_focus || options.mixed;
            editing.maximum_length = options.maximum_length;
            editing.passed = options.passed;
            editing.passed_count = options.passed_count;
            editing.reserved = reserved;
            editing.reserved_count = reserved_count;
            editing.label = field.label;
            editing.source = where;
            _editing_result_t typed = _editing(builder, "value", 0, text, capacity, editing);

            event.changed = typed.changed;
            event.committed = typed.committed;
            event.cancelled = typed.cancelled;
            event.activated = typed.activated;
            event.deactivated = typed.deactivated;
            event.toggled = _field_toggles_chorded(decorations.toggles, decorations.toggle_count, typed.unhandled, typed.unhandled_count);

            // The clear button follows this frame's value, not the one the frame opened with:
            // a field that grew its first character shows the button at once rather than a
            // frame later.
            decorations.has_value = text[0] != 0 && !options.mixed;
            _field_result_t ended = _field_end(builder, field, decorations, where);
            event.toggled ^= ended.toggled; // pressed and chorded in one frame: two presses
            if (ended.cleared)
            {
                text[0] = 0;
                event.changed = true;
                event.committed = true;
                focus(builder, field.value_id, focus_reason_t::pointer); // clearing from inside the field keeps the keyboard in it, and a press shows no ring
            }
            _field_auto_focus(builder, field.value_id, options.auto_focus, options.focus, field.state == control_state_t::disabled);
            return event;
        }

        // A text area is the same frame with rows instead of a row: the vertical padding a
        // one-row field spends centring its value is spent above and below the rows instead,
        // so a one-row area and a text field are exactly as tall as each other.
        field_event_t text_area(builder_t builder, const char *label, char *text, size_t capacity, const text_area_options_t &options, source_t source)
        {
            field_event_t event = {};
            if (!text || capacity == 0)
            {
                set_error("ui: text_area: a text buffer is required");
                return event;
            }
            source_t where = options.source.file ? options.source : source;
            _metrics_t metrics = _metrics(builder);
            float32_t line = _editing_line_height(builder);
            float32_t padding_y = maximum(0.0f, (metrics.control_height - line) * 0.5f);

            _editing_options_t editing = {};
            editing.placeholder = options.placeholder;
            editing.width = grow();
            editing.height = grow();
            editing.read_only = options.read_only;
            editing.maximum_length = options.maximum_length;
            editing.multi_line = true;
            editing.wrap = options.wrap;
            editing.tab_indents = options.tab_indents;
            editing.submits = true;
            editing.passed = options.passed;
            editing.passed_count = options.passed_count;
            editing.source = where;

            _label_t named = _label(builder, label, options.id, options.key);
            uint64_t value_id = child_id(id(builder, named.id, named.key), "value"); // asked before the frame is opened, where id() would answer about something else
            uint32_t rows = options.rows > 0 ? options.rows : TEXT_AREA_ROWS;
            if (options.maximum_rows > 0)
            {
                // Grow with the content, counted the way the element itself lays it out - plus
                // the one row the next keystroke will need. The height is decided before this
                // frame's input is applied, so the line a keystroke adds exists in the editor a
                // frame before this arithmetic can see it; the spare row absorbs that, and it
                // is room to type, which is what a growing area should show anyway. At the cap
                // there is no spare row and the area scrolls, which is then the right answer
                // rather than a flicker.
                uint32_t content = _editing_rows(builder, value_id, text, editing);
                rows = clamp(content + 1, rows, maximum(rows, options.maximum_rows));
            }

            _field_decorations_t decorations = {};
            decorations.invalid = options.invalid;
            decorations.read_only = options.read_only;
            decorations.disabled = options.disabled;
            decorations.padding_y = padding_y;
            // The rows, the padding, and the strip a horizontal thumb takes when the lines run
            // past the width: the core draws its tracks over the content, so the rows asked
            // for stay whole only if the element is that much taller.
            float32_t height = (float32_t)rows * line + padding_y * 2.0f + _editing_bar_height(builder, value_id);
            _field_t field = _field_begin(builder, named, options.width, height, decorations, where);

            editing.label = field.label;
            _editing_result_t typed = _editing(builder, "value", 0, text, capacity, editing);
            event.changed = typed.changed;
            event.committed = typed.committed;
            event.submitted = typed.submitted;
            event.cancelled = typed.cancelled;
            event.activated = typed.activated;
            event.deactivated = typed.deactivated;

            _field_end(builder, field, decorations, where);
            _field_auto_focus(builder, field.value_id, options.auto_focus, options.focus, field.state == control_state_t::disabled);
            return event;
        }

        field_event_t search_field(builder_t builder, const char *label, char *text, size_t capacity, const text_field_options_t &options, source_t source)
        {
            text_field_options_t search = options;
            if (!search.leading_set)
            {
                uint32_t index = 0;
                if (icon_index(builtin_icons(), "search", &index))
                {
                    search.leading_set = &builtin_icons();
                    search.leading_icon = index;
                }
            }
            if (!search.placeholder)
            {
                search.placeholder = "Search";
            }
            search.clear_button = true;
            return text_field(builder, label, text, capacity, search, source);
        }

        // ---- the path field ---------------------------------------------------------------
        //
        // A text field with two more ways in: a file let go on its frame, and the platform's
        // dialog behind a folder on its trailing edge. Both replace the value whole, as a pick.

        // **The answer of a dialog in flight has two owners**: the dialog, which writes it some
        // frames later from inside `application::poll`, and the field, which reads it. Either may
        // go first - a panel closed with its dialog still open, a context destroyed - so the answer
        // lives in a block both hold, and whichever lets go last frees it: the field's half
        // (`_path_browse_let_go`) marks it abandoned if the dialog has not answered and frees it
        // if it has, and the dialog's half (`_path_browse_answer`) frees an abandoned one and
        // otherwise leaves its answer for the field. A field that is gone is never written to.
        struct _path_browse_t
        {
            allocator_t *allocator;
            bool answered;  // the dialog has called back: `chosen` and `path` are what it said
            bool abandoned; // the field went first: the dialog's callback frees this
            bool chosen;    // a path was picked; false is a dialog cancelled, or one that failed
            char path[filesystem::MAXIMUM_PATH];
        };
        struct _path_state_t
        {
            _path_browse_t *browse; // the dialog this field has open, if any
        };

        // A path into an array that holds it whole, or nothing: a path cut where the array ends
        // names some other file, so one that does not fit is not taken at all.
        static bool _path_take(char *out, size_t capacity, const char *path)
        {
            size_t length = strlen(path);
            if (length == 0 || length + 1 > capacity)
            {
                return false;
            }
            memcpy(out, path, length + 1);
            return true;
        }

        static void _path_browse_let_go(_path_browse_t *browse)
        {
            if (!browse)
            {
                return;
            }
            if (browse->answered)
            {
                free(browse->allocator, browse, sizeof(_path_browse_t));
            }
            else
            {
                browse->abandoned = true;
            }
        }

        static void _path_state_release(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data);
            _path_browse_let_go(((_path_state_t *)value)->browse);
        }

        static state_kind_t _path_kind(context_t owner)
        {
            return register_state(owner, "ui.path_field", sizeof(_path_state_t), alignof(_path_state_t), state_lifetime_t::while_declared, _path_state_release, nullptr);
        }

        void _path_browse_answer(void *user_data, const char *const *paths, uint32_t count)
        {
            _path_browse_t *browse = (_path_browse_t *)user_data;
            if (browse->abandoned)
            {
                free(browse->allocator, browse, sizeof(_path_browse_t)); // nobody is left to read it
                return;
            }
            browse->answered = true;
            browse->chosen = count > 0 && paths && paths[0] && _path_take(browse->path, sizeof(browse->path), paths[0]);
        }

        _path_browse_t *_path_field_browse(builder_t builder, uint64_t field)
        {
            context_t owner = context(builder);
            _path_state_t *live = (_path_state_t *)write_state(builder, field, _path_kind(owner));
            if (!live || live->browse)
            {
                return nullptr; // one dialog a field
            }
            live->browse = (_path_browse_t *)allocate(allocator(owner), sizeof(_path_browse_t), alignof(_path_browse_t));
            *live->browse = {};
            live->browse->allocator = allocator(owner);
            return live->browse;
        }

        // Whether a path is one the field takes: the extensions for a file, being a directory
        // for a folder - the one place a declaration here touches the disk, and only while a drag
        // of exactly one path is in flight.
        static bool _path_passes(const path_field_options_t &options, const char *path)
        {
            if (options.kind == path_field_kind_t::folder)
            {
                filesystem::path_info_t found = {};
                return filesystem::info(path, &found) && found.kind == filesystem::path_kind_t::directory;
            }
            return !options.extensions || !options.extensions[0] || filesystem::path_has_extension(string(path), options.extensions);
        }

        // The one path a drag of files carries, when it carries exactly one, the field takes it
        // and the caller's array holds it; null otherwise. A path field holds one path, so several
        // are refused whole rather than the first being taken.
        static const char *_path_carried(const path_field_options_t &options, const void *data, size_t size, size_t capacity)
        {
            char **paths = nullptr;
            uint32_t count = filesystem::uri_list_paths(allocator_temporary(), data, size, &paths);
            return count == 1 && strlen(paths[0]) + 1 <= capacity && _path_passes(options, paths[0]) ? paths[0] : nullptr;
        }

        field_event_t path_field(builder_t builder, const char *label, char *path, size_t capacity, const path_field_options_t &options, source_t source)
        {
            field_event_t event = {};
            if (!path || capacity == 0)
            {
                set_error("ui: path_field: a path buffer is required");
                return event;
            }
            source_t where = options.source.file ? options.source : source;
            context_t owner = context(builder);
            _label_t named = _label(builder, label, options.id, options.key);
            uint64_t control = id(builder, named.id, named.key);
            bool fixed_value = options.read_only || options.disabled;

            // The dialog's answer, if it has come: it replaces the value, and the block is the
            // field's to free now. Read from the store's committed entry and written only when
            // there is something to take - a reader does not create the entry.
            const _path_state_t *stored = (const _path_state_t *)state(builder, control, _path_kind(owner));
            bool browsing = stored && stored->browse;
            if (browsing && stored->browse->answered)
            {
                _path_state_t *live = (_path_state_t *)write_state(builder, control, _path_kind(owner));
                if (live && live->browse)
                {
                    // ... unless it is the path the field already holds: `committed` is where an
                    // app groups an undo step, and an answer that changes nothing is no edit.
                    if (live->browse->chosen && !fixed_value && strcmp(path, live->browse->path) != 0 && _path_take(path, capacity, live->browse->path))
                    {
                        event.changed = true;
                        event.committed = true;
                    }
                    free(live->browse->allocator, live->browse, sizeof(_path_browse_t));
                    live->browse = nullptr;
                }
                browsing = false;
            }

            // What the frame takes: the one file a drag in flight carries, if the field would take
            // it - decided by what the drag holds, a frame behind like every such decision.
            static const char *const file_formats[] = {application::FORMAT_FILES};
            drop_target_t takes_a_file = {file_formats, 1, application::DROP_COPY | application::DROP_LINK};
            const void *carried = nullptr;
            size_t carried_size = 0;
            bool takes = !fixed_value && drag_data(builder, application::FORMAT_FILES, &carried, &carried_size) && _path_carried(options, carried, carried_size, capacity) != nullptr;

            text_field_options_t typed = {};
            typed.placeholder = options.placeholder;
            typed.width = options.width;
            typed.read_only = options.read_only;
            typed.invalid = options.invalid;
            typed.disabled = options.disabled;
            typed.key = options.key;
            _field_decorations_t decorations = _text_field_decorations(typed, path);
            decorations.browse = !options.no_browse && !options.read_only;
            decorations.drop_target = takes ? &takes_a_file : nullptr;
            _field_t field = _field_begin(builder, named, options.width, 0.0f, decorations, where);

            // A file let go on the frame replaces the value, before the value inside is declared
            // so that it shows what was dropped in the frame it was dropped in. Asked again of the
            // bytes it was dropped with: they are this frame's, and what they hold has not changed.
            if (field.surface.dropped && !fixed_value)
            {
                const char *dropped = _path_carried(options, field.surface.drop.data, field.surface.drop.size, capacity);
                if (dropped && strcmp(path, dropped) != 0 && _path_take(path, capacity, dropped)) // the file it already names is no change, and reports none
                {
                    event.changed = true;
                    event.committed = true;
                }
            }

            _editing_options_t editing = {};
            editing.placeholder = options.placeholder;
            editing.width = grow();
            editing.read_only = options.read_only;
            editing.label = field.label;
            editing.source = where;
            _editing_result_t written = _editing(builder, "value", 0, path, capacity, editing);
            event.changed = event.changed || written.changed;
            event.committed = event.committed || written.committed;
            event.cancelled = written.cancelled;
            event.activated = written.activated;
            event.deactivated = written.deactivated;

            decorations.disabled = options.disabled || browsing; // one dialog a field: the folder waits for its answer
            if (_field_end(builder, field, decorations, where).browsed && !browsing && !fixed_value)
            {
                _path_browse_t *browse = _path_field_browse(builder, control);
                if (browse)
                {
                    filesystem::dialog_filter_t filter = {"Files", options.extensions};
                    filesystem::dialog_description_t dialog = {};
                    dialog.window = window(owner);
                    dialog.default_path = path[0] ? path : nullptr;
                    dialog.filters = options.extensions && options.extensions[0] && options.kind != path_field_kind_t::folder ? &filter : nullptr;
                    dialog.filter_count = dialog.filters ? 1u : 0u;
                    bool shown = options.kind == path_field_kind_t::folder      ? filesystem::show_open_folder_dialog(dialog, _path_browse_answer, browse)
                                 : options.kind == path_field_kind_t::save_file ? filesystem::show_save_file_dialog(dialog, _path_browse_answer, browse)
                                                                                : filesystem::show_open_file_dialog(dialog, _path_browse_answer, browse);
                    if (!shown)
                    {
                        _path_browse_answer(browse, nullptr, 0); // no dialog came up: answered with nothing, so the field frees it next frame
                    }
                }
            }
            return event;
        }

        void field_message(builder_t builder, field_message_kind_t kind, const char *message, source_t source)
        {
            if (!message || !message[0])
            {
                return;
            }
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            color_t color = kind == field_message_kind_t::error ? tokens.error : (kind == field_message_kind_t::warning ? tokens.warning : tokens.text_muted);
            text_options_t line = {};
            line.style.text = solid(color);
            line.padding.top = points(metrics.spacing_y * 0.5f);
            line.source = source;
            text(builder, message, line, source);
        }
    } // namespace ui
} // namespace pyco
