// pyco_base/src/ui/components/pickers.cpp - group 5's pickers: the fields whose
// value is chosen in a layer rather than typed straight in.
//
// A picker is a field frame, the editing element inside it, and a floating layer behind its
// chevron - and the layer never takes the keyboard, so the field is still being typed into while
// its list narrows. What that cost on imgui was `NoFocusOnAppearing` plus the two repairs it
// forced (raising the popup to the display front, dismissing it by hand because the click-outside
// rule ran through FocusWindow) plus `SetKeyOwner` fights over Escape and Enter. Here it is
// `layer_focus_t::leave` and `_editing_options_t::reserved`: the chords the control owns are
// declared on the element and handed straight back, so nothing is taken twice and nothing has to
// be taken away.

#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace ui
    {
        // ---- the combo field -----------------------------------------------------------------

        struct _combo_state_t
        {
            int32_t highlight; // the row the keyboard is on, -1 for none. Not focus: the list never takes it
            int32_t revealed;  // the highlight the view was last scrolled to, so a wheel is left alone
        };

        static state_kind_t _combo_kind(context_t context)
        {
            return register_state(context, "ui.combo", sizeof(_combo_state_t), alignof(_combo_state_t), state_lifetime_t::while_declared);
        }

        // The caller's buffer, always terminated: the value is theirs and a picked item has to
        // fit in what they gave, not in what the item happens to be.
        static void _copy_text(char *text, size_t capacity, const char *value)
        {
            size_t length = 0;
            while (value[length] && length + 1 < capacity)
            {
                text[length] = value[length];
                length++;
            }
            text[length] = 0;
        }

        static bool _combo_is_item(const char *const *items, uint32_t count, const char *text)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                if (items[index] && strcmp(items[index], text) == 0)
                {
                    return true;
                }
            }
            return false;
        }

        // The next row the filter leaves visible, in `step`'s direction. -1 when there is none,
        // so the highlight simply stops at either end rather than wrapping - a list that wraps
        // makes "am I at the bottom" unanswerable without counting.
        static int32_t _combo_step(const char *const *items, uint32_t count, const char *filter, int32_t from, int32_t step)
        {
            for (int32_t index = from + step; index >= 0 && index < (int32_t)count; index += step)
            {
                if (items[index] && _label_matches(items[index], filter))
                {
                    return index;
                }
            }
            return -1;
        }

        field_event_t combo_field(builder_t builder, const char *label, char *text, size_t capacity, const char *const *items, uint32_t count,
                                  const combo_field_options_t &options, source_t source)
        {
            field_event_t event = {};
            if (!text || !capacity || (count && !items))
            {
                set_error("ui::combo_field: text, capacity and items are required");
                return event;
            }
            // The option, where set, wins - `box_t::source`'s rule, and every field's. It was read by
            // nothing here.
            source = options.source.file ? options.source : source;
            _field_decorations_t decorations = {};
            decorations.leading_set = options.leading_set;
            decorations.leading_icon = options.leading_icon;
            decorations.leading_text = options.leading_text;
            // Dropped when the field is read-only, exactly as a read-only text field drops its
            // clear button: the disclosure below is guarded by read_only, so a chevron here
            // would be a control that answers nothing - and it points the hand while it does
            // it. The date and color fields keep theirs because theirs still open, read-only.
            decorations.chevron = !options.read_only;
            decorations.invalid = options.invalid;
            decorations.read_only = options.read_only;
            decorations.accent_line = options.accent_line;

            _label_t named = _label(builder, label, options.id, options.key);
            uint64_t control = id(builder, named.id, named.key);
            uint64_t layer = child_id(control, "list");
            bool list_open = is_open(builder, layer);
            const _combo_state_t *before = (const _combo_state_t *)state(builder, control, _combo_kind(context(builder)));
            int32_t highlight = before ? before->highlight : -1;
            int32_t revealed = before ? before->revealed : -1;

            // A text that is already one of the items filters nothing: opening the list on a
            // chosen value is how the alternatives are looked at, and a filter leaving only the
            // row already chosen answers a question nobody asked.
            const char *filter = _combo_is_item(items, count, text) ? nullptr : text;

            // Up, Down and - while the list is open - Escape are the control's, however the
            // keymap binds them: in a single-line editor the vertical arrows are Home and End,
            // and Escape is the editor's revert.
            chord_t reserved[3] = {{application::key_t::up, 0}, {application::key_t::down, 0}, {application::key_t::escape, 0}};

            _field_t field = _field_begin(builder, named, options.width, 0.0f, decorations, source);
            _editing_options_t editing = {};
            editing.placeholder = options.placeholder;
            editing.read_only = options.read_only;
            editing.select_all_on_focus = options.select_all_on_focus;
            editing.reserved = reserved;
            editing.reserved_count = list_open ? 3u : 2u;
            editing.role = role_t::list;
            editing.label = named.visible;
            editing.source = source;
            _editing_result_t typed = _editing(builder, "value", 0, text, capacity, editing);
            event.changed = typed.changed;
            event.committed = typed.committed;
            event.cancelled = typed.cancelled;
            event.activated = typed.activated;
            event.deactivated = typed.deactivated;
            _field_result_t trailing = _field_end(builder, field, decorations, source);
            _field_auto_focus(builder, field.value_id, options.auto_focus, options.focus, field.state == control_state_t::disabled);

            bool wanted_open = list_open;
            bool take = false;
            if (!options.read_only)
            {
                for (uint32_t index = 0; index < typed.unhandled_count; index++)
                {
                    application::key_t key = typed.unhandled[index].key;
                    if (key == application::key_t::down)
                    {
                        // Closed, Down opens it; open, it walks. Opening on a value already in
                        // the list starts the highlight on that value, so one Down and Enter
                        // takes the next one rather than taking nothing.
                        if (!wanted_open)
                        {
                            wanted_open = true;
                            highlight = -1;
                            for (uint32_t item_index = 0; item_index < count && highlight < 0; item_index++)
                            {
                                highlight = items[item_index] && strcmp(items[item_index], text) == 0 ? (int32_t)item_index : -1;
                            }
                        }
                        else
                        {
                            int32_t next = _combo_step(items, count, filter, highlight, +1);
                            highlight = next >= 0 ? next : highlight;
                        }
                    }
                    else if (key == application::key_t::up && wanted_open)
                    {
                        int32_t previous = _combo_step(items, count, filter, highlight < 0 ? (int32_t)count : highlight, -1);
                        highlight = previous >= 0 ? previous : highlight;
                    }
                    else if (key == application::key_t::escape)
                    {
                        wanted_open = false; // the list closes and the text is left alone: what was typed is still the value
                    }
                }
                if (typed.changed)
                {
                    // Typing is what filters, so typing is what opens - and it leaves no
                    // highlight, or Enter would take a row nobody chose.
                    wanted_open = true;
                    highlight = -1;
                    filter = _combo_is_item(items, count, text) ? nullptr : text;
                }
                if (typed.cancelled)
                {
                    wanted_open = false; // Escape reverted the text; the list it was filtering goes with it
                }
                if (trailing.disclosed)
                {
                    wanted_open = !list_open;
                    focus(builder, field.value_id, focus_reason_t::pointer); // the chevron was pressed: the list and the editor come up together, and a press shows no ring
                }
                if (typed.committed && list_open && highlight >= 0 && (uint32_t)highlight < count && items[highlight])
                {
                    take = true;
                }
                if (typed.deactivated)
                {
                    wanted_open = false; // the keyboard left the field; its list is not a control of its own
                }
            }
            if (take)
            {
                _copy_text(text, capacity, items[highlight]);
                event.changed = true;
                event.committed = true;
                wanted_open = false;
                highlight = -1;
                filter = nullptr;
            }
            if (wanted_open && !list_open)
            {
                open(builder, layer, {.kind = layer_kind_t::menu, .anchor_id = field.surface.id, .placement = {.gap = POPUP_GAP}, .focus = layer_focus_t::leave});
            }
            else if (!wanted_open && list_open)
            {
                close(builder, layer);
            }

            // The list. It never takes the keyboard, so the field above is still being typed
            // into while it narrows - which is the whole difference between a combo field and
            // a dropdown.
            // never narrower than its field, on the screen, whoever opened it
            if (begin_floating(builder, layer, _popup_box(builder, popup_kind_t::menu, 0.0f), {.anchor_id = field.surface.id, .placement = {.gap = POPUP_GAP}, .no_narrower_than_anchor = true}, source))
            {
                uint32_t visible = 0;
                for (uint32_t index = 0; index < count; index++)
                {
                    if (!items[index] || !_label_matches(items[index], filter))
                    {
                        continue;
                    }
                    visible++;
                    bool chosen = strcmp(items[index], text) == 0;
                    if (_menu_row(builder, items[index], chosen, (int32_t)index == highlight, source))
                    {
                        _copy_text(text, capacity, items[index]);
                        event.changed = true;
                        event.committed = true;
                        highlight = -1;
                        // Nothing to put back: the row is not a tab stop and a press inside a
                        // layer does not blur, so the keyboard never left the field.
                    }
                    if ((int32_t)index == highlight && highlight != revealed)
                    {
                        _reveal_element(builder, layer, id(builder, items[index]));
                        revealed = highlight;
                    }
                }
                if (!visible)
                {
                    text_muted(builder, "No matches", {}, source);
                }
                end_floating(builder);
            }
            if (highlight < 0)
            {
                revealed = -1;
            }
            if (!before || before->highlight != highlight || before->revealed != revealed)
            {
                _combo_state_t *write = (_combo_state_t *)write_state(builder, control, _combo_kind(context(builder)));
                if (write)
                {
                    write->highlight = highlight;
                    write->revealed = revealed;
                }
            }
            return event;
        }

        // ---- the color picker ---------------------------------------------------------------
        //
        // Three drags and a channel row. The square and the two strips are drawn with the
        // gradients the render buffer already has - a hue ramp is six two-stop runs, and the
        // square is the hue under a white-to-clear wash under a clear-to-black one, which is
        // how every picker draws it - so nothing here needs a texture or a shader.
        //
        // What the state keeps is the person's *position*: the hue and the saturation survive a
        // value dragged to black and a saturation dragged to zero, where RGB no longer says
        // what they were. Deriving them from the color every frame is what makes a picker's
        // cursor jump across the square as it is dragged into a corner.

        constexpr float32_t PICKER_SQUARE_FACTOR = 0.62f; // of the width: a square that tall gives the value room without pushing the channels off a popup
        constexpr float32_t PICKER_STRIP_HEIGHT = 12.0f;
        constexpr float32_t PICKER_SWATCH_HEIGHT = 28.0f;
        constexpr float32_t PICKER_PAIR_WIDTH = 56.0f;
        constexpr float32_t PICKER_CURSOR_RADIUS = 6.0f; // the ring in the square
        constexpr float32_t PICKER_CURSOR_WIDTH = 1.5f;  // points, both rings
        constexpr float32_t PICKER_HANDLE_WIDTH = 5.0f;  // the bar on a strip
        constexpr float32_t PICKER_MODEL_WIDTH = 72.0f;  // the model dropdown
        constexpr float32_t PICKER_PALETTE_SIZE = 18.0f; //
        constexpr float32_t PICKER_CHECKER_SIZE = 5.0f;  // points, the alpha checkerboard
        constexpr uint32_t PICKER_HUE_RUNS = 6;          // red, yellow, green, cyan, blue, magenta, back to red

        static const char *_MODEL_NAMES[] = {"HEX", "RGB", "HSL", "HSV"};
        static const char *_RGB_NAMES[] = {"R", "G", "B", "A"};
        static const char *_HSL_NAMES[] = {"H", "S", "L", "A"};
        static const char *_HSV_NAMES[] = {"H", "S", "V", "A"};

        static uint64_t _color_hash(color_t color)
        {
            uint32_t packed = ((uint32_t)(clamp(color.r, 0.0f, 1.0f) * 255.0f + 0.5f) << 24) | ((uint32_t)(clamp(color.g, 0.0f, 1.0f) * 255.0f + 0.5f) << 16) |
                              ((uint32_t)(clamp(color.b, 0.0f, 1.0f) * 255.0f + 0.5f) << 8) | (uint32_t)(clamp(color.a, 0.0f, 1.0f) * 255.0f + 0.5f);
            return (uint64_t)packed + 1u; // never 0, which is "nothing recorded yet"
        }

        // ---- the kept place ------------------------------------------------------------------
        // **What a color says is taken from it; what it cannot say is the person's, and is
        // kept.** A color is three numbers and a place in a picker is four - a hue, HSV's
        // saturation and value, HSL's saturation - so there are colors that leave some of the
        // place unsaid: a grey has no hue, black has neither saturation, white has HSV's (0, by
        // definition) and not HSL's. What a color leaves unsaid is where the person was: the hue
        // strip's handle, the square's column, the number in a row. Re-derived from the color
        // those are thrown away the moment a color passes through black, white or a grey - and
        // "0" typed into L, with "50" typed after it, was a grey where a blue had stood.
        //
        // One place a control: a picker keeps one, and a color field keeps one that its run and
        // the picker in its own layer both stand on - the other half of a control is "elsewhere"
        // to this half, and a black made in either has to be the same black to both. The place
        // describes one color (`color_hash`); **every door that sets the color leaves it by this
        // rule** - a row typed, the square, a strip, the palette, the swatch that puts the color
        // back, and the caller, who cannot be told from the control's own other half and whose
        // grey says no more of a hue than anyone's. A first sight has nothing kept and takes it
        // all, with 0 where the color says nothing.
        struct _color_place_t
        {
            float32_t hue;            // degrees. A grey says none
            float32_t saturation;     // HSV's: the square's x. Black says none
            float32_t value;          // HSV's: the square's y. Every color says one
            float32_t hsl_saturation; // the hsl row's own. Black and white say none - and HSV's cannot stand in for it: at white HSV's is 0
            uint64_t color_hash;      // the color this is the place of; 0 = none yet
        };
        static_assert(sizeof(_color_place_t) == 4 * sizeof(float32_t) + sizeof(uint64_t), "a place is compared as bytes: no padding in it");

        constexpr uint32_t PLACE_HUE = 1u << 0;
        constexpr uint32_t PLACE_SATURATION = 1u << 1; // HSV's
        constexpr uint32_t PLACE_VALUE = 1u << 2;
        constexpr uint32_t PLACE_HSL_SATURATION = 1u << 3;
        constexpr uint32_t PLACE_ALL = PLACE_HUE | PLACE_SATURATION | PLACE_VALUE | PLACE_HSL_SATURATION;

        // Of the parts named, the ones this color says. **The three tests are the conversions'
        // own** - the very questions `color_to_hsv` and `color_to_hsl` answer with a 0 - and
        // exact, with no tolerance of their own: a color a hair off grey says a hue, however
        // noisy, and is taken at its word. A tolerance here would be this file deciding what a
        // color is, and it would keep a hue the person can see has changed.
        static void _place_take(_color_place_t *place, color_t color, uint32_t parts)
        {
            float32_t hue = 0.0f;
            float32_t saturation = 0.0f;
            float32_t value = 0.0f;
            color_to_hsv(color, &hue, &saturation, &value);
            float32_t hsl_saturation = 0.0f;
            float32_t lightness = 0.0f;
            color_to_hsl(color, nullptr, &hsl_saturation, &lightness);
            float32_t high = maximum(color.r, maximum(color.g, color.b));
            float32_t low = minimum(color.r, minimum(color.g, color.b));
            bool says_hue = high - low > 0.0f;                                      // color_to_hsv's `span > 0`: a grey has none
            bool says_saturation = value > 0.0f;                                    // ... its `high > 0`: black has none
            bool says_hsl_saturation = minimum(lightness, 1.0f - lightness) > 0.0f; // color_to_hsl's `span > 0`: black and white have none
            if ((parts & PLACE_HUE) && says_hue)
            {
                place->hue = hue;
            }
            if ((parts & PLACE_SATURATION) && says_saturation)
            {
                place->saturation = saturation;
            }
            if (parts & PLACE_VALUE)
            {
                place->value = value;
            }
            if ((parts & PLACE_HSL_SATURATION) && says_hsl_saturation)
            {
                place->hsl_saturation = hsl_saturation;
            }
        }

        // The color as it stands, met: where it is not the one this place describes it was set
        // by a door that knows nothing of the place - the caller, a hex typed, the control's other
        // half - and the place takes what it says.
        static void _place_meet(_color_place_t *place, color_t color)
        {
            uint64_t hash = _color_hash(color);
            if (place->color_hash != hash)
            {
                _place_take(place, color, PLACE_ALL);
                place->color_hash = hash;
            }
        }

        // A row's numbers are the person's as they typed them: written into the place as they
        // are - never read back out of the color they made, which is how a hue typed at a grey
        // was dropped in the frame it was typed - and what the *other* model would show follows
        // the new color by the rule. An rgb or a hex row types the color itself.
        static void _place_typed(_color_place_t *place, color_model_t model, color_t color, float32_t hue, float32_t saturation, float32_t third)
        {
            switch (model)
            {
            case color_model_t::hsv:
                place->hue = hue;
                place->saturation = saturation;
                place->value = third;
                _place_take(place, color, PLACE_HSL_SATURATION);
                break;
            case color_model_t::hsl:
                place->hue = hue;
                place->hsl_saturation = saturation;
                _place_take(place, color, PLACE_SATURATION | PLACE_VALUE);
                break;
            case color_model_t::hex:
            case color_model_t::rgb:
                _place_take(place, color, PLACE_ALL);
                break;
            }
            place->color_hash = _color_hash(color);
        }

        struct _picker_state_t
        {
            _color_place_t place; // a picker's own, where its caller hands it none
            uint32_t model;       // the person's choice of channel row, once they have made one
            bool model_chosen;
        };

        static state_kind_t _picker_kind(context_t context)
        {
            return register_state(context, "ui.color_picker", sizeof(_picker_state_t), alignof(_picker_state_t), state_lifetime_t::while_declared);
        }

        void _checkerboard(builder_t builder, render_buffer_t buffer, rectangle_t box, float32_t square, corners_t radius, float32_t alpha)
        {
            // Nothing to draw at no alpha - and a paint's tint of alpha 0 reads as white, so it has
            // to be said here rather than handed on.
            if (!(alpha > 0.0f))
            {
                return;
            }
            paint_t checker = checkerboard_paint(context(builder), square);
            checker.color.a = alpha; // the tint: a dimmed control fades its checkerboard with it
            // **The cells are the grid's and the edge is the box's.** A nearest paint's edges are
            // snapped onto the device grid, which is what keeps its cells whole - and a box is not
            // always on the grid: a gradient's ramp is inset by half a stop, so at scale 1 its
            // edges fall on half pixels, and a checkerboard snapped away from them showed the page
            // under the ramp's own anti-aliased edge on one side and a column of checker past it on
            // the other. So the paint is laid a cell past every side and the box is the clip,
            // rounded as the box is: whatever is drawn over it with the same box and radius covers
            // exactly what it covers. A cell past both the left and the top is the diagonal cell,
            // the same color as the first, so the corner keeps its dark cell.
            clip_push(buffer, box, radius);
            add_rect(buffer, {box.x - square, box.y - square, box.width + square * 2.0f, box.height + square * 2.0f}, {.fill = checker});
            clip_pop(buffer);
        }

        // A cursor that has to be visible over any color under it: a dark ring with a white
        // ring inside it, so one of the two always reads. Nothing in the theme can promise
        // that - the thing underneath is the person's color, not a token.
        static void _picker_rings(render_buffer_t buffer, rectangle_t box, corners_t radius)
        {
            style_t outer = {};
            outer.border = solid({0.0f, 0.0f, 0.0f, 0.55f});
            outer.border_width = points(PICKER_CURSOR_WIDTH);
            outer.corner_radius = radius;
            add_rect(buffer, box, outer);
            style_t inner = {};
            inner.border = solid({1.0f, 1.0f, 1.0f, 1.0f});
            inner.border_width = points(PICKER_CURSOR_WIDTH);
            inner.corner_radius = radius;
            rectangle_t inset = {box.x + PICKER_CURSOR_WIDTH, box.y + PICKER_CURSOR_WIDTH, box.width - PICKER_CURSOR_WIDTH * 2.0f, box.height - PICKER_CURSOR_WIDTH * 2.0f};
            if (inset.width > 0.0f && inset.height > 0.0f)
            {
                add_rect(buffer, inset, inner);
            }
        }

        // One drag surface of the picker: the item, the fraction of it the pointer is at, and
        // last frame's rectangle to turn one into the other. A press puts the cursor under the
        // pointer at once and the drag keeps driving it past the edges, which is the whole
        // gesture in one item.
        struct _picker_drag_t
        {
            item_t item;
            element_t element;
            float32_t width, height; // points
            vector2_t fraction;      // 0..1 in both axes, valid while `changed`
            bool changed;
        };

        static _picker_drag_t _picker_surface(builder_t builder, const char *name, extent_t width, extent_t height, bool read_only, source_t source)
        {
            box_t surface = {};
            surface.id = name;
            surface.width = width;
            surface.height = height;
            surface.source = source;
            _picker_drag_t drag = {};
            item_options_t options = {};
            options.drag = !read_only;
            options.drag_threshold = 0.01f; // no threshold: the cursor goes where the press went, at the press
            options.cursor = application::cursor_t::crosshair;
            options.role = role_t::slider;
            options.label = name;
            drag.item = item(builder, surface, options, source);
            drag.element = drag.item.element;
            float32_t points_per_pixel = 1.0f / drag.item.scale; // last frame's pixels, by the scale they were solved at
            drag.width = drag.item.rectangle.width * points_per_pixel;
            drag.height = drag.item.rectangle.height * points_per_pixel;
            if (!read_only && (drag.item.pressed || drag.item.held) && drag.item.rectangle.width > 0.0f && drag.item.rectangle.height > 0.0f)
            {
                drag.fraction = {clamp(drag.item.pointer.x / drag.item.rectangle.width, 0.0f, 1.0f), clamp(drag.item.pointer.y / drag.item.rectangle.height, 0.0f, 1.0f)};
                drag.changed = true;
            }
            return drag;
        }

        // ---- the hex slot -------------------------------------------------------------------
        // A color as one text: the color field's value in the hex model, and the picker's own
        // row in it. One function for the two, on the fields' one rule for a value typed as text
        // (`_typed_value`): they were two, each re-making its hex from the color every frame
        // and handing that to the editing element - to which an array that is not what it last
        // wrote is the caller changing the value behind it. So a frame after any edit that was
        // not a whole canonical hex the slot took its own text back: nothing half-typed lived a
        // frame, a character could not be deleted, `#f00` was written out long under the typing,
        // and Escape put back a text for one frame and no color at all.

        // Hex digits and the '#' the field writes in front of them. Refusing the '#' would
        // print one the person could never type back if they deleted it, and would lose a
        // color pasted the way a color is written down.
        static pyco::text::filter_answer_t _hex_filter(void *user_data, string_t inserted, string_t *replacement, allocator_t *scratch)
        {
            PYCO_UNUSED(user_data);
            PYCO_UNUSED(replacement);
            PYCO_UNUSED(scratch);
            for (uint32_t index = 0; index < inserted.length; index++)
            {
                char character = inserted.data[index];
                bool hex = (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f') || (character >= 'A' && character <= 'F');
                if (!hex && character != '#')
                {
                    return pyco::text::filter_answer_t::declined;
                }
            }
            return pyco::text::filter_answer_t::accepted;
        }

        constexpr uint32_t HEX_MAXIMUM_LENGTH = 9; // '#' and eight digits: what color_to_hex writes at its longest

        struct _hex_format_t
        {
            bool alpha; // the slot shows and takes the alpha's two digits
        };

        // A typed value is compared and kept as bytes, so it may hold no padding.
        static_assert(sizeof(color_t) == 4 * sizeof(float32_t), "a color is four floats and nothing between them");

        static void _hex_print(const void *value, char *text, size_t capacity, void *user_data)
        {
            color_to_hex(text, capacity, *(const color_t *)value, ((const _hex_format_t *)user_data)->alpha);
        }

        static bool _hex_parse(const char *text, void *value, void *user_data)
        {
            color_t *held = (color_t *)value;
            color_t parsed = *held;
            if (!color_from_hex(text, &parsed))
            {
                return false; // half-typed is not a color yet
            }
            // Without the alpha on show the alpha stays whatever it was: a six-digit hex says
            // nothing about it, and reading it as opaque would throw away a value the slot never
            // displayed.
            parsed.a = ((const _hex_format_t *)user_data)->alpha ? parsed.a : held->a;
            *held = parsed;
            return true;
        }

        struct _hex_slot_t
        {
            field_event_t event; // `changed` is the color's: a text that is no color yet changes nothing
            bool disclosed;      // the leading zone was pressed, where the decorations make it a door
        };

        static _hex_slot_t _hex_slot(builder_t builder, const _label_t &label, float32_t width, color_t *value, bool alpha, bool mixed, bool auto_focus, bool focus_now,
                                     const _field_decorations_t &decorations, source_t source)
        {
            _hex_slot_t slot = {};
            _field_t field = _field_begin(builder, label, width, 0.0f, decorations, source);
            _hex_format_t format = {alpha};
            _editing_options_t editing = {};
            editing.read_only = decorations.read_only;
            editing.filter = {_hex_filter, nullptr};
            editing.maximum_length = HEX_MAXIMUM_LENGTH;
            // A multi-selection has no color to show: the em dash stands in until the slot is
            // edited, and the first edit replaces the whole hex - the stand-in's rule, which
            // arrives with the value selected however the keyboard came.
            editing.idle_text = mixed ? FIELD_MIXED_TEXT : nullptr;
            // What a screen reader calls it: the field's own name where it has one to show - in
            // a joined run too, where the frame draws none of it.
            const char *visible = label.visible;
            editing.label = visible && visible[0] ? visible : nullptr;
            editing.source = source;
            _typed_result_t typed = _typed_value(builder, field.value_id, {value, sizeof(*value), _hex_print, _hex_parse, &format}, editing);
            // By name: `field_event_t` grows (`submitted` came between `committed` and `cancelled`), and a list by
            // position put every member after it one place on - the hex slot's Escape said `submitted`.
            slot.event = {.changed = typed.changed,
                          .committed = typed.typed.committed,
                          .cancelled = typed.typed.cancelled,
                          .activated = typed.typed.activated,
                          .deactivated = typed.typed.deactivated};
            _field_result_t trailing = _field_end(builder, field, decorations, source);
            PYCO_UNUSED(trailing);
            _field_auto_focus(builder, field.value_id, auto_focus, focus_now, field.state == control_state_t::disabled);
            slot.disclosed = field.leading_disclosed;
            return slot;
        }

        // The channel run's own label, inside the picker and inside the color field's run: said
        // once, since the field names its first channel by it (`auto_focus`).
        static const char *const PICKER_CHANNELS = "##channels";

        // The channel row for a model, as one joined run of number fields - or the one hex slot.
        // What it answers is the row's own event, whole: `changed` where a channel's number is
        // another (the caller converts back - and the color may be the one it was), and
        // `committed`, `cancelled`, `activated`, `deactivated` as the fields in it said them.
        static field_event_t _picker_channels(builder_t builder, color_model_t model, color_t *value, float32_t *hue, float32_t *saturation, float32_t *third, bool alpha,
                                              bool read_only, source_t source, bool mixed = false)
        {
            if (model == color_model_t::hex)
            {
                _field_decorations_t plain = {};
                plain.read_only = read_only;
                return _hex_slot(builder, _label(builder, "##hex", nullptr), 0.0f, value, alpha, mixed, false, false, plain, source).event;
            }
            uint32_t count = alpha ? 4u : 3u;
            float32_t channels[4] = {};
            const char *const *names = _RGB_NAMES;
            float64_t maximum_value = 255.0;
            uint32_t decimals = 0;
            if (model == color_model_t::rgb)
            {
                channels[0] = value->r * 255.0f;
                channels[1] = value->g * 255.0f;
                channels[2] = value->b * 255.0f;
            }
            else
            {
                names = model == color_model_t::hsl ? _HSL_NAMES : _HSV_NAMES;
                channels[0] = *hue;
                channels[1] = *saturation * 100.0f;
                channels[2] = *third * 100.0f;
            }
            channels[3] = value->a * 255.0f;
            // No axis strips: R G B are not X Y Z, and a red bar down the R field would say a
            // thing about the channel that is not true of it.
            static const color_t plain[4] = {};
            float32_t entered[4] = {channels[0], channels[1], channels[2], channels[3]};
            field_event_t typed = vector_field(builder, PICKER_CHANNELS, entered, count,
                                               {.minimum = 0.0,
                                                .maximum = model == color_model_t::rgb ? maximum_value : 0.0,
                                                .step = 1.0,
                                                .decimals = decimals,
                                                .width = 0.0f,
                                                .names = names,
                                                .colors = plain,
                                                .read_only = read_only,
                                                .mixed = mixed},
                                               source);
            if (!typed.changed)
            {
                return typed;
            }
            if (model == color_model_t::rgb)
            {
                *value = {clamp(entered[0] / 255.0f, 0.0f, 1.0f), clamp(entered[1] / 255.0f, 0.0f, 1.0f), clamp(entered[2] / 255.0f, 0.0f, 1.0f),
                          alpha ? clamp(entered[3] / 255.0f, 0.0f, 1.0f) : value->a};
                return typed;
            }
            *hue = entered[0];
            *saturation = clamp(entered[1] / 100.0f, 0.0f, 1.0f);
            *third = clamp(entered[2] / 100.0f, 0.0f, 1.0f);
            float32_t new_alpha = alpha ? clamp(entered[3] / 255.0f, 0.0f, 1.0f) : value->a;
            *value = model == color_model_t::hsl ? color_from_hsl(*hue, *saturation, *third, new_alpha) : color_from_hsv(*hue, *saturation, *third, new_alpha);
            return typed;
        }

        // The channel row over a place: what it shows is the place's - the hue and the model's
        // own saturation, kept where the color cannot say them - with a lightness, which a color
        // always says, read off the color; and what is typed into it is written as typed.
        // What it answers is the row's event, as `_picker_channels` gives it: `changed` where a
        // channel was typed - which is not "the color changed": a hue typed at a grey moves the
        // place and leaves the color.
        static field_event_t _picker_row(builder_t builder, color_model_t model, color_t *value, _color_place_t *place, bool alpha, bool read_only, source_t source,
                                         bool mixed = false)
        {
            float32_t hue = place->hue;
            float32_t saturation = place->saturation;
            float32_t third = place->value;
            if (model == color_model_t::hsl)
            {
                saturation = place->hsl_saturation;
                color_to_hsl(*value, nullptr, nullptr, &third);
            }
            field_event_t typed = _picker_channels(builder, model, value, &hue, &saturation, &third, alpha, read_only, source, mixed);
            if (typed.changed)
            {
                _place_typed(place, model, *value, hue, saturation, third);
            }
            return typed;
        }

        // The picker over a place: its own, or the one its caller hands it - a color field's,
        // which its run stands on too. `acted` is told whether any door of it set the color this
        // frame, whatever became of the color's bytes: what a field over a multi-selection
        // reports, the color it holds being a stand-in there.
        static bool _color_picker(builder_t builder, const char *label, color_t *value, const color_picker_options_t &options, _color_place_t *handed, bool *acted,
                                  source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            float32_t width = options.width > 0.0f ? options.width : COLOR_PICKER_WIDTH;
            _label_t named = _label(builder, label, options.id, options.key);
            uint64_t control = id(builder, named.id, named.key);

            // Where the cursor is: the place, met with the color as it stands now.
            const _picker_state_t *before = (const _picker_state_t *)state(builder, control, _picker_kind(context(builder)));
            _picker_state_t kept = {};
            if (before)
            {
                kept = *before;
            }
            if (!kept.model_chosen)
            {
                kept.model = (uint32_t)options.model;
            }
            _color_place_t *place = handed ? handed : &kept.place;
            _place_meet(place, *value);
            color_model_t model = (color_model_t)kept.model;
            const color_t held = *value; // `changed` is the color's: asked of its bytes when everything has run
            bool set = false;            // a door set the color, whether or not its bytes moved

            box_t panel = {};
            panel.id = named.id;
            panel.key = named.key;
            panel.width = fixed(width);
            panel.gap = points(metrics.spacing_y);
            panel.source = source;
            begin_box(builder, panel, source);

            // 1. the saturation / value square, for the hue the strip below it holds
            {
                _picker_drag_t square = _picker_surface(builder, "square", grow(), fixed(width * PICKER_SQUARE_FACTOR), options.read_only, source);
                if (square.changed)
                {
                    place->saturation = square.fraction.x;
                    place->value = 1.0f - square.fraction.y;
                    *value = color_from_hsv(place->hue, place->saturation, place->value, value->a);
                    _place_take(place, *value, PLACE_HSL_SATURATION); // the square is HSV's: what the hsl row would show follows
                    set = true;
                }
                render_buffer_t buffer = element_render(builder, square.element);
                rectangle_t box = {0.0f, 0.0f, square.width, square.height};
                corners_t radius = corners(metrics.corner_radius);
                style_t base = {};
                base.fill = solid(color_from_hsv(place->hue, 1.0f, 1.0f));
                base.corner_radius = radius;
                add_rect(buffer, box, base);
                style_t wash = {};
                wash.fill = gradient({1.0f, 1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 0.0f}, {0.0f, 0.0f}, {1.0f, 0.0f});
                wash.corner_radius = radius;
                add_rect(buffer, box, wash);
                style_t shade = {};
                shade.fill = gradient({0.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f}, {0.0f, 1.0f});
                shade.corner_radius = radius;
                add_rect(buffer, box, shade);
                float32_t cursor_x = place->saturation * square.width;
                float32_t cursor_y = (1.0f - place->value) * square.height;
                _picker_rings(buffer, {cursor_x - PICKER_CURSOR_RADIUS, cursor_y - PICKER_CURSOR_RADIUS, PICKER_CURSOR_RADIUS * 2.0f, PICKER_CURSOR_RADIUS * 2.0f}, pill());
            }

            // 2. the pair of swatches beside the hue and alpha strips
            begin_box(builder, {.id = "bars", .width = grow(), .direction = direction_t::row, .gap = points(metrics.spacing_x), .align_y = alignment_t::center}, source);
            if (options.previous)
            {
                // Before and after, joined: a press on the left half puts the color the
                // picker was opened on back, which is the one thing a picker cannot otherwise
                // undo once the pointer has left the square.
                begin_box(builder, {.id = "pair", .width = fixed(PICKER_PAIR_WIDTH), .height = fixed(PICKER_SWATCH_HEIGHT), .direction = direction_t::row}, source);
                for (uint32_t half = 0; half < 2; half++)
                {
                    color_t shown = half == 0 ? *options.previous : *value;
                    box_t plate = {};
                    plate.key = half + 1;
                    plate.width = grow();
                    plate.height = grow();
                    plate.source = source;
                    item_t pressed = half == 0 && !options.read_only ? item(builder, plate, {.role = role_t::button, .label = "previous color"}, source) : item_t{};
                    element_t drawn = half == 0 && !options.read_only ? pressed.element : box(builder, plate, source);
                    render_buffer_t buffer = element_render(builder, drawn);
                    float32_t plate_width = PICKER_PAIR_WIDTH * 0.5f;
                    rectangle_t box = {0.0f, 0.0f, plate_width, PICKER_SWATCH_HEIGHT};
                    corners_t radius = half == 0 ? corners_t{points(metrics.corner_radius), points(0.0f), points(0.0f), points(metrics.corner_radius)}
                                                 : corners_t{points(0.0f), points(metrics.corner_radius), points(metrics.corner_radius), points(0.0f)};
                    if (shown.a < 1.0f)
                    {
                        _checkerboard(builder, buffer, box, PICKER_CHECKER_SIZE, radius);
                    }
                    style_t face = {};
                    face.fill = solid(shown);
                    face.border = solid(tokens.border);
                    face.border_width = points(metrics.border_width);
                    face.corner_radius = radius;
                    add_rect(buffer, box, face);
                    if (pressed.activated)
                    {
                        *value = *options.previous;
                        _place_take(place, *value, PLACE_ALL);
                        set = true;
                    }
                }
                end_box(builder);
            }

            begin_box(builder, {.id = "strips", .width = grow(), .gap = points(metrics.spacing_y)}, source);
            {
                _picker_drag_t hue_strip = _picker_surface(builder, "hue", grow(), fixed(PICKER_STRIP_HEIGHT), options.read_only, source);
                if (hue_strip.changed)
                {
                    place->hue = hue_strip.fraction.x * 360.0f;
                    *value = color_from_hsv(place->hue, place->saturation, place->value, value->a);
                    set = true;
                }
                render_buffer_t buffer = element_render(builder, hue_strip.element);
                corners_t radius = corners(PICKER_STRIP_HEIGHT * 0.5f);
                clip_push(buffer, {0.0f, 0.0f, hue_strip.width, PICKER_STRIP_HEIGHT}, radius);
                float32_t run_width = hue_strip.width / (float32_t)PICKER_HUE_RUNS;
                for (uint32_t run = 0; run < PICKER_HUE_RUNS; run++)
                {
                    style_t band = {};
                    band.fill = gradient(color_from_hsv((float32_t)run * 60.0f, 1.0f, 1.0f), color_from_hsv((float32_t)(run + 1) * 60.0f, 1.0f, 1.0f), {0.0f, 0.0f}, {1.0f, 0.0f});
                    add_rect(buffer, {(float32_t)run * run_width, 0.0f, run_width + 1.0f, PICKER_STRIP_HEIGHT}, band);
                }
                clip_pop(buffer);
                float32_t at = place->hue / 360.0f * hue_strip.width;
                _picker_rings(buffer, {at - PICKER_HANDLE_WIDTH * 0.5f, -1.0f, PICKER_HANDLE_WIDTH, PICKER_STRIP_HEIGHT + 2.0f}, corners(PICKER_HANDLE_WIDTH * 0.5f));
            }
            if (options.alpha)
            {
                _picker_drag_t alpha_strip = _picker_surface(builder, "alpha", grow(), fixed(PICKER_STRIP_HEIGHT), options.read_only, source);
                if (alpha_strip.changed)
                {
                    value->a = alpha_strip.fraction.x;
                    set = true;
                }
                render_buffer_t buffer = element_render(builder, alpha_strip.element);
                corners_t radius = corners(PICKER_STRIP_HEIGHT * 0.5f);
                rectangle_t box = {0.0f, 0.0f, alpha_strip.width, PICKER_STRIP_HEIGHT};
                _checkerboard(builder, buffer, box, PICKER_CHECKER_SIZE, radius);
                style_t ramp = {};
                color_t opaque = *value;
                opaque.a = 1.0f;
                color_t clear = opaque;
                clear.a = 0.0f;
                ramp.fill = gradient(clear, opaque, {0.0f, 0.0f}, {1.0f, 0.0f});
                ramp.corner_radius = radius;
                add_rect(buffer, box, ramp);
                float32_t at = clamp(value->a, 0.0f, 1.0f) * alpha_strip.width;
                _picker_rings(buffer, {at - PICKER_HANDLE_WIDTH * 0.5f, -1.0f, PICKER_HANDLE_WIDTH, PICKER_STRIP_HEIGHT + 2.0f}, corners(PICKER_HANDLE_WIDTH * 0.5f));
            }
            end_box(builder); // strips
            end_box(builder); // bars

            // 3. the model and its channels
            begin_box(builder, {.id = "channels", .width = grow(), .direction = direction_t::row, .gap = points(metrics.spacing_x), .align_y = alignment_t::center}, source);
            uint32_t chosen = kept.model;
            if (dropdown(builder, "##model", _MODEL_NAMES, PYCO_COUNT_OF(_MODEL_NAMES), &chosen, PICKER_MODEL_WIDTH, source))
            {
                kept.model = chosen;
                kept.model_chosen = true; // from here the person's choice outlives the caller's default
            }
            set = _picker_row(builder, model, value, place, options.alpha, options.read_only, source).changed || set;
            end_box(builder);

            // 4. the app's palette, if it gave one
            if (options.swatches && options.swatch_count)
            {
                begin_box(builder, {.id = "palette", .width = grow(), .direction = direction_t::row, .gap = points(4.0f), .wrap = true}, source);
                for (uint32_t index = 0; index < options.swatch_count; index++)
                {
                    box_t chip = {};
                    chip.key = index + 1;
                    chip.width = fixed(PICKER_PALETTE_SIZE);
                    chip.height = fixed(PICKER_PALETTE_SIZE);
                    chip.source = source;
                    item_t picked = item(builder, chip, {.cursor = application::cursor_t::pointer, .role = role_t::button, .label = "swatch"}, source);
                    render_buffer_t buffer = element_render(builder, picked.element);
                    rectangle_t box = {0.0f, 0.0f, PICKER_PALETTE_SIZE, PICKER_PALETTE_SIZE};
                    corners_t radius = corners(metrics.corner_radius);
                    if (options.swatches[index].a < 1.0f)
                    {
                        _checkerboard(builder, buffer, box, PICKER_CHECKER_SIZE, radius);
                    }
                    style_t face = {};
                    face.fill = solid(options.swatches[index]);
                    face.border = solid(_state_fill(builder, picked.id, picked.state, tokens.border, tokens.focus_ring, tokens.border, tokens.border));
                    face.border_width = points(maximum(metrics.border_width, 1.0f));
                    face.corner_radius = radius;
                    add_rect(buffer, box, face);
                    if (picked.activated && !options.read_only)
                    {
                        *value = options.swatches[index];
                        value->a = options.alpha ? value->a : 1.0f;
                        _place_take(place, *value, PLACE_ALL);
                        set = true;
                    }
                }
                end_box(builder);
            }
            end_box(builder); // panel

            place->color_hash = _color_hash(*value); // whichever door moved it, the place is this color's now
            if (!before || memcmp(&before->place, &kept.place, sizeof(kept.place)) != 0 || before->model != kept.model || before->model_chosen != kept.model_chosen)
            {
                _picker_state_t *write = (_picker_state_t *)write_state(builder, control, _picker_kind(context(builder)));
                if (write)
                {
                    *write = kept;
                }
            }
            // **`changed` is the color's.** A hue moved at a grey, a saturation typed at black:
            // the place moves and is kept, the color is the one it was, and an app that takes a
            // `changed` for an undo step is not handed one for nothing.
            if (acted)
            {
                *acted = set;
            }
            return memcmp(&held, value, sizeof(held)) != 0;
        }

        bool color_picker(builder_t builder, const char *label, color_t *value, const color_picker_options_t &options, source_t source)
        {
            if (!value)
            {
                set_error("ui::color_picker: a color is required");
                return false;
            }
            // The option, where set, wins - `box_t::source`'s rule, and every field's. It was read by
            // nothing here.
            source = options.source.file ? options.source : source;
            return _color_picker(builder, label, value, options, nullptr, nullptr, source);
        }

        // ---- the color field ------------------------------------------------------------------

        struct _color_field_state_t
        {
            color_t opened_with; // what the picker's "before" swatch shows: the value the layer came up on
            bool has_opened_with;
            // The person's place - the control's one: the run stands on it and so does the picker
            // in the field's own layer, which is handed it. Kept in every model, the layer's
            // picker having a row of each whatever the field's own shape is.
            _color_place_t place;
        };

        static state_kind_t _color_field_kind(context_t context)
        {
            return register_state(context, "ui.color_field", sizeof(_color_field_state_t), alignof(_color_field_state_t), state_lifetime_t::while_declared);
        }

        // The field in a channel model: the swatch zone and the picker's own channel run as one
        // joined shape. It is the same `_picker_channels` call the popup makes, so a channel is
        // scrubbed and typed in the field exactly as it is in the layer - `joined` is what makes
        // the two into one control, squaring the segments' corners and leaving the outline to the
        // run. `hex` stays the one-slot form and is what a narrow row asks for: the caller knows
        // whether it has the width for four numbers and the field cannot, so this is the model's
        // choice and never a measurement's.
        // What it answers is the run's event, whole - what the fields in it said: `changed` where
        // a channel was typed, and `committed`, `cancelled`, `activated`, `deactivated` with it.
        // It handed on `changed` alone, and a color field in a channel model never said that an
        // edit was finished: an app that takes its undo step from `committed` was given none.
        static field_event_t _color_field_channels(builder_t builder, const _label_t &label, color_t *value, const color_field_options_t &options,
                                                   _color_place_t *place, bool *disclosed, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);

            // The label sits after the run, exactly as a field's sits after its frame - and the
            // row that carries the pair is anonymous, so the run keeps the id the popup anchors
            // to and a test finds the control by.
            const char *visible = label.visible;
            bool labelled = visible && visible[0] != 0;
            if (labelled)
            {
                begin_box(builder, {.width = options.width > 0.0f ? fit() : grow(), .direction = direction_t::row, .gap = points(metrics.spacing_x), .align_y = alignment_t::center, .source = source}, source);
            }

            box_t run = {};
            run.id = label.id;
            run.key = label.key;
            run.direction = direction_t::row;
            run.joined = true; // the segments square their corners; the run carries the outline
            run.width = options.width > 0.0f ? fixed(options.width) : grow();
            run.align_y = alignment_t::center;
            run.source = source;
            // Asked before the run is opened, as a field's frame asks it: a run disabled by the
            // scope it stands in asks for no keyboard.
            bool dimmed = interaction(builder, run).state == control_state_t::disabled;
            begin_box(builder, run, source);
            // The field asking for the keyboard as it appears. In a channel model what takes it
            // is the run's first channel: a number field's scrub, which the keyboard arriving
            // hands over to its editor with the value selected, as Tab arriving does. The vector
            // field says which element that is; asked here, in the scope the channels are
            // declared in.
            _field_auto_focus(builder, _vector_field_value_id(builder, PICKER_CHANNELS, 0, 0), options.auto_focus, options.focus, dimmed);

            // The swatch, the same door it is on the hex form: a segment the run's full height.
            float32_t square = metrics.font_size; // the leading slot's square, as every field's is
            box_t zone = {};
            zone.id = "leading"; // the name the shared anatomy's own door carries, so the two shapes of this field answer to one
            zone.width = fit(square);
            zone.height = fixed(metrics.control_height);
            zone.padding = edges(metrics.padding_x * 0.75f, 0.0f);
            zone.align_x = alignment_t::center;
            zone.align_y = alignment_t::center;
            zone.source = source;
            uint64_t zone_id = id(builder, "leading");
            control_state_t zone_state = interaction(builder, zone_id).state;
            // Composited by hand: a box carries one fill, and the zone is a segment of the run
            // rather than something drawn over the field's own surface. The wash is of `text` and
            // never of `surface_hovered`, because the frame itself turns that token when the
            // pointer is anywhere in it - a zone painted the same color vanishes precisely when
            // it is being pointed at.
            color_t face = tokens.surface;
            if (!options.no_popup)
            {
                color_t washes[CONTROL_STATE_COUNT];
                for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
                {
                    control_state_t wash_state = (control_state_t)(index + 1);
                    float32_t wash = wash_state == control_state_t::active    ? LEADING_ZONE_ACTIVE
                                     : wash_state == control_state_t::hovered ? LEADING_ZONE_HOVER
                                                                              : 0.0f;
                    washes[index] = {face.r + (tokens.text.r - face.r) * wash, face.g + (tokens.text.g - face.g) * wash,
                                     face.b + (tokens.text.b - face.b) * wash, face.a};
                }
                face = _state_color(builder, zone_id, zone_state, washes);
            }
            zone.style.fill = solid(face);
            item_options_t taking = {};
            taking.cursor = options.no_popup ? application::cursor_t::arrow : application::cursor_t::pointer;
            taking.no_blur = true;
            taking.no_focus_ring = true;
            taking.role = role_t::button;
            taking.label = "color";
            item_t taken = begin_item(builder, zone, taking, source);
            *disclosed = taken.clicked && !options.no_popup;
            element_t plate = box(builder, {.id = "swatch", .width = fixed(square), .height = fixed(square), .source = source}, source);
            if (options.mixed)
            {
                _swatch_empty(element_render(builder, plate), square, tokens.border, metrics.corner_radius, 1.0f);
            }
            else
            {
                _swatch(builder, element_render(builder, plate), square, *value, tokens.border, metrics.corner_radius, 1.0f);
            }
            end_box(builder);

            field_event_t typed = _picker_row(builder, options.model, value, place, options.alpha, options.read_only, source, options.mixed);
            end_box(builder); // the run
            if (labelled)
            {
                text(builder, visible, {.source = source}, source);
                end_box(builder); // the row
            }
            return typed;
        }

        field_event_t color_field(builder_t builder, const char *label, color_t *value, const color_field_options_t &options, source_t source)
        {
            field_event_t event = {};
            if (!value)
            {
                set_error("ui::color_field: a color is required");
                return event;
            }
            // The option, where set, wins - `box_t::source`'s rule, and every field's. It was read by
            // nothing here.
            source = options.source.file ? options.source : source;
            _field_decorations_t decorations = {};
            decorations.swatch = value;
            decorations.swatch_empty = options.mixed;
            // The sample is the door, and the only one: a chevron beside it would be a second way
            // into the same layer, and it costs width in the one field whose value - eight hex
            // digits and a hash - has the least to spare. Every color control outside this
            // library is a swatch and its value for the same reason: a color reads as something
            // to press in a way a combo's text never does.
            decorations.leading_opens = !options.no_popup;
            decorations.leading_label = "color";
            decorations.invalid = options.invalid;
            decorations.read_only = options.read_only;

            _label_t named = _label(builder, label, options.id, options.key);
            uint64_t control = id(builder, named.id, named.key);
            uint64_t layer = child_id(control, "picker");
            bool open_now = is_open(builder, layer);
            // The field's entry is written once a frame, at the end, from this copy: the store
            // hands each writer its own copy of an entry and the last one applied stands, so the
            // run, the layer's picker and the "before" swatch each writing for themselves would be
            // two of the three thrown away.
            const _color_field_state_t *before = (const _color_field_state_t *)state(builder, control, _color_field_kind(context(builder)));
            _color_field_state_t kept = {};
            if (before)
            {
                kept = *before;
            }
            const color_t held = *value; // `changed` is the color's, whichever half of the field moved it
            _place_meet(&kept.place, *value);

            // A channel model draws the run instead of the one text slot; everything after this -
            // the layer, its "before" swatch, the picker in it - is the same either way.
            bool disclosed = false;
            bool set = false; // a channel typed, a door of the layer's picker: an act on the color, whatever became of its bytes
            if (options.model != color_model_t::hex)
            {
                event = _color_field_channels(builder, named, value, options, &kept.place, &disclosed, source);
                set = event.changed; // the run's: a channel typed. The field's own `changed` is said below, of the color
            }
            else
            {
                _hex_slot_t slot = _hex_slot(builder, named, options.width, value, options.alpha, options.mixed, options.auto_focus, options.focus, decorations, source);
                event = slot.event;
                set = event.changed; // the slot's: its color moved, or an edit over the stand-in that read as one
                disclosed = slot.disclosed;
            }

            if (!options.no_popup)
            {
                // Read-only opens it too, read-only with it: looking at the numbers a color is
                // made of is exactly what a field one may not edit is still for.
                if (disclosed && !open_now)
                {
                    // `control` and not the frame's item: it is the id of the outermost box either
                    // shape declares - the field's frame, or the channel run - so the layer hangs
                    // under the whole control in both.
                    open(builder, layer, {.kind = layer_kind_t::popup, .anchor_id = control, .placement = {.gap = POPUP_GAP}});
                    kept.opened_with = *value; // the picker's "before" swatch, fixed for as long as the layer is up
                    kept.has_opened_with = true;
                }
                else if (disclosed && open_now)
                {
                    close(builder, layer);
                }
                if (begin_floating(builder, layer, _popup_box(builder, popup_kind_t::panel, 0.0f), {}, source))
                {
                    color_t opened_with = kept.has_opened_with ? kept.opened_with : *value;
                    // The field's own place, handed over: the picker in the layer and the run are
                    // two halves of one control, and a black made in either is the same black.
                    bool picker_set = false;
                    _color_picker(builder, "##picker", value,
                                  {.alpha = options.alpha,
                                   .read_only = options.read_only,
                                   .model = options.model,
                                   .previous = &opened_with,
                                   .swatches = options.swatches,
                                   .swatch_count = options.swatch_count},
                                  &kept.place, &picker_set, source);
                    set = set || picker_set;
                    end_floating(builder);
                }
            }

            if (!before || memcmp(&before->place, &kept.place, sizeof(kept.place)) != 0 || memcmp(&before->opened_with, &kept.opened_with, sizeof(kept.opened_with)) != 0 ||
                before->has_opened_with != kept.has_opened_with)
            {
                _color_field_state_t *write = (_color_field_state_t *)write_state(builder, control, _color_field_kind(context(builder)));
                if (write)
                {
                    *write = kept;
                }
            }
            // **`changed` is the color's**: its bytes, whichever half of the field moved them - a hue
            // typed at a grey moves the place and says nothing. But for a multi-selection, where the
            // color held is a stand-in for several: there a channel typed or a color picked is the
            // edit, the very color the stand-in holds included, since it sets every one of them.
            event.changed = memcmp(&held, value, sizeof(held)) != 0 || (options.mixed && set);
            return event;
        }

    } // namespace ui
} // namespace pyco
