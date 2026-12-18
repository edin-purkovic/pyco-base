// pyco_base/src/ui/components/tags.cpp - the tag input.
//
// A frame of chips with an entry after them, and the first control in this library that takes
// typing. On the imgui engine it was a layout pre-pass in the component - chip widths measured,
// positions accumulated, a line break decided, the entry placed at the end and the frame's height
// worked out - because imgui had no wrapping row. Here the frame *is* a wrapping row: the chips
// and the entry are its children, the entry is a grow child with a floor, and the solver breaks
// the line when what is left is narrower than that floor. There is nothing left of the pre-pass.
//
// The frame carries the look and the entry inside it carries the keyboard, which is the shape
// every field in this library has: the frame's border turns to `focus_ring` when the entry is
// focused, and the entry asks for no focus ring of its own. It is why child_id exists - the
// frame is declared first and has to ask about a child that does not exist yet.

#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace ui
    {
        constexpr float32_t CHIP_HEIGHT_FACTOR = 0.6875f; // of the control row: a chip is a control inside a control
        constexpr float32_t CHIP_PADDING_X = 6.0f;        // points
        constexpr float32_t CHIP_GAP = 4.0f;              // points between chips, and between a chip and the entry
        constexpr float32_t CHIP_CLOSE_FACTOR = 0.8f;     // of the chip's height: the x's own square
        constexpr float32_t CHIP_CROSS = 3.0f;            // points from the centre of the x to each arm's end
        constexpr float32_t CHIP_CROSS_WIDTH = 1.2f;      // points
        constexpr float32_t ENTRY_MINIMUM_WIDTH = 70.0f;  // points: less than this and the entry takes a line of its own
        constexpr const char *ENTRY_PLACEHOLDER = "add a tag and press enter";
        constexpr uint32_t NO_CHIP = 0xffffffffu; // "nothing is being removed": never the count, which grows as this frame commits

        // Everything up to a comma is a tag and what follows the last one stays in the entry:
        // pasting "red, green, blue" leaves three chips and an empty entry. The pieces go
        // through add_tag, which is where trimming, the refusal of empties and of duplicates,
        // and the copy onto the struct's allocator live.
        static bool _commit_commas(tag_input_t *tags)
        {
            bool changed = false;
            char *comma;
            while ((comma = strchr(tags->text, ',')) != nullptr)
            {
                char piece[sizeof(tags->text)];
                size_t length = (size_t)(comma - tags->text);
                memcpy(piece, tags->text, length);
                piece[length] = 0;
                changed = add_tag(tags, piece) || changed;
                memmove(tags->text, comma + 1, strlen(comma + 1) + 1);
            }
            return changed;
        }

        // One chip: its label, and the x that removes it. The x is an item of its own inside
        // the chip, so it is hit before the chip and drawn over it - the order two overlapping
        // items are declared in is the order they are hit in.
        static bool _chip(builder_t builder, const char *tag, uint32_t index, float32_t height, const _metrics_t &metrics, bool disabled, source_t source)
        {
            const theme_t &tokens = theme(builder);
            float32_t close = height * CHIP_CLOSE_FACTOR;
            box_t chip = {};
            chip.id = "chip";
            chip.key = index + 1; // 0 is "no key": a chip is keyed from one
            chip.height = fixed(height);
            chip.direction = direction_t::row;
            chip.align_y = alignment_t::center;
            chip.padding = {points(CHIP_PADDING_X), {}, {}, {}};
            chip.style.fill = solid(disabled ? _fade(tokens.surface_active, _disabled_alpha()) : tokens.surface_active);
            chip.style.corner_radius = corners(metrics.corner_radius);
            chip.source = source;
            begin_box(builder, chip, source);

            text(builder, tag, {.source = source}, source);

            box_t remove = {};
            remove.id = "remove";
            remove.width = fixed(close);
            remove.height = fixed(height);
            item_options_t options = {};
            options.cursor = application::cursor_t::pointer;
            options.no_focus_ring = true; // the ring belongs to the field, not to a decoration inside it: a scope forcing `focused` would otherwise ring every x
            options.role = role_t::button;
            options.label = "remove";
            item_t taken = item(builder, remove, options, source);

            // The x, drawn rather than an icon: it is two points long and a glyph at that size
            // is a smudge. It reddens under the pointer, which is the only affordance a chip
            // has that it can be removed.
            render_buffer_t buffer = element_render(builder, taken.element);
            float32_t centre_x = close * 0.5f;
            float32_t centre_y = height * 0.5f;
            color_t color = taken.state == control_state_t::disabled ? tokens.text_disabled : (taken.hovered ? tokens.error : tokens.text_muted);
            stroke_t arm = {};
            arm.paint = solid(color);
            arm.width = points(CHIP_CROSS_WIDTH);
            vector2_t down[2] = {{centre_x - CHIP_CROSS, centre_y - CHIP_CROSS}, {centre_x + CHIP_CROSS, centre_y + CHIP_CROSS}};
            vector2_t up[2] = {{centre_x - CHIP_CROSS, centre_y + CHIP_CROSS}, {centre_x + CHIP_CROSS, centre_y - CHIP_CROSS}};
            add_stroke(buffer, down, 2, arm);
            add_stroke(buffer, up, 2, arm);

            end_box(builder);
            return taken.clicked;
        }

        bool tag_input(builder_t builder, const char *label, tag_input_t *tags, const tag_input_options_t &options, source_t source)
        {
            if (!tags)
            {
                return false;
            }
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            float32_t chip_height = metrics.control_height * CHIP_HEIGHT_FACTOR;
            bool disabled = options.disabled || scope(builder).disabled;

            // The entry's id, one level under the frame's, before either exists: the frame's
            // border says whether the entry has the keyboard, and the frame is declared first.
            // A scope forcing `focused` counts as focused - a gallery and a golden image have
            // no keyboard to focus with, and a field drawn as focused without its border is
            // not drawn as focused.
            _label_t named = _label(builder, label, options.id, options.key);
            uint64_t frame_id = id(builder, named.id, named.key);
            uint64_t entry_id = child_id(frame_id, "entry");
            item_t entry_before = interaction(builder, entry_id);
            // ... and a text drag the entry takes lights it the same way, wherever in the frame it
            // is held: the entry says "here" with a caret, and the frame says which field.
            bool focused = !disabled && (entry_before.focused || entry_before.state == control_state_t::focused || entry_before.drag_over);

            // The label is drawn after the frame, as every labelled control here draws it, and
            // the row around the two is anonymous so that the frame keeps the id the caller's
            // label gives it.
            const char *visible = named.visible;
            bool labelled = visible && visible[0];
            if (labelled)
            {
                // fit when the field has a width of its own: a grow row inside a fit parent
                // measures as nothing, and a field with a fixed width does not need one.
                box_t row = {};
                row.width = options.width > 0.0f ? fit() : grow();
                row.direction = direction_t::row;
                row.gap = points(metrics.spacing_x);
                row.align_y = alignment_t::center;
                row.style.text = disabled ? solid(tokens.text_disabled) : paint_t{}; // the label fades with the field
                row.source = source;
                begin_box(builder, row, source);
            }

            box_t frame = {};
            frame.id = named.id;
            frame.key = named.key;
            frame.width = options.width > 0.0f ? fixed(options.width) : grow();
            frame.height = fit(metrics.control_height);
            frame.direction = direction_t::row;
            frame.wrap = true;
            frame.gap = points(CHIP_GAP);
            frame.padding = edges(metrics.padding_x * 0.5f, (metrics.control_height - chip_height) * 0.5f);
            frame.align_y = alignment_t::center;
            frame.disabled = options.disabled;
            frame.style.fill = solid(disabled ? _fade(tokens.surface, _disabled_alpha()) : tokens.surface);
            frame.style.border = solid(focused ? tokens.focus_ring : tokens.border);
            frame.style.border_width = points(focused ? maximum(metrics.border_width, tokens.focus_ring_width) : metrics.border_width);
            frame.style.corner_radius = corners(metrics.corner_radius);
            frame.style.text = disabled ? solid(tokens.text_disabled) : paint_t{}; // the chips' labels and the entry's text
            frame.source = options.source;

            // A press on the frame's own space - between the chips, under them on a wrapped
            // line - belongs to the entry: it is a field, and every field takes the keyboard
            // wherever it is clicked. no_blur keeps the press from taking focus away first.
            item_options_t frame_options = {};
            frame_options.no_blur = true;
            frame_options.no_focus_ring = true;
            frame_options.drop_onto = entry_id; // ... and a text drag held anywhere in the frame is the entry's, for the same reason
            frame_options.cursor = application::cursor_t::text;
            frame_options.role = role_t::group;
            item_t surface = begin_item(builder, frame, frame_options, source);

            bool changed = false;
            uint32_t removing = NO_CHIP;
            for (uint32_t index = 0; index < tags->tags.length; index++)
            {
                if (_chip(builder, tags->tags.data[index], index, chip_height, metrics, disabled, source))
                {
                    removing = index;
                }
            }

            _editing_options_t entry = {};
            entry.placeholder = tags->tags.length == 0 ? (options.placeholder ? options.placeholder : ENTRY_PLACEHOLDER) : options.placeholder;
            entry.width = grow(1.0f, ENTRY_MINIMUM_WIDTH);
            entry.height = fixed(chip_height);
            entry.label = labelled ? visible : nullptr; // what names the field when nothing drawn inside it does
            entry.source = source;
            _editing_result_t typed = _editing(builder, "entry", 0, tags->text, sizeof(tags->text), entry);

            end_box(builder);
            if (labelled)
            {
                text(builder, visible, {.source = source}, source);
                end_box(builder);
            }

            if (surface.clicked && !typed.item.clicked)
            {
                focus(builder, entry_id, focus_reason_t::pointer); // a press on the frame: no ring
            }
            if (typed.committed)
            {
                changed = add_tag(tags, tags->text) || changed;
                tags->text[0] = 0;
            }
            changed = _commit_commas(tags) || changed;
            // Backspace the editing did not take is Backspace at the start of an empty entry:
            // the last chip comes back off. That the editor refuses a command it could not
            // carry out is the whole mechanism - nothing here inspects the caret.
            for (uint32_t index = 0; index < typed.unhandled_count; index++)
            {
                if (typed.unhandled[index].key == application::key_t::backspace && tags->tags.length > 0)
                {
                    removing = tags->tags.length - 1;
                }
            }
            if (removing != NO_CHIP && removing < tags->tags.length)
            {
                remove_tag(tags, removing);
                changed = true;
            }
            return changed;
        }

        // The three calls over the caller's own array - trimming, the refusal of empties and of
        // duplicates, and the copy onto the struct's allocator. They are the app's handle on the
        // value and take no builder, so they are as usable outside a frame as inside one.
        static bool _tag_equals(const char *tag, const char *text, size_t length)
        {
            return strncmp(tag, text, length) == 0 && tag[length] == 0;
        }

        // Trims, refuses empty and duplicates, copies onto the struct's allocator.
        static bool _commit_tag(tag_input_t *tags, const char *begin, const char *end)
        {
            while (begin < end && (*begin == ' ' || *begin == '\t'))
            {
                begin++;
            }
            while (end > begin && (end[-1] == ' ' || end[-1] == '\t'))
            {
                end--;
            }
            size_t length = (size_t)(end - begin);
            if (length == 0)
            {
                return false;
            }
            for (uint32_t tag_index = 0; tag_index < tags->tags.length; tag_index++)
            {
                if (_tag_equals(tags->tags.data[tag_index], begin, length))
                {
                    return false;
                }
            }
            if (!tags->allocator)
            {
                tags->allocator = allocator_default();
            }
            if (!tags->tags.allocator)
            {
                tags->tags.allocator = tags->allocator;
            }
            // **The copy's room and the list's, each asked**: the text is what was typed or pasted, any
            // length (`length + 1` in size_t), and a tag with either refused is no tag - false, said, nothing kept.
            char *copy = (char *)allocate(tags->allocator, length + 1);
            if (!copy)
            {
                set_error("ui: the room for a tag of %zu byte(s) was refused", length);
                return false;
            }
            memcpy(copy, begin, length);
            copy[length] = 0;
            if (!list_push(&tags->tags, copy))
            {
                free(tags->allocator, copy, length + 1);
                set_error("ui: the room for one more tag was refused");
                return false;
            }
            return true;
        }

        bool add_tag(tag_input_t *tags, const char *tag)
        {
            return _commit_tag(tags, tag, tag + strlen(tag));
        }

        void remove_tag(tag_input_t *tags, uint32_t tag_index)
        {
            if (tag_index >= tags->tags.length)
            {
                return;
            }
            char *tag = tags->tags.data[tag_index];
            free(tags->allocator ? tags->allocator : allocator_default(), tag, strlen(tag) + 1);
            list_remove_ordered(&tags->tags, tag_index);
        }

        void clear_tags(tag_input_t *tags)
        {
            while (tags->tags.length > 0)
            {
                remove_tag(tags, tags->tags.length - 1);
            }
            list_free(&tags->tags);
            tags->text[0] = 0;
        }
    } // namespace ui
} // namespace pyco
