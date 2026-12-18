// pyco_base/src/ui/components/game/slots.cpp - half 2: the slot and the hand.
//
// A slot is **one item that is both ends of a carry**: what is in it is picked up from it - by a
// press that travels, a click, Enter, Space or the pad's south - and what is carried is put down
// on it. Everything a carry is, the core does (`drag_pick_up`, `drag_place`, an item's
// `drag_source` and `drop_target`); the slot is a face, the picture of what is in it, and the
// words it reports. Built on the public core like every control of the family, and it keeps
// nothing: which slot a drag came from and what is over which are asked of the core every frame.
//
// **The hand draws from the drag, not from the slot.** A slot's drag carries, beside the game's
// own bytes, a flavour of the family's: what the slot showed when its thing was picked up. So the
// hand draws while that slot is scrolled away or its screen has changed tab, and the function that
// draws a slot's picture and count is the one that draws the hand's (`_slot_picture`).

#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace ui
    {
        namespace game
        {
            // ---- the family's own flavour -------------------------------------------------
            // What a slot showed: the figure, for a slot that is not skinned, and then the
            // qualified sprite name and the count's text **as characters, each whole** - a head
            // holding their lengths and the characters after it, the record as long as they are.
            // A name and not a paint, because the hand is drawn by whichever context the drag is
            // over: a sheet is registered a context and resolved at that context's scale. And
            // never a name cut to a bound - a cut name is another sprite's, and the hand would
            // draw the wrong thing with nothing said. The figure set is a pointer, so the flavour
            // is the process's own and is named so; a drag that leaves the process does not offer
            // it.
            struct _slot_shown_t
            {
                const shapes::figure_set_t *figures;
                uint32_t figure;
                uint32_t sprite_length; // characters of the sprite's name after this head, a NUL after them; 0 = none
                uint32_t detail_length; // ... and of the count's text after that, with its own
            };

            struct _slot_read_t
            {
                const shapes::figure_set_t *figures;
                uint32_t figure;
                const char *sprite; // into the record's own bytes; null = none
                const char *detail;
            };

            static uint32_t _text_length(const char *text)
            {
                return text ? (uint32_t)strlen(text) : 0;
            }

            // The record, at its exact size, in the frame's own memory: the core copies a source's
            // bytes when the item is declared, and the frame's memory outlives that.
            static const void *_slot_record(builder_t builder, const slot_options_t &options, size_t *size)
            {
                _slot_shown_t head = {};
                head.figures = options.figures;
                head.figure = options.figure;
                head.sprite_length = _text_length(options.sprite);
                head.detail_length = _text_length(options.detail);
                *size = sizeof(head) + (size_t)head.sprite_length + 1 + (size_t)head.detail_length + 1;
                char *bytes = (char *)allocate(frame_allocator(builder), *size);
                memset(bytes, 0, *size);
                memcpy(bytes, &head, sizeof(head));
                if (head.sprite_length)
                {
                    memcpy(bytes + sizeof(head), options.sprite, head.sprite_length);
                }
                if (head.detail_length)
                {
                    memcpy(bytes + sizeof(head) + head.sprite_length + 1, options.detail, head.detail_length);
                }
                return bytes;
            }

            // ... and read back out of a drag's bytes. A record that is not exactly what
            // `_slot_record` writes - another length, a name with no NUL where its length says
            // one is - is not read at all.
            static bool _slot_read(const void *data, size_t size, _slot_read_t *read)
            {
                _slot_shown_t head = {};
                if (!data || size < sizeof(head))
                {
                    return false;
                }
                memcpy(&head, data, sizeof(head));
                if (size != sizeof(head) + (size_t)head.sprite_length + 1 + (size_t)head.detail_length + 1)
                {
                    return false;
                }
                const char *text = (const char *)data + sizeof(head);
                if (text[head.sprite_length] != 0 || text[(size_t)head.sprite_length + 1 + head.detail_length] != 0)
                {
                    return false;
                }
                read->figures = head.figures;
                read->figure = head.figure;
                read->sprite = head.sprite_length ? text : nullptr;
                read->detail = head.detail_length ? text + head.sprite_length + 1 : nullptr;
                return true;
            }

            // ---- the picture ----------------------------------------------------------------
            // What is in a slot and how many of it, in a square `side` points across: **one
            // definition**, the slot's and the hand's, so a thing looks the same in the hand as
            // it did where it lay. The sprite is fitted into its room with its aspect kept, by
            // the one definition every picture in a square goes through (`image_size`,
            // `rectangle_fit`).
            //
            // **The count stands on a plate of its own** (`game.slot.count`), in the far lower
            // corner, as wide as its digits and their padding: over the picture a count reads
            // only where the picture happens to be dark, and a "12" whose 1 is lost in a figure's
            // stroke is a 2. Nothing where there is no count.
            static void _slot_picture(builder_t builder, const char *sprite, const shapes::figure_set_t *figures, uint32_t figure, const char *detail, float32_t side, float32_t alpha, source_t source)
            {
                float32_t inset = side * GAME_SLOT_INSET;
                float32_t room = side - 2.0f * inset;
                box_t frame = {};
                frame.id = "picture";
                frame.width = fixed(side);
                frame.height = fixed(side);
                frame.source = source;
                if (alpha < 1.0f)
                {
                    frame.style.opacity = points(alpha);
                }
                begin_box(builder, frame, source);
                paint_t paint = _game_sprite(builder, sprite);
                if (paint.kind != paint_kind_t::unset)
                {
                    // An element of its own, placed where the fit puts it, and not a rectangle
                    // drawn into the slot's buffer: the solver sets an element on whole pixels,
                    // and a picture an eighth of an odd side in would otherwise be drawn half a
                    // pixel off the grid - which is how `game::sprite` draws the same sprite.
                    vector2_t pictured = {};
                    rectangle_t within = {inset, inset, room, room};
                    rectangle_t fitted = image_size(context(builder), paint, &pictured) ? rectangle_fit(pictured, within) : within;
                    box_t mark = {};
                    mark.id = "mark";
                    mark.width = fixed(fitted.width);
                    mark.height = fixed(fitted.height);
                    mark.position = position_t::absolute;
                    mark.offset = {fitted.x, fitted.y};
                    mark.style.fill = paint;
                    mark.source = source;
                    box(builder, mark, source);
                }
                else if (figures && figure < figures->count)
                {
                    box_t mark = {};
                    mark.id = "mark";
                    mark.width = fixed(side);
                    mark.height = fixed(side);
                    mark.position = position_t::absolute;
                    mark.align_x = alignment_t::center;
                    mark.align_y = alignment_t::center;
                    mark.source = source;
                    begin_box(builder, mark, source);
                    icon_options_t glyph = {};
                    glyph.size = room;
                    icon(builder, *figures, figure, glyph, source);
                    end_box(builder);
                }
                if (detail && *detail)
                {
                    _metrics_t metrics = _metrics(builder);
                    box_t corner = {};
                    corner.id = "count";
                    corner.width = fixed(side);
                    corner.height = fixed(side);
                    corner.position = position_t::absolute;
                    corner.padding = edges(inset * 0.5f);
                    corner.direction = direction_t::row;
                    corner.align_x = alignment_t::end;
                    corner.align_y = alignment_t::end;
                    corner.source = source;
                    begin_box(builder, corner, source);
                    box_t plate = {};
                    plate.id = "plate";
                    plate.padding = edges(metrics.padding_x * GAME_COUNT_PADDING, 0.0f);
                    plate.style = _game_style(builder, GAME_SLOT_COUNT, _flat_count(theme(builder), metrics));
                    plate.source = source;
                    begin_box(builder, plate, source);
                    text_options_t count = {};
                    count.id = "detail";
                    ui::text(builder, detail, count, source);
                    end_box(builder);
                    end_box(builder);
                }
                end_box(builder);
            }

            // ---- the slot -------------------------------------------------------------------
            // The square a slot's picture is drawn in: **the slot's own, whatever size the slot
            // is** - the smaller of its two sides. Where both are said in points that is known
            // as the slot is declared. **Where the solve decides one of them - a slot that grows
            // with its row - the picture is a frame behind the slot's own size**: it is drawn in
            // the slot's solved rectangle, the frame before's like everything a component reads
            // back, so a bag that is resized draws its pictures at the old size for one frame,
            // and on the one frame such a slot first appears in, at the family's control height.
            static float32_t _slot_side(builder_t builder, const box_t &frame, const item_t &resolved)
            {
                bool stated = frame.width.kind == extent_kind_t::fixed && frame.height.kind == extent_kind_t::fixed && !frame.width.device_pixels && !frame.height.device_pixels;
                if (stated)
                {
                    return minimum(frame.width.value, frame.height.value);
                }
                if (resolved.rectangle.width > 0.0f && resolved.rectangle.height > 0.0f)
                {
                    return minimum(resolved.rectangle.width, resolved.rectangle.height) / resolved.scale; // by the scale it was solved at
                }
                return _game_height(builder);
            }

            slot_event_t slot(builder_t builder, const char *label, const slot_options_t &options, source_t source)
            {
                slot_event_t event = {};
                const theme_t &tokens = theme(builder);
                _metrics_t metrics = _metrics(builder);
                const char *name = options.style ? options.style : GAME_SLOT;
                // with an id, the label is text, shown whole
                const char *visible = _label(builder, label, options.id).visible;
                style_t flat[CONTROL_STATE_COUNT];
                _flat_slot(tokens, metrics, flat);
                float32_t height = _game_height(builder);

                box_t frame = {};
                frame.id = options.id ? options.id : label;
                frame.width = _extent_unset(options.width) ? fixed(height) : options.width;
                frame.height = _extent_unset(options.height) ? fixed(height) : options.height;
                frame.direction = direction_t::row;
                frame.align_x = alignment_t::center;
                frame.align_y = alignment_t::center;
                frame.disabled = options.disabled;
                frame.overflow = overflow_t::clip;
                frame.source = source;
                item_t resolved = interaction(builder, frame);
                float32_t side = _slot_side(builder, frame, resolved);

                // **No sixth state.** The item's own state, and over it the drag's two - asked of
                // the core this frame and kept by nobody: the slot the drag in flight came from
                // wears `active`, with its picture dimmed, and a slot a drag it takes is over
                // wears `hovered`, under the pointer and under the cursor alike. Nothing is hot
                // while a payload is carried, so that `hovered` is the family's reading of
                // `drag_over` and never the core's hover. A forced state and `disabled` stand
                // over both, as they stand over everything. What refuses a drag shows nothing of
                // it: its own face, the cursor's where the cursor is on it.
                const drag_payload_t *payload = drag_payload(builder);
                bool this_slots = payload && resolved.id != 0 && payload->source == resolved.id; // the drag this frame shows came from this slot
                bool mine = this_slots && !payload->ended;                                       // ... and is in flight
                control_state_t state = _game_state(builder, frame, resolved);
                if (state != control_state_t::disabled && frame.forced_state == control_state_t::automatic && scope(builder).forced_state == control_state_t::automatic)
                {
                    state = mine ? control_state_t::active : (resolved.drag_over ? control_state_t::hovered : state);
                }
                _game_face_t face = _game_face(builder, resolved.id, name, state, flat);
                frame.style = face.style;

                // **One item, both ends.** What is carried from it is the game's own bytes and,
                // after them, what the slot shows - the hand's flavour - with no image of the
                // core's, and it is put back where it came from: pressed twice, or dragged a few
                // points and let go on itself, the thing is where it was, whatever the game has
                // declared behind its slots. It takes the left button and the right; it says
                // nothing of which drag, so the left alone does, and the right is its second verb
                // however far it wanders.
                bool carries = options.format && *options.format && !options.disabled;
                size_t shown_size = 0;
                const void *shown = carries ? _slot_record(builder, options, &shown_size) : nullptr;
                application::clipboard_flavor_t flavors[2] = {{options.format, options.data, options.size}, {GAME_SLOT_FORMAT.text, shown, shown_size}};
                drag_source_t carried = {};
                carried.flavors = flavors;
                carried.flavor_count = 2;
                carried.operations = options.operations ? options.operations : application::DROP_MOVE;
                carried.put_back = true;
                drop_target_t taking = {};
                taking.formats = options.takes;
                taking.format_count = options.take_count;
                taking.operations = options.take_operations ? options.take_operations : application::DROP_MOVE;
                static const application::gamepad_button_t second[1] = {application::gamepad_button_t::north};

                item_options_t gesture = {};
                gesture.tab_stop = _control_tab_stop(builder, options.disabled);
                gesture.no_focus_ring = true;
                gesture.cursor = application::cursor_t::pointer;
                gesture.role = role_t::button;
                gesture.label = *visible ? nullptr : options.tooltip;
                gesture.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
                gesture.drag_source = carries ? &carried : nullptr;
                gesture.drop_target = options.takes && options.take_count && !options.disabled ? &taking : nullptr;
                gesture.no_drop_highlight = true; // the family's own face says it: `hovered`, above
                gesture.pad_buttons = second;
                gesture.pad_button_count = 1;
                item_t item = begin_item(builder, frame, gesture, source);
                // What is in it is drawn as the slot is: whole; at `GAME_CARRIED_ALPHA` in the
                // slot its drag came from - gone from here, still its place; and in a slot that
                // is disabled as faint as that face, since a thing drawn whole reads as one
                // that can be taken.
                float32_t shown_alpha = mine ? GAME_CARRIED_ALPHA : (state == control_state_t::disabled ? GAME_DISABLED_ALPHA : 1.0f);
                _slot_picture(builder, options.sprite, options.figures, options.figure, options.detail, side, shown_alpha, source);
                end_box(builder);
                game::tooltip(builder, options.tooltip, {}, source);

                // An activation - a click, Enter, Space, the pad's south - picks up what there is
                // to carry, and is `clicked` where there is nothing; under `click_selects` the
                // pointer's click is `clicked` too, and only a key or the pad picks up. The
                // pointer's is told from a key's by `item_t::clicked`, which a key never says.
                bool asked = item.activated && carries && !(options.click_selects && item.clicked);
                if (asked)
                {
                    drag_pick_up(builder, item.id);
                }
                event.event.pressed = item.pressed && item.button == POINTER_BUTTON_LEFT;
                event.event.released = item.released && item.button == POINTER_BUTTON_LEFT;
                event.event.clicked = item.activated && !asked;
                event.event.focus_gained = item.focus_gained;
                event.event.focus_lost = item.focus_lost;
                // **The four words of a carry are the frame's word about the drag it shows, all
                // four, and so they pair.** A drag is first shown in exactly one frame (`began`)
                // and shown ended in exactly one, to everything declared in it, so `picked_up`,
                // `carried`, `put_back` and `taken` are read off the payload this frame shows -
                // from this slot - and neither `item_t::drag_started` nor `item_t::drag_ended` is
                // read at all. Those two are the gesture's words, said in the frame of their
                // events whatever drag that frame shows: with a drag let go and the next picked
                // up inside one frame's events the frame shows the first, ended, and the item
                // says `drag_started` of the second - so `picked_up` taken from the item was
                // never said of a drag begun behind another slot's drop, and said twice of one
                // begun behind this slot's own (the two frames a long random run found, each a
                // line of the case). Five things follow, each with a line of its own. A whole
                // carry inside one frame's events - a pick-up answered, and the key that puts it
                // down in the very next events - is `picked_up` and `put_back` in one frame: that
                // frame shows the drag as this slot's, begun and ended. A drag begun behind
                // another's end is `picked_up` in the frame after, where it is first shown. One
                // let go before that frame is shown by none and is nothing to the slot, said
                // neither as begun nor as ended. A slot that was not declared for a frame of its
                // own carry - its page turned, and turned back - is told the end in the frame it
                // is back, where the core tells a source only if it had a result the frame
                // before. And a gesture that carried nothing is nothing to the slot, with no
                // guard written for it. So of a slot declared in the frames that show its drag,
                // every `put_back` and every `taken` follows a `picked_up`.
                bool ended = this_slots && payload->ended;
                event.picked_up = this_slots && payload->began;
                event.carried = mine;
                event.refused = item.drag_refused;
                event.put_back = ended && payload->operation == 0;
                event.taken = ended ? payload->operation : 0;
                event.over = item.drag_over;
                event.dropped = item.dropped;
                event.drop = item.drop;
                event.secondary = item.right_clicked || (item.pad_pressed && item.pad_button == application::gamepad_button_t::north);
                return event;
            }

            // ---- the hand -------------------------------------------------------------------
            void hand(builder_t builder, const hand_options_t &options, source_t source)
            {
                // Where the drag is, asked first: it answers nothing for a frame that shows no
                // drag or one that has ended, so the hand is gone in the frame its thing is put
                // down - and nothing for a drag that is not in this window.
                drag_place_t place = drag_place(builder);
                if (!place.in_flight || !place.inside)
                {
                    return;
                }
                const void *data = nullptr;
                size_t size = 0;
                _slot_read_t shown = {};
                if (!drag_data(builder, GAME_SLOT_FORMAT.text, &data, &size) || !_slot_read(data, size, &shown))
                {
                    return; // no slot's drag: a tool's chip carried across a game's screen keeps the core's image
                }
                float32_t side = options.size > 0.0f ? options.size : _game_height(builder);
                // **It says where the thing can go**: brighter over what would take it, under the
                // pointer and under the cursor alike.
                float32_t opacity = (options.opacity > 0.0f ? options.opacity : GAME_HAND_OPACITY) * (place.over ? 1.0f : GAME_HAND_IDLE_ALPHA);

                box_t root = {};
                root.id = "game hand";
                root.style.opacity = points(opacity);
                root.source = source;
                overlay_options_t where = {};
                if (place.on_focus)
                {
                    // **Anchored to the cursor's element** and not placed at `point`, which is a
                    // frame old whenever that element has moved - a bag scrolling the cursor into
                    // view moves it. Lifted off the slot, over its upper far corner, so the
                    // slot's own face and the cursor on it stay readable under it: above the
                    // slot, aligned to its far end, with a negative gap - which is overlap, read
                    // so by the room, the flip and the clamp alike. The hand knows the overlap
                    // from its own size and needs nothing of the slot's.
                    where.anchor_id = place.element;
                    where.placement = {side_t::above, alignment_t::end, -side * GAME_HAND_OVERLAP};
                }
                else
                {
                    // **The core's image's construction**: anchored at the pointer itself, the
                    // clear room round the picture the root's padding and not a gap - so
                    // whichever way the placement turns it at the window's edges, the picture's
                    // nearest corner is that far from the pointer on both axes, an exact mirror,
                    // and it never covers what it points at.
                    root.padding = edges(DRAG_IMAGE_OFFSET);
                    where.anchor_point = place.point;
                    where.at_point = true;
                    where.placement = {side_t::right, alignment_t::start, 0.0f};
                }
                begin_overlay(builder, root, where, source);
                box_t plate = {};
                plate.id = "plate";
                plate.style = _game_style(builder, options.style ? options.style : GAME_HAND, style_t{}); // the flat default is nothing: the picture alone
                plate.source = source;
                begin_box(builder, plate, source);
                _slot_picture(builder, shown.sprite, shown.figures, shown.figure, shown.detail, side, 1.0f, source);
                end_box(builder);
                end_overlay(builder);
            }
        } // namespace game
    } // namespace ui
} // namespace pyco
