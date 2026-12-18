// editors.cpp - what every editor in the authoring family shares, and the field each is
// wrapped in. Declared in authoring/internal.h and defined here, the way the list-shaped components'
// sorted set and matcher live in components/lists.cpp rather than in whichever component first
// wanted them. The gradient editor needs every one of them and no curve, which is why they are
// here and not in curves.cpp.
//
//  - the handle: the square a person drags, whose mark and hit box are one function;
//  - the snapshot a cancelled drag is put back from: bytes and a count, owned by the store's entry
//    and given back by its release hook;
//  - the report a field gives of the layer its editor opens in: `activated` and `deactivated`, once
//    each, however the layer came and went.

#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace ui
    {
        rectangle_t _authoring_handle_box(vector2_t at, float32_t size)
        {
            float32_t half = size * 0.5f;
            return {at.x - half, at.y - half, size, size};
        }

        void _authoring_snapshot_free(_authoring_snapshot_t *snapshot)
        {
            if (!snapshot)
            {
                return;
            }
            if (snapshot->bytes)
            {
                free(snapshot->allocator, snapshot->bytes, (size_t)snapshot->length * snapshot->stride);
            }
            snapshot->bytes = nullptr;
            snapshot->length = 0;
            snapshot->stride = 0;
            snapshot->taken = false; // given back: none now, which is not a snapshot of nothing
        }

        bool _authoring_snapshot_take(_authoring_snapshot_t *snapshot, allocator_t *allocator, const void *source, uint32_t length, uint32_t stride)
        {
            if (!snapshot)
            {
                return false;
            }
            // A second drag on the same control never lets the store sweep the entry between them -
            // `while_declared` expires on the first frame nobody declares the id, and the id is
            // declared throughout - so re-seeding has to give back what the entry already holds or
            // one block leaks per gesture.
            _authoring_snapshot_free(snapshot);
            snapshot->allocator = allocator ? allocator : allocator_default();
            snapshot->length = 0;
            snapshot->stride = stride;
            if (!length)
            {
                snapshot->taken = true; // a snapshot of nothing is a snapshot: put back, it empties the value
                return true;
            }
            if (!source || !stride)
            {
                return false;
            }
            snapshot->bytes = allocate(snapshot->allocator, (size_t)length * stride);
            if (!snapshot->bytes)
            {
                return false;
            }
            memcpy(snapshot->bytes, source, (size_t)length * stride);
            snapshot->length = length;
            snapshot->taken = true;
            return true;
        }

        bool _authoring_snapshot_restore(const _authoring_snapshot_t &snapshot, void *destination, uint32_t *length, uint32_t capacity)
        {
            if (!snapshot.taken || !length || snapshot.length > capacity)
            {
                return false;
            }
            // A snapshot of nothing puts back nothing but its count, and copies nothing: a memcpy
            // from a null pointer is undefined whatever the size, 0 included.
            if (snapshot.length)
            {
                if (!snapshot.bytes || !destination)
                {
                    return false;
                }
                memcpy(destination, snapshot.bytes, (size_t)snapshot.length * snapshot.stride);
            }
            *length = snapshot.length;
            return true;
        }

        void _authoring_snapshot_release(void *value, void *user_data)
        {
            // (value, user_data), in that order, both void * - getting them the wrong way round
            // compiles, runs and frees nothing at all, which is the data grid's paragraph cache
            // and four thousand laid-out paragraphs for the life of the process.
            PYCO_UNUSED(user_data);
            _authoring_snapshot_free((_authoring_snapshot_t *)value);
        }

        void _authoring_draw_ruler(render_buffer_t buffer, const _ruler_t &ruler, allocator_t *scratch)
        {
            float32_t length = ruler.length;
            float32_t thickness = ruler.thickness;
            if (!(length > 0.0f))
            {
                return;
            }
            bool across = !ruler.vertical;
            float32_t scale = ruler.scale > 0.0f ? ruler.scale : 1.0f;
            float32_t pixel = 1.0f / scale;
            add_rect(buffer, {0.0f, 0.0f, across ? length : thickness, across ? thickness : length}, {.fill = solid(ruler.ground)});
            if (across)
            {
                add_rect(buffer, {0.0f, thickness - pixel, length, pixel}, {.fill = solid(ruler.edge)});
            }
            else
            {
                add_rect(buffer, {thickness - pixel, 0.0f, pixel, length}, {.fill = solid(ruler.edge)});
            }
            paint_t mark = solid(ruler.mark);
            for (uint32_t index = 0; index < ruler.mark_count; index++)
            {
                const _ruler_mark_t &one = ruler.marks[index];
                if (one.along < 0.0f || one.along >= length)
                {
                    continue;
                }
                float32_t reach = one.major ? thickness : thickness / 3.0f;
                if (across)
                {
                    add_rect(buffer, {one.along, thickness - reach, pixel, reach}, {.fill = mark});
                }
                else
                {
                    add_rect(buffer, {thickness - reach, one.along, reach, pixel}, {.fill = mark});
                }
                if (!one.major || !one.label)
                {
                    continue;
                }
                pyco::text::paragraph_t paragraph = pyco::text::layout(ruler.text, ruler.label_style, string(one.label), {}, scratch);
                float32_t width = paragraph.size.x / scale;
                if (one.along + 2.0f + width > length)
                {
                    continue; // half a number off the end of the strip reads as another number
                }
                if (across)
                {
                    add_text(buffer, paragraph, {one.along + 2.0f, 1.0f}, mark);
                }
                else
                {
                    // Turned a quarter anticlockwise so it reads up the strip, below its mark as an
                    // across label is right of its own: the turn is about the text's origin, so that
                    // is put at the label's lower end and the text runs up from there.
                    transform_t turn = {};
                    turn.rotation = -1.5707963f;
                    turn.translation = {1.0f, one.along + 2.0f + width};
                    transform_push(buffer, turn);
                    add_text(buffer, paragraph, {0.0f, 0.0f}, mark);
                    transform_pop(buffer);
                }
            }
            if (ruler.pointer_valid && ruler.pointer >= 0.0f && ruler.pointer < length)
            {
                paint_t hairline = solid(ruler.pointer_color);
                if (across)
                {
                    add_rect(buffer, {ruler.pointer, 0.0f, pixel, thickness}, {.fill = hairline});
                }
                else
                {
                    add_rect(buffer, {0.0f, ruler.pointer, thickness, pixel}, {.fill = hairline});
                }
            }
        }

        struct _authoring_layer_state_t
        {
            bool open; // the layer, as the field last reported it
        };

        static state_kind_t _authoring_layer_kind(context_t owner)
        {
            return register_state(owner, "ui.authoring.layer", sizeof(_authoring_layer_state_t), alignof(_authoring_layer_state_t), state_lifetime_t::while_declared);
        }

        void _authoring_layer_report(builder_t builder, uint64_t control, uint64_t layer, bool opened, bool closed, field_event_t *event)
        {
            state_kind_t kind = _authoring_layer_kind(context(builder));
            const _authoring_layer_state_t *before = (const _authoring_layer_state_t *)state(builder, control, kind);
            bool reported = before && before->open;
            bool open_now = opened || (!closed && is_open(builder, layer));
            if (open_now == reported)
            {
                return;
            }
            event->activated = open_now;
            event->deactivated = !open_now;
            // Written only when it changes, so a field that is never opened never has an entry.
            _authoring_layer_state_t *write = (_authoring_layer_state_t *)write_state(builder, control, kind);
            if (write)
            {
                write->open = open_now; // null: its room was refused and the frame abandoned
            }
        }
    } // namespace ui
} // namespace pyco
