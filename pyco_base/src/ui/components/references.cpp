// pyco::ui - the reference field.
//
// An asset slot: a field whose value is the app's own id for a thing - a texture, a sound, a node
// - and which owns nothing about what that id refers to. It asks: `describe` names a value,
// `resolve` says what a drag's bytes are, and the picker pulls its candidates a screenful at a
// time. So the same field serves a project of ten thousand textures and a scene of twelve nodes,
// and none of either is copied here.
//
// It is the field frame's anatomy with a value that is one item rather than an editing element:
// the picture or the icon in the leading slot, which is the picker's door; the name and its detail;
// the clear mark trailing. The frame is what takes a drop - the field takes a thing whole - so the
// core's highlight is on the frame and follows its rounding; and it takes one only when `resolve`
// has said, about the bytes the drag in flight carries, that they are a value this field would
// hold. That is the field deciding by content, which is what keeps a texture slot dark under a
// sound.

#include "internal.h"

#include <string.h>

namespace pyco
{
    namespace ui
    {
        constexpr uint32_t REFERENCE_FILTER_CAPACITY = 64;   // bytes of the picker's search, the terminator included
        constexpr uint32_t REFERENCE_PICKER_ROWS = 8;        // rows the picker shows before it scrolls
        constexpr float32_t REFERENCE_PICKER_WIDTH = 220.0f; // points: the narrowest the picker is, however narrow its field
        constexpr float32_t REFERENCE_SLOT_RADIUS = 0.15f;   // of the slot's side: a thumbnail's corners, as a gradient's ramp has them
        constexpr float32_t REFERENCE_NAME_EMS = 3.0f;       // of the font size: the least a name is cut to, once its detail has gone - a few letters and the mark
        constexpr const char *REFERENCE_NONE = "None";
        constexpr const char *REFERENCE_MISSING = "missing";
        constexpr const char *REFERENCE_FALLBACK_ICON = "link"; // what stands in the slot for a value that brings no picture and no icon of its own

        // What the field keeps between frames: the picker's search and its cursor, and whether
        // the field said it was active - so `activated` and `deactivated` are said once each,
        // against what was last said rather than against a list of the ways a picker can close.
        struct _reference_state_t
        {
            char filter[REFERENCE_FILTER_CAPACITY];
            int32_t highlight; // the row the arrows are on, among "None" and the candidates; -1 = none
            bool active;       // the field has the keyboard or its picker is open: what was last reported
        };

        static state_kind_t _reference_kind(context_t owner)
        {
            return register_state(owner, "ui.reference_field", sizeof(_reference_state_t), alignof(_reference_state_t), state_lifetime_t::while_declared);
        }

        // ---- what is drawn of a value -------------------------------------------------------

        // The leading slot's face: the app's picture, or its icon, or the library's stand-in -
        // in one color, which is `error` for a value that refers to nothing.
        struct _reference_slot_t
        {
            paint_t picture;
            const shapes::figure_set_t *figures;
            uint32_t icon;
            color_t color;
            vector2_t picture_size; // the picture's own size (`image_size`), asked where there is a context to ask; {} = it fills the plate
        };

        static void _reference_slot_draw(render_buffer_t buffer, float32_t size, float32_t alpha, void *user_data)
        {
            const _reference_slot_t *slot = (const _reference_slot_t *)user_data;
            if (slot->picture.kind != paint_kind_t::unset)
            {
                // An image is tinted by its paint's color, and none reads as white: the alpha of
                // a dimmed field goes there.
                paint_t picture = slot->picture;
                if (picture.color.a == 0.0f && picture.color.r == 0.0f && picture.color.g == 0.0f && picture.color.b == 0.0f)
                {
                    picture.color = {1.0f, 1.0f, 1.0f, 1.0f};
                }
                picture.color.a *= alpha;
                // Fitted into the plate, its aspect kept (`rectangle_fit`): a thumbnail that is
                // not square is not squashed into one.
                style_t plate = {};
                plate.fill = picture;
                plate.corner_radius = corners(size * REFERENCE_SLOT_RADIUS);
                add_rect(buffer, rectangle_fit(slot->picture_size, {0.0f, 0.0f, size, size}), plate);
                return;
            }
            if (slot->figures && slot->icon < slot->figures->count)
            {
                add_icon(buffer, *slot->figures, slot->icon, {0.0f, 0.0f}, size, solid(_fade(slot->color, alpha)));
            }
        }

        // A value as the field shows it. `known` is the app's own answer: false is a value that
        // refers to nothing the app knows, which is drawn as missing and never as a blank.
        struct _reference_shown_t
        {
            reference_t described;
            _reference_slot_t slot;
            bool known;
        };

        static _reference_shown_t _reference_show(context_t owner, const reference_field_options_t &options, uint64_t value, const theme_t &tokens, bool dimmed)
        {
            _reference_shown_t shown = {};
            shown.known = value != 0 && options.describe(options.user_data, value, &shown.described);
            color_t color = dimmed ? tokens.text_disabled : (value != 0 && !shown.known ? tokens.error : tokens.text_muted);
            shown.slot = {shown.described.picture, shown.described.figures, shown.described.icon, color, {}};
            image_size(owner, shown.described.picture, &shown.slot.picture_size);
            if (value == 0 || !shown.known)
            {
                shown.slot.picture = {}; // nothing to picture: the glyph, in the color that says which
            }
            if (!shown.slot.figures || shown.slot.icon >= shown.slot.figures->count)
            {
                uint32_t fallback = 0;
                if (icon_index(builtin_icons(), REFERENCE_FALLBACK_ICON, &fallback))
                {
                    shown.slot.figures = &builtin_icons();
                    shown.slot.icon = fallback;
                }
            }
            return shown;
        }

        // The name and the detail after it, as a value and a picker's row both show them.
        // **The name is the last thing to give way.** The detail is the secondary word - a kind,
        // a folder - so where the two do not fit together it goes first, and it goes **whole**:
        // the name, the room between and the detail stand in a collapsing row, and a collapsing
        // row hides a child or shows it. The detail has the lowest priority, the room between
        // the next - said outright, where "the last declared first among equals" would have
        // given the same order by accident - and the name never collapses: with the two gone it
        // is cut at its end, down to its floor and no further.
        //
        // The floor is REFERENCE_NAME_EMS and it is a `fit`'s minimum, so it is also the least
        // the name's box *is*: a name shorter than that stands in a box of the floor's width,
        // and its detail goes that much sooner than the two words alone would ask - a minimum
        // width as CSS has it, and not worth a second shaping of every name every frame to make
        // exact. Nothing of the floor reaches the field: the row grows from nothing, as a
        // field's width is its caller's. **Under the floor** the row is narrower than the name's
        // box; the box holds its floor and hangs out of the row, and the field's value clips it
        // - so the leaf is never left at no width at all, where a truncating leaf is drawn
        // whole. A picker's row clips nothing and does not have to: its popup is never under
        // REFERENCE_PICKER_WIDTH, where the slot and the floor always fit.
        //
        // The first form was the name growing with no floor beside a detail that kept its width,
        // which is the order backwards twice: the name was cut to its mark beside a whole detail,
        // and narrower still its leaf was left exactly no width, so the name lay whole across
        // the detail. (And two leaves that both truncate shrink in proportion, which reads
        // "brick_no...  textu...": neither word.)
        //
        // The name's leaf lies in a **row** of its own: `priority` and `never_collapse` are a
        // box's, and a `fit` leaf *across* a column keeps its width however narrow the column is
        // made - it has to lie along its box to be cut with it.
        static void _reference_words(builder_t builder, const char *name, const char *detail, color_t name_color, color_t detail_color, source_t source)
        {
            _metrics_t metrics = _metrics(builder);
            float32_t floor = metrics.font_size * REFERENCE_NAME_EMS;
            begin_box(builder, {.width = grow(), .direction = direction_t::row, .align_y = alignment_t::center, .collapse = true, .source = source}, source);
            begin_box(builder, {.id = "name", .width = fit(floor), .direction = direction_t::row, .never_collapse = true, .source = source}, source);
            text(builder, name ? name : "", {.truncate = pyco::text::truncate_t::end, .width = fit(floor), .style = {.text = solid(name_color)}, .source = source}, source);
            end_box(builder);
            if (detail && detail[0])
            {
                // what stands between the two: the gap the two words had, and all the room there is over it
                box(builder, {.id = "between", .width = grow(1.0f, metrics.spacing_x), .priority = 1, .source = source}, source);
                begin_box(builder, {.id = "detail", .direction = direction_t::row, .source = source}, source);
                text(builder, detail, {.style = {.text = solid(detail_color)}, .source = source}, source);
                end_box(builder);
            }
            end_box(builder);
        }

        // ---- the drop -----------------------------------------------------------------------

        // The value the drag in flight would give this field, if any: the first of the field's
        // formats the drag offers, and what `resolve` makes of the bytes it carries in it. Asked
        // on every frame such a drag is in flight - the verdict is about the app's state as well
        // as the bytes, so nothing of it is kept.
        static bool _reference_offered(builder_t builder, const reference_field_options_t &options, uint64_t *value)
        {
            if (!options.resolve || !options.formats)
            {
                return false;
            }
            const drag_payload_t *payload = drag_payload(builder);
            if (!payload || payload->ended)
            {
                return false;
            }
            for (uint32_t index = 0; index < options.format_count; index++)
            {
                const char *offered = drag_offers(builder, options.formats[index]);
                const void *data = nullptr;
                size_t size = 0;
                if (offered && drag_data(builder, offered, &data, &size))
                {
                    return options.resolve(options.user_data, offered, data, size, value); // the first it offers, and no other: the field's order is its preference
                }
            }
            return false;
        }

        // ---- the picker ---------------------------------------------------------------------

        struct _reference_picker_t
        {
            const reference_field_options_t *options;
            _reference_state_t *live;
            uint64_t current; // the field's value, or 0 where it has none to mark
            bool mixed;
            float32_t minimum_width;
            uint64_t anchor; // the field's frame: the picker stands under it and is never narrower than it on the screen
        };

        // One row of the picker: a candidate with its picture, or "None". Not a tab stop - the
        // search above it holds the keyboard for as long as the picker is open, and a row that
        // took it would take the typing with it. True when it was pressed.
        static bool _reference_row(builder_t builder, const _reference_picker_t &picker, uint64_t value, bool highlighted, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            _reference_shown_t shown = _reference_show(context(builder), *picker.options, value, tokens, false);
            bool none = value == 0;
            bool chosen = !picker.mixed && value == picker.current;

            box_t row = {};
            row.id = "candidate";
            row.key = value; // named by what it is and keyed by which: two assets called "noise" are one name and two rows
            row.width = grow();
            row.height = fixed(metrics.control_height);
            row.direction = direction_t::row;
            row.gap = points(metrics.spacing_x);
            row.padding = edges(metrics.spacing_y, 0.0f);
            row.align_y = alignment_t::center;
            row.source = source;
            item_t probe = interaction(builder, row);
            color_t rest = highlighted ? tokens.surface_active : (chosen ? _fade(tokens.surface_active, 0.5f) : color_t{});
            color_t fill = highlighted ? rest : _state_fill(builder, probe.id, probe.state, rest, tokens.surface_hovered, tokens.surface_active, rest);
            row.style.fill = fill.a > 0.0f ? solid(fill) : paint_t{};
            row.style.corner_radius = corners(metrics.corner_radius);
            item_t taken = begin_item(builder, row, {.no_focus_ring = true, .cursor = application::cursor_t::pointer, .role = role_t::menu_item, .label = none ? REFERENCE_NONE : shown.described.name}, source);
            element_t plate = box(builder, {.id = "picture", .width = fixed(metrics.font_size), .height = fixed(metrics.font_size), .source = source}, source);
            if (!none)
            {
                _reference_slot_draw(element_render(builder, plate), metrics.font_size, 1.0f, &shown.slot);
            }
            if (none)
            {
                _reference_words(builder, REFERENCE_NONE, nullptr, tokens.text_muted, tokens.text_muted, source);
            }
            else if (shown.known)
            {
                _reference_words(builder, shown.described.name, shown.described.detail, tokens.text, tokens.text_muted, source);
            }
            else
            {
                _reference_words(builder, REFERENCE_MISSING, shown.described.detail, tokens.error, tokens.error, source);
            }
            end_box(builder);
            return taken.clicked;
        }

        // The picker's layer, declared while it is open: the search, which holds the keyboard,
        // and under it the rows - "None" first where the field may be cleared, then the app's
        // candidates for what has been typed, **only the ones the window shows**. True when a row
        // was taken, with its value in `picked`; `dismissed` when Escape asked for it to close.
        static bool _reference_picker(builder_t builder, uint64_t layer, const _reference_picker_t &picker, uint64_t *picked, bool *dismissed, source_t source)
        {
            // under the field and never narrower than it, on the screen, whoever opened it
            floating_options_t placed = {.anchor_id = picker.anchor, .placement = {.gap = POPUP_GAP}, .no_narrower_than_anchor = true};
            if (!begin_floating(builder, layer, _popup_box(builder, popup_kind_t::panel, picker.minimum_width), placed, source))
            {
                return false;
            }
            const reference_field_options_t &options = *picker.options;
            _reference_state_t *live = picker.live;
            _metrics_t metrics = _metrics(builder);
            bool taken = false;

            // The search. Up and Down are the list's, Enter takes the row they are on and Escape
            // closes the picker - all four the picker's, however the keymap binds them. The field
            // **passes** them (`text_field_options_t::passed`, the one rule a finder's field uses):
            // never declared there, they go on to the item round the search and the rows, which
            // declares them and reads them back. The item stands between the panel and its children, so it takes the
            // panel's gap (`_popup_box`'s), or the rows close up on the search.
            chord_t list_chords[4] = {{application::key_t::up, 0}, {application::key_t::down, 0}, {application::key_t::enter, 0}, {application::key_t::escape, 0}};
            item_t list = begin_item(builder, {.id = "list", .direction = direction_t::column, .gap = points(metrics.spacing_y), .width = grow(), .source = source},
                                     {.keys = list_chords, .key_count = PYCO_COUNT_OF(list_chords)}, source);
            _field_decorations_t decorations = {};
            uint32_t glass = 0;
            if (icon_index(builtin_icons(), "search", &glass))
            {
                decorations.leading_set = &builtin_icons();
                decorations.leading_icon = glass;
            }
            _field_t search = _field_begin(builder, _label(builder, "##search", nullptr), 0.0f, 0.0f, decorations, source);
            char before[REFERENCE_FILTER_CAPACITY];
            memcpy(before, live->filter, sizeof(before));
            _editing_options_t editing = {};
            editing.placeholder = "Search";
            editing.width = grow();
            editing.passed = list_chords;
            editing.passed_count = PYCO_COUNT_OF(list_chords);
            editing.no_text_drop = true; // a drag's press outside closed the picker before it could be over this
            editing.label = "search";
            editing.source = source;
            _editing(builder, "value", 0, live->filter, sizeof(live->filter), editing); // its edits are in the filter; its keys are the list's
            _field_end(builder, search, decorations, source);
            uint64_t rows = id(builder, "rows");
            if (!element_result(builder, search.value_id).present)
            {
                // The first frame the picker is declared: what is typed next is the search, and the
                // list is at its top - a scroll offset is the store's and outlives the layer, so
                // one left far down by the last visit would open this one there.
                focus(builder, search.value_id, focus_reason_t::pointer);
                set_scroll_offset(builder, rows, {0.0, 0.0});
            }

            uint32_t offset = options.no_clear ? 0u : 1u; // the "None" row
            uint32_t count = options.candidate_count(options.user_data, live->filter);
            uint32_t total = offset + count;
            if (memcmp(before, live->filter, sizeof(before)) != 0)
            {
                live->highlight = count ? (int32_t)offset : (total ? 0 : -1); // what was typed narrowed the list: the cursor goes to its first candidate
            }
            live->highlight = total ? clamp(live->highlight, -1, (int32_t)total - 1) : -1;

            int32_t moved = 0;
            for (uint32_t index = 0; index < list.key_count; index++)
            {
                application::key_t pressed = list.keys[index].key;
                if (pressed == application::key_t::down || pressed == application::key_t::up)
                {
                    moved += pressed == application::key_t::down ? 1 : -1;
                }
                else if (pressed == application::key_t::enter && live->highlight >= 0)
                {
                    *picked = (uint32_t)live->highlight < offset ? 0 : options.candidate(options.user_data, live->filter, (uint32_t)live->highlight - offset);
                    taken = true;
                }
                else if (pressed == application::key_t::escape)
                {
                    *dismissed = true;
                }
            }

            // The rows, in a window the core scrolls. Its height is said here, so the rows it
            // shows are arithmetic from this frame's own numbers and the app is asked for those
            // and no others - on the first frame too, where a height read back from the solve
            // would be none and every candidate would be pulled.
            float32_t row_height = metrics.control_height;
            uint32_t shown_rows = minimum(total, REFERENCE_PICKER_ROWS);
            float32_t viewport = (float32_t)shown_rows * row_height;
            if (moved != 0 && total)
            {
                live->highlight = clamp(live->highlight + moved, 0, (int32_t)total - 1);
                // ... and the cursor's row into the window, written live so this frame's rows are the ones it is among
                float64_t at = scroll_offset(builder, rows).y;
                float64_t top = (float64_t)live->highlight * (float64_t)row_height;
                at = minimum(at, top);
                at = maximum(at, top + (float64_t)row_height - (float64_t)viewport);
                set_scroll_offset(builder, rows, {0.0, at});
            }
            if (total)
            {
                begin_box(builder, {.id = "rows", .width = grow(), .height = fixed(viewport), .overflow = overflow_t::scroll_y, .scrollbars = true, .source = source}, source);
                uint32_t first = 0;
                uint32_t last = total;
                _visible_window(scroll_offset(builder, rows).y, viewport, row_height, total, 1, &first, &last);
                spacer(builder, (float32_t)first * row_height);
                for (uint32_t row = first; row < last; row++)
                {
                    uint64_t value = row < offset ? 0 : options.candidate(options.user_data, live->filter, row - offset);
                    if (_reference_row(builder, picker, value, (int32_t)row == live->highlight, source) && !taken)
                    {
                        *picked = value;
                        taken = true;
                    }
                }
                spacer(builder, (float32_t)(total - last) * row_height);
                end_box(builder);
            }
            if (!count)
            {
                text_muted(builder, live->filter[0] ? "No matches" : "Nothing to pick", {.padding = edges(metrics.spacing_y, metrics.spacing_y * 0.5f), .source = source}, source);
            }
            end_box(builder); // the list's item
            end_floating(builder);
            return taken;
        }

        // ---- the field ----------------------------------------------------------------------

        reference_event_t reference_field(builder_t builder, const char *label, uint64_t *value, const reference_field_options_t &options, source_t source)
        {
            reference_event_t event = {};
            if (!value || !options.describe)
            {
                set_error("ui::reference_field: a value and a describe callback are required");
                return event;
            }
            // The option, where set, wins - `box_t::source`'s rule: a component passes its caller's
            // place through it, and the call's own is what stands where it passed none. It stood the
            // other way round here, where the option was read by nothing: a call's own place is
            // always there in a debug build.
            source = options.source.file ? options.source : source;
            context_t owner = context(builder);
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            _label_t named = _label(builder, label, options.id, options.key);
            uint64_t control = id(builder, named.id, named.key);
            uint64_t layer = child_id(control, "picker");
            uint64_t value_id = child_id(control, "value");
            state_kind_t kind = _reference_kind(owner);
            const _reference_state_t *stored = (const _reference_state_t *)state(builder, control, kind);
            _reference_state_t live = stored ? *stored : _reference_state_t{};

            bool fixed_value = options.read_only || options.disabled;
            bool pickable = options.candidate_count && options.candidate && !fixed_value;
            bool clearable = !options.no_clear && !fixed_value;
            bool has_value = *value != 0 && !options.mixed;
            bool open_now = is_open(builder, layer);

            // What the frame takes: the drag in flight, when the field's resolver says its bytes
            // are a value. Declared only then, so the core's highlight and the image's badge say
            // yes or no before the pointer arrives and the release does what they said.
            uint64_t offered = 0;
            drop_target_t takes = {options.formats, options.format_count, options.operations ? options.operations : application::DROP_LINK};
            bool taking = !fixed_value && _reference_offered(builder, options, &offered);

            _reference_shown_t shown = _reference_show(context(builder), options, has_value ? *value : 0, tokens, options.disabled);
            _field_decorations_t decorations = {};
            decorations.leading_draw = _reference_slot_draw;
            decorations.leading_user_data = &shown.slot;
            decorations.leading_opens = pickable; // the picture is the door, and a door that opens nothing is not one
            decorations.leading_label = "pick";
            decorations.clear_button = clearable;
            decorations.has_value = *value != 0 || options.mixed;
            decorations.invalid = options.invalid;
            decorations.read_only = options.read_only;
            decorations.disabled = options.disabled;
            decorations.gesture = _field_gesture_t::acts;
            decorations.drop_target = taking ? &takes : nullptr;
            _field_t field = _field_begin(builder, named, options.width, 0.0f, decorations, source);

            // The drop, before the value is declared so the frame it lands in shows it. `resolve`
            // is asked again of the bytes it was dropped with, and may answer differently - the
            // thing was deleted in the frame between - in which case nothing changes and nothing
            // is said, the drag's source having been told a frame's declarations ago.
            if (field.surface.dropped && !fixed_value && options.resolve)
            {
                uint64_t dropped = 0;
                bool resolved = options.resolve(options.user_data, field.surface.drop.format, field.surface.drop.data, field.surface.drop.size, &dropped) && dropped != 0;
                // The value it already holds, let go on it: nothing changed, so nothing is said -
                // `dropped` is "the change came from a drop", and `committed` is where an app
                // groups an undo step. A mixed field is the exception: its values differ, and a
                // drop sets them all, whichever of them this one happens to be.
                if (resolved && (dropped != *value || options.mixed))
                {
                    *value = dropped;
                    event.dropped = true;
                    has_value = !options.mixed;
                    shown = _reference_show(context(builder), options, has_value ? *value : 0, tokens, options.disabled);
                }
            }

            // The value: one item, which is the field's tab stop. A click on it asks where the
            // thing is and a double click asks for it to be opened; neither changes anything.
            chord_t chords[5] = {};
            uint32_t chord_count = 0;
            if (pickable)
            {
                chords[chord_count++] = {application::key_t::enter, 0};
                chords[chord_count++] = {application::key_t::space, 0};
                chords[chord_count++] = {application::key_t::down, application::MODIFIER_ALT};
            }
            if (clearable)
            {
                chords[chord_count++] = {application::key_t::delete_key, 0};
                chords[chord_count++] = {application::key_t::backspace, 0};
            }
            box_t words = {};
            words.id = "value";
            words.width = grow();
            words.height = grow();
            words.direction = direction_t::row;
            words.gap = points(metrics.spacing_x);
            words.align_y = alignment_t::center;
            words.overflow = overflow_t::clip;
            words.source = source;
            item_options_t interactive = {};
            interactive.focusable = true;
            interactive.tab_stop = true;
            interactive.no_activation_keys = true; // Enter and Space open the picker here; they are not a press on the value
            interactive.no_focus_ring = true;      // the frame carries the look
            interactive.keys = chords;
            interactive.key_count = chord_count;
            interactive.cursor = has_value && shown.known ? application::cursor_t::pointer : application::cursor_t::arrow; // a press acts only where there is a thing to show
            interactive.role = role_t::button;
            interactive.label = field.label;
            item_t taken = begin_item(builder, words, interactive, source);
            color_t muted = options.disabled ? tokens.text_disabled : tokens.text_muted;
            if (options.mixed)
            {
                _reference_words(builder, FIELD_MIXED_TEXT, nullptr, muted, muted, source);
            }
            else if (*value == 0)
            {
                _reference_words(builder, REFERENCE_NONE, nullptr, muted, muted, source);
            }
            else if (shown.known)
            {
                _reference_words(builder, shown.described.name, shown.described.detail, options.disabled ? tokens.text_disabled : tokens.text, muted, source);
            }
            else
            {
                color_t error = options.disabled ? tokens.text_disabled : tokens.error;
                _reference_words(builder, REFERENCE_MISSING, shown.described.detail, error, error, source);
            }
            end_box(builder);
            _field_result_t trailing = _field_end(builder, field, decorations, source);

            if (has_value && shown.known)
            {
                event.opened = taken.double_clicked;
                event.located = taken.clicked && !taken.double_clicked; // the second press of a double click opens: it does not ask again where the thing is
            }

            // Clearing: the mark, and Delete or Backspace on the value.
            bool clear = trailing.cleared;
            bool open = field.leading_disclosed;
            for (uint32_t index = 0; index < chord_count; index++)
            {
                if (!key(taken, chords[index]))
                {
                    continue;
                }
                bool clears = chords[index].key == application::key_t::delete_key || chords[index].key == application::key_t::backspace;
                clear = clear || clears;
                open = open || !clears;
            }
            if (clear && clearable && (*value != 0 || options.mixed))
            {
                *value = 0;
                event.cleared = true;
            }

            // The picker. Opening it puts the keyboard on the field first, so that closing it -
            // by a pick, by Escape, by a press outside - hands the keyboard back to the field,
            // which is where the layer found it.
            if (open && pickable && !open_now)
            {
                live.filter[0] = 0;
                live.highlight = options.no_clear ? 0 : 1; // the first candidate, past "None"
                focus(builder, value_id, focus_reason_t::pointer);
                open_now = true;
                ui::open(builder, layer, {.kind = layer_kind_t::popup, .anchor_id = field.surface.id, .placement = {.gap = POPUP_GAP}, .focus = layer_focus_t::take});
            }
            else if (open_now && !pickable)
            {
                close(builder, layer); // locked, or its candidates taken away, while it was open
                open_now = false;
            }
            if (open_now && pickable)
            {
                _reference_picker_t picker = {};
                picker.options = &options;
                picker.live = &live;
                picker.current = *value;
                picker.mixed = options.mixed;
                picker.minimum_width = REFERENCE_PICKER_WIDTH; // its own least; the field's width is the solve's (no_narrower_than_anchor)
                picker.anchor = field.surface.id;
                uint64_t picked = 0;
                bool dismissed = false;
                if (_reference_picker(builder, layer, picker, &picked, &dismissed, source))
                {
                    if (picked != *value || options.mixed)
                    {
                        *value = picked;
                        event.picked = true;
                    }
                    dismissed = true;
                }
                if (dismissed)
                {
                    close(builder, layer);
                }
            }

            event.field.changed = event.dropped || event.picked || event.cleared;
            event.field.committed = event.field.changed;
            // Active is the field having the keyboard or its picker open; said against what was
            // last said, so each is said once however the picker came and went.
            bool active = taken.focused || is_open(builder, layer);
            event.field.activated = active && !live.active;
            event.field.deactivated = !active && live.active;
            live.active = active;
            // Field by field, never a memcmp: the struct ends in padding after a bool, and the
            // bytes of a search after its terminator are whatever was typed before.
            if (stored ? (strcmp(live.filter, stored->filter) != 0 || live.highlight != stored->highlight || live.active != stored->active) : (active || live.filter[0] || live.highlight != 0))
            {
                _reference_state_t *write = (_reference_state_t *)write_state(builder, control, kind);
                if (write)
                {
                    *write = live;
                }
            }
            return event;
        }
    } // namespace ui
} // namespace pyco
