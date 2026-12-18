// render.cpp - the ui core's render buffer: the recording API (rects from
// a style, strokes tessellated into feathered quads, paths rasterised into the atlas, clips
// and transforms pushed and popped), element-local buffers recorded on any builder in the
// element's own pixels, and the emission at end - a forward walk over the solved tree that
// writes one fixed-size record per primitive into the frame's buffer, each with its clip,
// transform, band and layer, for the two renderers to consume.

#include "internal.h"
#include <math.h>   // floorf, sqrtf, acosf, cosf, sinf, fabsf
#include <stdlib.h> // qsort: a lit text's stops

namespace pyco
{
    namespace ui
    {
        constexpr uint32_t NO_SLOT = 0xffffffffu;
        constexpr float32_t QUAD_FEATHER = 1.0f;     // pixels either side of a stroke's outer edges
        constexpr float32_t ROUND_TOLERANCE = 0.25f; // pixels: how far a round join's or cap's polygon may sit inside the true arc
        constexpr float32_t THUMB_MINIMUM = 20.0f;   // points: a scrollbar thumb never shrinks below this
        constexpr float32_t THUMB_INSET = 2.0f;      // points, from the track's edges across its axis
        constexpr float32_t THUMB_ALPHA = 0.5f;      // of the theme's text_muted: reads on every background
        constexpr uint32_t QUAD_EDGE_SHIFT = 4;      // flags bits 4..7: which of a quad's edges are feathered (edge i runs p_i -> p_i+1); shared edges between two pieces of one stroke stay hard, so no seam shows
        constexpr uint32_t QUAD_ALL_EDGES = 0xfu;
        constexpr uint32_t OVERLAY_ELEMENT = 0;

        // ---- affine helpers -------------------------------------------------------------
        // Records carry shapes' 2x3 affine: x' = a x + c y + e, y' = b x + d y + f.

        shapes::transform_t _affine_of(const _transform_t &record)
        {
            return {record.forward[0], record.forward[1], record.forward[2], record.forward[3], record.forward[4], record.forward[5]};
        }

        shapes::transform_t _affine_invert(const shapes::transform_t &transform)
        {
            float32_t determinant = transform.a * transform.d - transform.b * transform.c;
            if (fabsf(determinant) < 1.0e-12f)
            {
                return {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
            }
            float32_t inverse = 1.0f / determinant;
            shapes::transform_t result = {};
            result.a = transform.d * inverse;
            result.b = -transform.b * inverse;
            result.c = -transform.c * inverse;
            result.d = transform.a * inverse;
            result.e = -(result.a * transform.e + result.c * transform.f);
            result.f = -(result.b * transform.e + result.d * transform.f);
            return result;
        }

        static _transform_t _transform_record(const shapes::transform_t &forward)
        {
            shapes::transform_t inverse = _affine_invert(forward);
            _transform_t record = {};
            record.forward[0] = forward.a;
            record.forward[1] = forward.b;
            record.forward[2] = forward.c;
            record.forward[3] = forward.d;
            record.forward[4] = forward.e;
            record.forward[5] = forward.f;
            record.inverse[0] = inverse.a;
            record.inverse[1] = inverse.b;
            record.inverse[2] = inverse.c;
            record.inverse[3] = inverse.d;
            record.inverse[4] = inverse.e;
            record.inverse[5] = inverse.f;
            return record;
        }

        // A box's or a buffer's transform_t as an affine on pixels: scale, then rotation, then
        // the translation (points, scaled), about the local origin.
        shapes::transform_t _box_affine(const transform_t &transform, float32_t scale)
        {
            vector2_t factor = {transform.scale.x != 0.0f ? transform.scale.x : 1.0f, transform.scale.y != 0.0f ? transform.scale.y : 1.0f};
            shapes::transform_t result = shapes::transform_scale(factor);
            if (transform.rotation != 0.0f)
            {
                result = shapes::transform_multiply(result, shapes::transform_rotate(transform.rotation));
            }
            return shapes::transform_multiply(result, shapes::transform_translate({transform.translation.x * scale, transform.translation.y * scale}));
        }

        static float32_t _render_length(length_t length, float32_t scale, float32_t unset)
        {
            if (!length.set)
            {
                return unset;
            }
            return length.device_pixels ? length.value : length.value * scale;
        }

        static float32_t _affine_magnitude(const shapes::transform_t &transform)
        {
            float32_t magnitude = shapes::transform_magnitude(transform);
            return magnitude > 1.0e-6f ? magnitude : 1.0f;
        }

        // ---- the sink: where records go -----------------------------------------------------
        // Recording writes into a builder's local chain (an element's buffer, the overlay),
        // emission into the frame's finished list; both go through here, so a rect, an image
        // or a stroke is built by one function whichever side asks for it.

        struct _sink_t
        {
            _builder_t *builder;
            uint32_t local; // 0 = the frame's finished buffer
            uint32_t clip;
            uint32_t transform;
            uint32_t band;
            uint32_t layer;
            float32_t opacity;
            float32_t scale; // what its records are in: the element's, for a radius, a border, a shadow and an image paint's rule (_paint_pixel_scale)
        };

        static _primitive_t *_push_primitive(_sink_t *sink, _primitive_kind_t kind, uint32_t flags)
        {
            _builder_t *builder = sink->builder;
            _primitive_t *primitive = nullptr;
            if (sink->local)
            {
                // Its room and its link's first: refused, null, and the frame is abandoned.
                uint32_t index = builder->local_primitives.length;
                if (!list_reserve(&builder->local_primitives, index + 1) || !list_reserve_more(&builder->local_next, 1))
                {
                    _abandon(builder, "a drawing record");
                    return nullptr;
                }
                primitive = &list_push_reserved(&builder->local_primitives);
                list_push_reserved(&builder->local_next) = 0u;
                _local_t *local = &builder->locals.data[sink->local];
                if (local->last)
                {
                    builder->local_next.data[local->last] = index;
                }
                else
                {
                    local->first = index;
                }
                local->last = index;
                local->count++;
            }
            else
            {
                primitive = list_push_zeroed(&builder->primitives);
                if (!primitive)
                {
                    _abandon(builder, "a record of the frame's");
                    return nullptr;
                }
            }
            primitive->header[0] = (uint32_t)kind | (flags << 8) | (sink->band << 16) | (sink->layer << 20);
            primitive->header[1] = sink->clip;
            primitive->header[2] = sink->transform;
            return primitive;
        }

        // ---- gradients ------------------------------------------------------------------
        // A gradient paint's run goes into the table its sink writes to - the frame's, or the
        // builder's local one for a record in an element's own buffer, mapped into the frame's at
        // emission - and the record carries the index of the run's header. A run equal to the last
        // one that table took is that run again, so a page of one two-color gradient is one run
        // however many records draw it, and two records merge in the software rasteriser exactly
        // when they did before there was a table: it compares colors[1], and equal runs have equal
        // indices.

        static uint32_t _float_bits(float32_t value)
        {
            uint32_t bits = 0;
            memcpy(&bits, &value, sizeof(bits));
            return bits;
        }

        // The paint's run, packed as the table holds it, the sink's opacity applied to every stop:
        // the inline pair as the two-stop run it is. -> the entries written, a header and a stop each.
        static uint32_t _pack_run(const paint_t &paint, float32_t opacity, _gradient_entry_t out[GRADIENT_MAXIMUM_STOPS + 1])
        {
            gradient_t pair = {};
            const gradient_t *run = paint.gradient;
            if (!run)
            {
                pair = gradient_two(paint.color, paint.color_end);
                run = &pair;
            }
            uint32_t count = minimum(run->stop_count, GRADIENT_MAXIMUM_STOPS);
            out[0] = {{(uint32_t)paint.geometry.kind, (uint32_t)run->space, (uint32_t)run->spread, count}};
            for (uint32_t stop = 0; stop < count; stop++)
            {
                const gradient_stop_t &source = run->stops[stop];
                out[1 + stop] = {{_float_bits(source.position), _float_bits(source.midpoint), _pack_color(source.color, opacity), 0u}};
            }
            return count + 1;
        }

        // 0, the empty header, when its room is refused: the caller's builder is abandoned there.
        static uint32_t _append_run(list_t<_gradient_entry_t> *table, uint32_t *last, const _gradient_entry_t *run, uint32_t entries)
        {
            if (*last && *last + entries == table->length && memcmp(table->data + *last, run, entries * sizeof(_gradient_entry_t)) == 0)
            {
                return *last;
            }
            if (!list_reserve_more(table, entries))
            {
                return 0;
            }
            uint32_t header = table->length;
            for (uint32_t entry = 0; entry < entries; entry++)
            {
                list_push_reserved(table) = run[entry];
            }
            *last = header;
            return header;
        }

        // A local record's run into the frame's table, at emission.
        static uint32_t _emit_run(_builder_t *builder, uint32_t local_header)
        {
            if (!local_header || local_header >= builder->local_gradients.length)
            {
                return 0;
            }
            const _gradient_entry_t *run = builder->local_gradients.data + local_header;
            uint32_t entries = 1 + minimum(run->data[3], GRADIENT_MAXIMUM_STOPS);
            if (local_header + entries > builder->local_gradients.length)
            {
                return 0;
            }
            uint32_t header = _append_run(&builder->gradients, &builder->gradient_last, run, entries);
            if (!header)
            {
                _abandon(builder, "a gradient of the frame's"); // never the empty header in its place
            }
            return header;
        }

        // The run and its two points over `box`: unit coordinates of the painted box into its
        // pixels, `{}` for both being top -> bottom, which gradient(from, to) has always meant.
        static void _set_gradient(_sink_t *sink, _primitive_t *primitive, const paint_t &paint, rectangle_t box)
        {
            gradient_geometry_t laid = _gradient_laid(paint.geometry); // zero points: the kind's own placement
            vector2_t start = laid.start;
            vector2_t end = laid.end;
            primitive->gradient[0] = box.x + start.x * box.width;
            primitive->gradient[1] = box.y + start.y * box.height;
            primitive->gradient[2] = box.x + end.x * box.width;
            primitive->gradient[3] = box.y + end.y * box.height;
            _gradient_entry_t run[GRADIENT_MAXIMUM_STOPS + 1];
            uint32_t entries = _pack_run(paint, sink->opacity, run);
            _builder_t *builder = sink->builder;
            primitive->colors[0] = entries > 1 ? run[1].data[2] : 0u; // the first stop's color, for what reads a record's fill
            primitive->colors[1] = sink->local ? _append_run(&builder->local_gradients, &builder->local_gradient_last, run, entries)
                                               : _append_run(&builder->gradients, &builder->gradient_last, run, entries);
            if (!primitive->colors[1])
            {
                _abandon(builder, "a gradient's run"); // 0 is the empty header, never a run: its room was refused
            }
        }

        // The paint's color and, for a gradient, its run and its two points over `box`; an image
        // reads as its tint.
        static uint32_t _paint_fill(_sink_t *sink, _primitive_t *primitive, const paint_t &paint, rectangle_t box)
        {
            if (paint.kind == paint_kind_t::unset)
            {
                return 0;
            }
            if (paint.kind == paint_kind_t::gradient)
            {
                _set_gradient(sink, primitive, paint, box);
                return PRIMITIVE_GRADIENT;
            }
            primitive->colors[0] = _pack_color(paint.kind == paint_kind_t::image && paint.color.a == 0.0f ? color_t{1.0f, 1.0f, 1.0f, 1.0f} : paint.color, sink->opacity);
            return 0;
        }

        static void _corner_radii(const corners_t &corners, float32_t scale, rectangle_t rectangle, float32_t out[4])
        {
            float32_t limit = minimum(rectangle.width, rectangle.height) * 0.5f;
            out[0] = clamp(_render_length(corners.top_left, scale, 0.0f), 0.0f, limit);
            out[1] = clamp(_render_length(corners.top_right, scale, 0.0f), 0.0f, limit);
            out[2] = clamp(_render_length(corners.bottom_right, scale, 0.0f), 0.0f, limit);
            out[3] = clamp(_render_length(corners.bottom_left, scale, 0.0f), 0.0f, limit);
        }

        static void _set_rectangle(_primitive_t *primitive, rectangle_t rectangle)
        {
            primitive->rectangle[0] = rectangle.x;
            primitive->rectangle[1] = rectangle.y;
            primitive->rectangle[2] = rectangle.width;
            primitive->rectangle[3] = rectangle.height;
        }

        // ---- images ---------------------------------------------------------------------

        // An image paint's whole extent in source pixels - what a `source` of {} stands for, and
        // what the uv is derived against: its surface's where it carries one, else its texture's.
        // One answer, for the renderer's slot and for `image_size`.
        static bool _image_extent(const _context_t *state, const paint_t &paint, uint32_t *width, uint32_t *height)
        {
            *width = 0;
            *height = 0;
            if (paint.surface && paint.surface->pixels)
            {
                *width = paint.surface->width;
                *height = paint.surface->height;
            }
#if !defined(PYCO_NO_GRAPHICS)
            if (handle_is_valid(paint.texture.handle) && graphics::is_valid(state->graphics))
            {
                uint32_t texture_width = 0;
                uint32_t texture_height = 0;
                if (graphics::texture_size(state->graphics, paint.texture, &texture_width, &texture_height) && !*width)
                {
                    *width = texture_width;
                    *height = texture_height;
                }
            }
#else
            PYCO_UNUSED(state); // without the graphics module a paint has no texture to ask about
#endif
            return *width != 0 && *height != 0;
        }

        bool image_size(context_t context, const paint_t &paint, vector2_t *size)
        {
            if (size)
            {
                *size = {};
            }
            _context_t *state = _context(context);
            if (!state || !size || paint.kind != paint_kind_t::image)
            {
                return false;
            }
            // What this backend draws the paint from: a paint that names nothing alive there
            // draws nothing, and has no size to give however much its other half holds.
            bool alive = state->backend == backend_t::software && paint.surface && paint.surface->pixels;
#if !defined(PYCO_NO_GRAPHICS)
            uint32_t texture_width = 0;
            uint32_t texture_height = 0;
            alive = alive || (state->backend == backend_t::gpu && handle_is_valid(paint.texture.handle) && graphics::is_valid(state->graphics) &&
                              graphics::texture_size(state->graphics, paint.texture, &texture_width, &texture_height));
#endif
            uint32_t width = 0;
            uint32_t height = 0;
            if (!alive || !_image_extent(state, paint, &width, &height))
            {
                return false;
            }
            vector2_t whole = paint.source.width > 0.0f && paint.source.height > 0.0f ? vector2_t{paint.source.width, paint.source.height} : vector2_t{(float32_t)width, (float32_t)height};
            bool turned = paint.rotation == rotation_t::quarter || paint.rotation == rotation_t::three_quarters;
            *size = turned ? vector2_t{whole.y, whole.x} : whole;
            return true;
        }

        uint32_t _image_slot(_builder_t *builder, const paint_t &paint, uint32_t *width, uint32_t *height)
        {
            for (uint32_t slot_index = 0; slot_index < builder->images.length; slot_index++)
            {
                const _image_slot_t *slot = &builder->images.data[slot_index];
                bool same = slot->surface == paint.surface;
#if !defined(PYCO_NO_GRAPHICS)
                same = same && handle_equals(slot->texture.handle, paint.texture.handle);
#endif
                if (same)
                {
                    *width = slot->width;
                    *height = slot->height;
                    return slot_index;
                }
            }
            _image_slot_t slot = {};
            slot.surface = paint.surface;
#if !defined(PYCO_NO_GRAPHICS)
            slot.texture = paint.texture;
#endif
            if (!_image_extent(builder->state, paint, &slot.width, &slot.height))
            {
                return NO_SLOT;
            }
            if (!list_push(&builder->images, slot))
            {
                _abandon(builder, "an image's slot");
                return NO_SLOT;
            }
            *width = slot.width;
            *height = slot.height;
            return builder->images.length - 1;
        }

        // One image record: `source` in source pixels onto `rectangle`, stretched or repeated
        // every `pixel_scale` drawn pixels per source pixel.
        static void _push_image(_sink_t *sink, rectangle_t rectangle, rectangle_t source, uint32_t slot, uint32_t source_width, uint32_t source_height, image_fit_t fit, float32_t pixel_scale, const float32_t radii[4], uint32_t tint, uint32_t extra_flags, rotation_t rotation = rotation_t::none)
        {
            if (rectangle.width <= 0.0f || rectangle.height <= 0.0f || source.width <= 0.0f || source.height <= 0.0f)
            {
                return;
            }
            uint32_t flags = extra_flags | (((uint32_t)rotation & 3u) << PRIMITIVE_ROTATION_SHIFT);
            float32_t repeat_x = 1.0f;
            float32_t repeat_y = 1.0f;
            if (fit == image_fit_t::tile)
            {
                flags |= PRIMITIVE_TILE;
                // **A quarter turn swaps which source extent covers which destination axis**, so
                // a tiled pattern counts its repeats against the *rotated* source or a turned
                // pattern tiles at the wrong rate on both axes at once.
                bool turned = rotation == rotation_t::quarter || rotation == rotation_t::three_quarters;
                float32_t across = turned ? source.height : source.width;
                float32_t down = turned ? source.width : source.height;
                repeat_x = rectangle.width / (across * pixel_scale);
                repeat_y = rectangle.height / (down * pixel_scale);
            }
            _primitive_t *primitive = _push_primitive(sink, _primitive_kind_t::image, flags);
            if (!primitive)
            {
                return; // abandoned, and said
            }
            _set_rectangle(primitive, rectangle);
            if (radii)
            {
                memcpy(primitive->radii, radii, sizeof(primitive->radii));
            }
            primitive->colors[0] = tint;
            primitive->uv[0] = source.x / (float32_t)source_width;
            primitive->uv[1] = source.y / (float32_t)source_height;
            primitive->uv[2] = (source.x + source.width) / (float32_t)source_width;
            primitive->uv[3] = (source.y + source.height) / (float32_t)source_height;
            primitive->header[3] = slot;
            primitive->extra[2] = repeat_x;
            primitive->extra[3] = repeat_y;
        }

        // A nine-slice's corner, on the pixel grid. The nine cells are nine records blended side
        // by side, so a cell boundary that lands mid-pixel is covered twice at partial coverage
        // and what is under the box shows through it as a hairline - measured at 23 % of the page
        // along every seam of a paint drawn at a pixel scale of 1.5. The corner
        // is the part that must not scale, so it keeps whole pixels and the stretched edge beside
        // it absorbs the fraction; and it is never rounded away entirely, since a corner drawn as
        // no pixels at all takes the shape's corner with it.
        static float32_t _snap_corner(float32_t drawn, float32_t inset)
        {
            if (inset <= 0.0f || drawn <= 0.0f)
            {
                return 0.0f;
            }
            return maximum(1.0f, floorf(drawn + 0.5f));
        }

        // Two snapped corners that no longer fit between them: the room is shared in their own
        // proportion, so a symmetric pair gives way symmetrically and neither goes negative.
        static void _fit_corners(float32_t extent, float32_t *near_corner, float32_t *far_corner)
        {
            float32_t room = floorf(maximum(extent, 0.0f));
            float32_t total = *near_corner + *far_corner;
            if (total <= room)
            {
                return;
            }
            *near_corner = floorf(room * (*near_corner / total) + 0.5f);
            *far_corner = room - *near_corner;
        }

        float32_t _paint_density(const paint_t &paint) { return paint.density > 0.0f ? paint.density : 1.0f; }

        // **The paint says its rule and the scale is the emission's**: what a
        // paint holds is good at any scale and in any zoom, and only the sink knows the scale it
        // draws at. Pixel art's rule rounds DOWN and never below 1. Down rather than to-nearest is
        // not taste: a corner larger than proportionate is what runs a small control into the
        // shrink path of _emit_image_paint, where the corner is scaled down again and drops texels
        // - a 16-point toggle at 1.5 with a 4-texel inset spends 16 of its 24 pixels on corners
        // rounded up and 8 rounded down. Rounding down never degrades; rounding up degrades exactly
        // where the control is smallest. A pattern is not pixel art in that sense:
        // its texel is a length in points, drawn exactly, a square of 3.5 points being 3.5 times the
        // scale.
        float32_t _paint_pixel_scale(const paint_t &paint, float32_t scale)
        {
            if (paint.pixel_scale > 0.0f)
            {
                return paint.pixel_scale;
            }
            if (paint.texel_points > 0.0f)
            {
                return paint.texel_points * scale;
            }
            return maximum(1.0f, floorf(scale / _paint_density(paint)));
        }

        // An image paint over a rectangle: one record, or nine for a sliced one - corners at
        // their source size times the pixel scale, edges and centre stretched or tiled - sharing
        // one texture, so batching is unaffected and the shader knows nothing about slices.
        static void _emit_image_paint(_sink_t *sink, rectangle_t rectangle, const paint_t &paint, const float32_t radii[4])
        {
            uint32_t source_width = 0;
            uint32_t source_height = 0;
            uint32_t slot = _image_slot(sink->builder, paint, &source_width, &source_height);
            if (slot == NO_SLOT)
            {
                return;
            }
            rectangle_t source = paint.source.width > 0.0f && paint.source.height > 0.0f ? paint.source : rectangle_t{0.0f, 0.0f, (float32_t)source_width, (float32_t)source_height};
            float32_t pixel_scale = _paint_pixel_scale(paint, sink->scale);
            uint32_t tint = _pack_color(paint.color.a == 0.0f ? color_t{1.0f, 1.0f, 1.0f, 1.0f} : paint.color, sink->opacity);
            // Nearest where the paint asks for it, or - saying nothing - where it is pixel art: a
            // sliced or tiled paint at a whole pixel scale. `linear` is the one way to refuse both.
            bool pixel_art = pixel_scale == floorf(pixel_scale) && (paint.slices.left.set || paint.slices.top.set || paint.slices.right.set || paint.slices.bottom.set ||
                                                                    paint.edge_fit == image_fit_t::tile || paint.center_fit == image_fit_t::tile);
            bool nearest = paint.sampling == image_sampling_t::nearest || (paint.sampling == image_sampling_t::automatic && pixel_art);
            uint32_t flags = nearest ? PRIMITIVE_NEAREST : 0;
            if (flags & PRIMITIVE_NEAREST)
            {
                // Pixel art is drawn on the pixel grid. An element's rectangle is snapped by the
                // solver, but a command's is whatever the component wrote times the scale, and a
                // nine-slice whose *origin* is off the grid has every seam off it by the same
                // fraction however whole its corners are (the buffer cases of
                // test_ui_sliced_seams). The edges are snapped, not the origin and the size,
                // so a box that spans whole pixels keeps its far edge where it was.
                float32_t left = floorf(rectangle.x + 0.5f);
                float32_t top = floorf(rectangle.y + 0.5f);
                float32_t right = floorf(rectangle.x + rectangle.width + 0.5f);
                float32_t bottom = floorf(rectangle.y + rectangle.height + 0.5f);
                rectangle = {left, top, right - left, bottom - top};
                if (rectangle.width <= 0.0f || rectangle.height <= 0.0f)
                {
                    return;
                }
            }
            bool sliced = paint.slices.left.set || paint.slices.top.set || paint.slices.right.set || paint.slices.bottom.set;
            if (!sliced)
            {
                _push_image(sink, rectangle, source, slot, source_width, source_height, paint.center_fit == image_fit_t::tile ? image_fit_t::tile : image_fit_t::stretch, pixel_scale, radii, tint, flags, paint.rotation);
                return;
            }
            float32_t inset_left = clamp(paint.slices.left.set ? paint.slices.left.value : 0.0f, 0.0f, source.width);
            float32_t inset_top = clamp(paint.slices.top.set ? paint.slices.top.value : 0.0f, 0.0f, source.height);
            float32_t inset_right = clamp(paint.slices.right.set ? paint.slices.right.value : 0.0f, 0.0f, source.width - inset_left);
            float32_t inset_bottom = clamp(paint.slices.bottom.set ? paint.slices.bottom.value : 0.0f, 0.0f, source.height - inset_top);
            // **The insets are the source's and the corners are the drawn box's, and a rotation is
            // what stands between them.** Under a quarter turn clockwise the source's bottom edge
            // becomes the drawn left one, so the drawn corner sizes are the source insets
            // permuted - everything below (the proportional shrink, the snap, the re-fit) is about
            // the *drawn* box and therefore reads the permuted ones.
            float32_t edges[4] = {inset_left, inset_top, inset_right, inset_bottom};
            uint32_t turn = (uint32_t)paint.rotation & 3u;
            float32_t drawn_left = edges[(0 + 4 - turn) % 4] * pixel_scale;
            float32_t drawn_top = edges[(1 + 4 - turn) % 4] * pixel_scale;
            float32_t drawn_right = edges[(2 + 4 - turn) % 4] * pixel_scale;
            float32_t drawn_bottom = edges[(3 + 4 - turn) % 4] * pixel_scale;
            float32_t snap_left = drawn_left;
            float32_t snap_top = drawn_top;
            float32_t snap_right = drawn_right;
            float32_t snap_bottom = drawn_bottom;
            if (drawn_left + drawn_right > rectangle.width && drawn_left + drawn_right > 0.0f)
            {
                float32_t factor = rectangle.width / (drawn_left + drawn_right);
                drawn_left *= factor;
                drawn_right *= factor;
            }
            if (drawn_top + drawn_bottom > rectangle.height && drawn_top + drawn_bottom > 0.0f)
            {
                float32_t factor = rectangle.height / (drawn_top + drawn_bottom);
                drawn_top *= factor;
                drawn_bottom *= factor;
            }
            drawn_left = _snap_corner(drawn_left, snap_left);
            drawn_right = _snap_corner(drawn_right, snap_right);
            drawn_top = _snap_corner(drawn_top, snap_top);
            drawn_bottom = _snap_corner(drawn_bottom, snap_bottom);
            _fit_corners(rectangle.width, &drawn_left, &drawn_right);
            _fit_corners(rectangle.height, &drawn_top, &drawn_bottom);
            float32_t columns[4] = {rectangle.x, rectangle.x + drawn_left, rectangle.x + rectangle.width - drawn_right, rectangle.x + rectangle.width};
            float32_t rows[4] = {rectangle.y, rectangle.y + drawn_top, rectangle.y + rectangle.height - drawn_bottom, rectangle.y + rectangle.height};
            float32_t source_columns[4] = {source.x, source.x + inset_left, source.x + source.width - inset_right, source.x + source.width};
            float32_t source_rows[4] = {source.y, source.y + inset_top, source.y + source.height - inset_bottom, source.y + source.height};
            // **Each drawn cell is a source cell turned, so the grid is mapped through the
            // rotation too.** A clockwise quarter turn carries source (row, column) to drawn
            // (row = column, column = 2 - row), so the drawn cell at (R, C) reads the source cell
            // at (2 - C, R) - and that cell is then sampled through the same permutation, which is
            // what keeps a corner's texels square and a stretched edge stretched along the axis
            // the art is uniform on.
            for (uint32_t row = 0; row < 3; row++)
            {
                for (uint32_t column = 0; column < 3; column++)
                {
                    uint32_t source_row = row;
                    uint32_t source_column = column;
                    switch (paint.rotation)
                    {
                    case rotation_t::quarter:
                        source_row = 2 - column;
                        source_column = row;
                        break;
                    case rotation_t::half:
                        source_row = 2 - row;
                        source_column = 2 - column;
                        break;
                    case rotation_t::three_quarters:
                        source_row = column;
                        source_column = 2 - row;
                        break;
                    case rotation_t::none:
                    default:
                        break;
                    }
                    rectangle_t cell = {columns[column], rows[row], columns[column + 1] - columns[column], rows[row + 1] - rows[row]};
                    rectangle_t cell_source = {source_columns[source_column], source_rows[source_row], source_columns[source_column + 1] - source_columns[source_column],
                                               source_rows[source_row + 1] - source_rows[source_row]};
                    // A cell's kind is the *drawn* grid's: the middle row and column are what
                    // stretch over the box, whichever source cells they read.
                    bool corner = (row != 1) && (column != 1);
                    bool center = (row == 1) && (column == 1);
                    image_fit_t fit = corner ? image_fit_t::stretch : (center ? paint.center_fit : paint.edge_fit);
                    _push_image(sink, cell, cell_source, slot, source_width, source_height, fit == image_fit_t::tile ? image_fit_t::tile : image_fit_t::stretch, pixel_scale, nullptr, tint, flags,
                                paint.rotation);
                }
            }
        }

        // ---- rects ----------------------------------------------------------------------

        static void _set_border(_primitive_t *primitive, const style_t &style, float32_t width, float32_t opacity)
        {
            if (width <= 0.0f)
            {
                return;
            }
            primitive->colors[2] = _pack_color(style.border.color, opacity);
            primitive->extra[0] = width;
        }

        static void _set_shadow(_primitive_t *primitive, const style_t &style, bool shadow, float32_t scale, float32_t opacity)
        {
            if (!shadow)
            {
                return;
            }
            primitive->colors[3] = _pack_color(style.shadow.color, opacity);
            primitive->shadow[0] = _render_length(style.shadow.blur, scale, 0.0f);
            primitive->shadow[1] = style.shadow.offset.x * scale;
            primitive->shadow[2] = style.shadow.offset.y * scale;
            primitive->shadow[3] = _render_length(style.shadow.spread, scale, 0.0f);
        }

        static void _emit_border_ring(_sink_t *sink, rectangle_t rectangle, const float32_t radii[4], float32_t width, const paint_t &paint); // below, with the ribbon

        // A style over a rectangle: shadow, fill and border in one record; an image fill
        // splits it - the shadow under the image records, the border over them. A border whose
        // paint is a gradient is a ring of its own over the record (_emit_border_ring): the
        // record's border is one color, and that is the one thing a gradient is not.
        static void _emit_style_rect(_sink_t *sink, rectangle_t rectangle, const style_t &style)
        {
            float32_t scale = sink->scale;
            float32_t radii[4];
            _corner_radii(style.corner_radius, scale, rectangle, radii);
            bool shadow = style.shadow.color.a > 0.0f;
            float32_t border_width = style.border.kind != paint_kind_t::unset ? _render_length(style.border_width, scale, 0.0f) : 0.0f;
            bool ring = style.border.kind == paint_kind_t::gradient;
            bool border = border_width > 0.0f && (ring || style.border.color.a > 0.0f);
            bool image_fill = style.fill.kind == paint_kind_t::image;
            bool plain_fill = (style.fill.kind == paint_kind_t::solid && style.fill.color.a > 0.0f) || style.fill.kind == paint_kind_t::gradient;
            if (!shadow && !border && !plain_fill && !image_fill)
            {
                return;
            }
            if (!image_fill)
            {
                if (shadow || plain_fill || (border && !ring))
                {
                    _primitive_t *primitive = _push_primitive(sink, _primitive_kind_t::rect, 0);
                    if (!primitive)
                    {
                        return; // abandoned, and said
                    }
                    _set_rectangle(primitive, rectangle);
                    memcpy(primitive->radii, radii, sizeof(radii));
                    if (plain_fill)
                    {
                        primitive->header[0] |= _paint_fill(sink, primitive, style.fill, rectangle) << 8;
                    }
                    _set_border(primitive, style, border && !ring ? border_width : 0.0f, sink->opacity);
                    _set_shadow(primitive, style, shadow, scale, sink->opacity);
                }
                if (border && ring)
                {
                    _emit_border_ring(sink, rectangle, radii, border_width, style.border);
                }
                return;
            }
            // an image fill: the shadow under the image records, the border over them
            if (shadow)
            {
                _primitive_t *primitive = _push_primitive(sink, _primitive_kind_t::rect, 0);
                if (!primitive)
                {
                    return; // abandoned, and said
                }
                _set_rectangle(primitive, rectangle);
                memcpy(primitive->radii, radii, sizeof(radii));
                _set_shadow(primitive, style, true, scale, sink->opacity);
            }
            _emit_image_paint(sink, rectangle, style.fill, radii);
            if (border && ring)
            {
                _emit_border_ring(sink, rectangle, radii, border_width, style.border);
            }
            else if (border)
            {
                _primitive_t *primitive = _push_primitive(sink, _primitive_kind_t::rect, 0);
                if (!primitive)
                {
                    return; // abandoned, and said
                }
                _set_rectangle(primitive, rectangle);
                memcpy(primitive->radii, radii, sizeof(radii));
                _set_border(primitive, style, border_width, sink->opacity);
            }
        }

        // ---- strokes --------------------------------------------------------------------

        struct _stroke_t // one stroke being tessellated
        {
            _sink_t *sink;
            uint32_t color;     // colors[0]
            uint32_t color_end; // colors[1], a gradient's
            uint32_t flags;     // PRIMITIVE_GRADIENT
            float32_t gradient[4];
            float32_t feather;
        };

        static void _push_quad(_stroke_t *stroke, vector2_t p0, vector2_t p1, vector2_t p2, vector2_t p3, uint32_t feathered_edges)
        {
            _primitive_t *primitive = _push_primitive(stroke->sink, _primitive_kind_t::quad, stroke->flags | (feathered_edges << QUAD_EDGE_SHIFT));
            if (!primitive)
            {
                return; // abandoned, and said
            }
            float32_t left = minimum(minimum(p0.x, p1.x), minimum(p2.x, p3.x));
            float32_t top = minimum(minimum(p0.y, p1.y), minimum(p2.y, p3.y));
            float32_t right = maximum(maximum(p0.x, p1.x), maximum(p2.x, p3.x));
            float32_t bottom = maximum(maximum(p0.y, p1.y), maximum(p2.y, p3.y));
            _set_rectangle(primitive, {left, top, right - left, bottom - top});
            primitive->radii[0] = p0.x;
            primitive->radii[1] = p0.y;
            primitive->radii[2] = p1.x;
            primitive->radii[3] = p1.y;
            primitive->uv[0] = p2.x;
            primitive->uv[1] = p2.y;
            primitive->uv[2] = p3.x;
            primitive->uv[3] = p3.y;
            primitive->colors[0] = stroke->color;
            primitive->colors[1] = stroke->color_end;
            memcpy(primitive->gradient, stroke->gradient, sizeof(primitive->gradient));
            primitive->extra[1] = stroke->feather;
        }

        static void _push_triangle(_stroke_t *stroke, vector2_t p0, vector2_t p1, vector2_t p2, uint32_t feathered_edges)
        {
            _push_quad(stroke, p0, p1, p2, p2, feathered_edges); // edge 2 (p2 -> p3) has no length; edge 3 (p3 -> p0) is the third side
        }

        // How many steps an arc of `sweep` radians at `radius` pixels is cut into: each chord within
        // ROUND_TOLERANCE of the circle, and at least one.
        static uint32_t _arc_steps(float32_t radius, float32_t sweep)
        {
            float32_t step = acosf(clamp(1.0f - ROUND_TOLERANCE / radius, -1.0f, 1.0f)) * 2.0f;
            if (step < 0.05f)
            {
                step = 0.05f;
            }
            // Through the pixel boundary: a cap's or a join's sweep is a difference of angles within a turn,
            // so at the finest step a turn is 126 steps (2 pi / 0.05), the most an arc is cut into; a sweep that is no
            // number is one step.
            constexpr uint32_t ARC_STEPS_MAXIMUM = 126;
            return _bounded_count((float64_t)ceilf(fabsf(sweep) / step), 1, ARC_STEPS_MAXIMUM);
        }

        // A fan of triangles from `apex` over the arc of `radius` about `center`, from angle `from` to
        // `to`, feathered on the arc and hard on every spoke. **Its two ends are the points it is
        // handed and not the circle's own**: they are a segment's corners, whose sides the fan's first
        // and last spokes share, and a point recomputed from its angle through cosf and sinf is the
        // same point only to within the last few bits - a side that is two lines, with pixels between
        // them that neither piece covers. The apex is the circle's centre for a cap and for a join the
        // segments are split at, and a join's shared inner corner otherwise: every spoke is then a
        // side shared exactly and every step of the arc the outline, with no hard-edged piece
        // touching the outline anywhere (a chord triangle under a circular segment did, and a pixel
        // centre on its corner came out wholly covered where the outline covers half).
        static void _push_arc(_stroke_t *stroke, vector2_t apex, vector2_t center, float32_t radius, float32_t from, float32_t to, vector2_t first, vector2_t last)
        {
            float32_t sweep = to - from;
            if (sweep == 0.0f || radius <= 0.0f)
            {
                return;
            }
            uint32_t steps = _arc_steps(radius, sweep);
            float32_t delta = sweep / (float32_t)steps;
            vector2_t previous = first;
            for (uint32_t step_index = 1; step_index <= steps; step_index++)
            {
                float32_t angle = from + delta * (float32_t)step_index;
                vector2_t next = step_index == steps ? last : vector2_t{center.x + cosf(angle) * radius, center.y + sinf(angle) * radius};
                _push_triangle(stroke, apex, previous, next, 1u << 1); // edge 1 (previous -> next) is the arc
                previous = next;
            }
        }

        static float32_t _angle_of(vector2_t direction) { return atan2f(direction.y, direction.x); }

        // What meets a polyline at one of its points: its own end, a straight run with no wedge, or a
        // turn - whose two segments either share their inner corner (long enough to reach it) or,
        // too short, overlap there with the join piece based at the vertex itself.
        enum class _stroke_vertex_t : uint32_t
        {
            end = 0,
            straight,
            shared,
            unshared,
            reversal, // the stroke turns back over itself: a round join's half turn, and the flat end of any other
        };

        // The polyline as a quad per segment, the outer wedge at each turn as a bevel, a miter or a
        // fan, and caps at the ends - every side two of those pieces share **made of the same two
        // points, bitwise**. That is what the renderer's watertight edge needs to decide a pixel on
        // the side for exactly one of them (ui.psl, hard_edge), and it holds only by construction
        // (Part B 4: a pinhole on the gpu in a chart's line, specks along the
        // violin's outline). So a corner is computed **once**, at its vertex, and every piece that
        // touches it reads that one value: two expressions for one corner - a quad's `to + normal`,
        // a join's `vertex - a.y * half` - are the same point only while the compiler keeps them so.
        //
        // And a piece that meets a side at a point in its middle shares no side at all: an unshared
        // turn's join is based at the vertex, which is the middle of the segment's end, and a round
        // cap's fan has the end point for its centre - one line for the segment and another for the
        // piece, with the pixel centres between them nobody's. So a segment with such a piece at
        // either end is **split along its spine** into two, each end then a side the piece shares
        // exactly. At an end that needs no split the spine runs to a corner, which keeps that end's
        // side whole in one of the two.
        static void _tessellate_stroke(_stroke_t *stroke, const vector2_t *points, uint32_t count, float32_t width, shapes::cap_t cap, shapes::join_t join, float32_t miter_limit, bool closed)
        {
            float32_t half = width * 0.5f;
            if (count == 1)
            {
                if (cap == shapes::cap_t::round)
                {
                    vector2_t start = {points[0].x + half, points[0].y};
                    _push_arc(stroke, points[0], points[0], half, 0.0f, TAU, start, start);
                }
                else if (cap == shapes::cap_t::square)
                {
                    _push_quad(stroke, {points[0].x - half, points[0].y - half}, {points[0].x + half, points[0].y - half}, {points[0].x + half, points[0].y + half}, {points[0].x - half, points[0].y + half}, QUAD_ALL_EDGES);
                }
                return;
            }
            uint32_t segment_count = closed ? count : count - 1;
            allocator_t *scratch = allocator_temporary();
            vector2_t *directions = allocate_array<vector2_t>(scratch, segment_count);
            float32_t *lengths = allocate_array<float32_t>(scratch, segment_count);
            _stroke_vertex_t *kinds = allocate_array<_stroke_vertex_t>(scratch, count);
            float32_t *outer_sides = allocate_array<float32_t>(scratch, count); // +1: the wedge is on the left, +normal; -1 on the right
            vector2_t *arriving_left = allocate_array<vector2_t>(scratch, count);
            vector2_t *arriving_right = allocate_array<vector2_t>(scratch, count);
            vector2_t *leaving_left = allocate_array<vector2_t>(scratch, count);
            vector2_t *leaving_right = allocate_array<vector2_t>(scratch, count);
            if (!directions || !lengths || !kinds || !outer_sides || !arriving_left || !arriving_right || !leaving_left || !leaving_right)
            {
                _abandon(stroke->sink->builder, "a stroke's corners"); // every room of the stroke before its first record
                return;
            }
            for (uint32_t segment_index = 0; segment_index < segment_count; segment_index++)
            {
                vector2_t from = points[segment_index];
                vector2_t to = points[(segment_index + 1) % count];
                // In float64, where the difference of two finite float32 points and its square are
                // always finite: in float32 a segment whose ends are 1e19 apart overflows to no length.
                float64_t delta_x = (float64_t)to.x - (float64_t)from.x;
                float64_t delta_y = (float64_t)to.y - (float64_t)from.y;
                float64_t length = sqrt(delta_x * delta_x + delta_y * delta_y);
                // Every segment has a direction - the precondition the callers keep, add_stroke by
                // dropping a repeated point and splitting the line at a non-finite one. A segment with
                // none reads as a reversal at both its ends, which folds the next one's corners into
                // the vertex: a wedge drawn where a segment's whole width belongs.
                PYCO_ASSERT(length > 0.0 && isfinite(length));
                lengths[segment_index] = (float32_t)length;
                directions[segment_index] = {(float32_t)(delta_x / length), (float32_t)(delta_y / length)};
            }
            // Per vertex: what meets there, and the corners - the arriving segment's end and the
            // leaving one's start, each a left (+normal) and a right (-normal) one. A straight run's
            // two segments share all of them; a shared turn's share the inner one.
            for (uint32_t vertex_index = 0; vertex_index < count; vertex_index++)
            {
                vector2_t point = points[vertex_index];
                outer_sides[vertex_index] = 1.0f;
                bool interior = closed || (vertex_index > 0 && vertex_index + 1 < count);
                if (!interior)
                {
                    // the stroke's own end: a square cap moves the end out by half the width
                    kinds[vertex_index] = _stroke_vertex_t::end;
                    bool first = vertex_index == 0;
                    vector2_t direction = first ? directions[0] : directions[segment_count - 1];
                    vector2_t normal = {-direction.y * half, direction.x * half};
                    if (cap == shapes::cap_t::square)
                    {
                        float32_t outward = first ? -half : half;
                        point = {point.x + direction.x * outward, point.y + direction.y * outward};
                    }
                    vector2_t left = {point.x + normal.x, point.y + normal.y};
                    vector2_t right = {point.x - normal.x, point.y - normal.y};
                    leaving_left[vertex_index] = left;
                    leaving_right[vertex_index] = right;
                    arriving_left[vertex_index] = left;
                    arriving_right[vertex_index] = right;
                    continue;
                }
                uint32_t incoming = (vertex_index + segment_count - 1) % segment_count;
                uint32_t outgoing = vertex_index % segment_count;
                vector2_t a = directions[incoming];
                vector2_t b = directions[outgoing];
                vector2_t normal_a = {-a.y * half, a.x * half};
                vector2_t normal_b = {-b.y * half, b.x * half};
                arriving_left[vertex_index] = {point.x + normal_a.x, point.y + normal_a.y};
                arriving_right[vertex_index] = {point.x - normal_a.x, point.y - normal_a.y};
                float32_t cross = a.x * b.y - a.y * b.x;
                if (fabsf(cross) < 1.0e-6f && a.x * b.x + a.y * b.y > 0.0f)
                {
                    // straight through: no wedge, and the two segments meet edge to edge - on the
                    // arriving one's corners, both of them, or the side they share is two lines
                    kinds[vertex_index] = _stroke_vertex_t::straight;
                    leaving_left[vertex_index] = arriving_left[vertex_index];
                    leaving_right[vertex_index] = arriving_right[vertex_index];
                    continue;
                }
                if (fabsf(cross) < 1.0e-6f)
                {
                    // A reversal - a decimated line's every spike: the stroke turns back over itself,
                    // and the leaving segment's left is the arriving one's right. A round join's wedge
                    // is the whole half turn in front of the vertex, on a side nothing chooses but this;
                    // a miter at a half turn is past every limit and its bevel has no area, so under
                    // any other join the two segments simply end there, flat - which makes their ends
                    // the outline, feathered, as SVG's fallback from miter to bevel ends one too.
                    kinds[vertex_index] = _stroke_vertex_t::reversal;
                    leaving_left[vertex_index] = arriving_right[vertex_index];
                    leaving_right[vertex_index] = arriving_left[vertex_index];
                    continue;
                }
                leaving_left[vertex_index] = {point.x + normal_b.x, point.y + normal_b.y};
                leaving_right[vertex_index] = {point.x - normal_b.x, point.y - normal_b.y};
                float32_t outer = cross > 0.0f ? -1.0f : 1.0f; // the wedge is opposite the turn: cross > 0 turns toward +normal, the arrays' left, so the wedge is on their right
                outer_sides[vertex_index] = outer;
                kinds[vertex_index] = _stroke_vertex_t::unshared;
                // the inner corner both segments share, when the miter is sane and both segments are
                // long enough to reach it; else each keeps its own and they overlap underneath the join
                vector2_t unit_a = {-a.y, a.x};
                vector2_t unit_b = {-b.y, b.x};
                float32_t denominator = 1.0f + (unit_a.x * unit_b.x + unit_a.y * unit_b.y);
                if (denominator < 0.01f)
                {
                    continue; // a hairpin: the inner corner is nowhere useful
                }
                vector2_t miter_vector = {(unit_a.x + unit_b.x) * half / denominator, (unit_a.y + unit_b.y) * half / denominator};
                float32_t miter_length = sqrtf(miter_vector.x * miter_vector.x + miter_vector.y * miter_vector.y);
                if (miter_length > lengths[incoming] * 0.5f || miter_length > lengths[outgoing] * 0.5f)
                {
                    continue; // shorter segments than the corner reaches into
                }
                kinds[vertex_index] = _stroke_vertex_t::shared;
                vector2_t inner = {point.x - miter_vector.x * outer, point.y - miter_vector.y * outer};
                if (outer > 0.0f)
                {
                    arriving_right[vertex_index] = inner; // the wedge is on the left: the inner corner is on the right
                    leaving_right[vertex_index] = inner;
                }
                else
                {
                    arriving_left[vertex_index] = inner;
                    leaving_left[vertex_index] = inner;
                }
            }
            // Whether a piece meets the segments at the vertex itself, which is the middle of their ends.
            bool round_cap = cap == shapes::cap_t::round;
            // the segments
            for (uint32_t segment_index = 0; segment_index < segment_count; segment_index++)
            {
                uint32_t from_index = segment_index;
                uint32_t to_index = (segment_index + 1) % count;
                vector2_t start_left = leaving_left[from_index];
                vector2_t start_right = leaving_right[from_index];
                vector2_t end_left = arriving_left[to_index];
                vector2_t end_right = arriving_right[to_index];
                bool start_end = kinds[from_index] == _stroke_vertex_t::end;
                bool end_end = kinds[to_index] == _stroke_vertex_t::end;
                bool round_join = join == shapes::join_t::round;
                bool start_reversal = kinds[from_index] == _stroke_vertex_t::reversal;
                bool end_reversal = kinds[to_index] == _stroke_vertex_t::reversal;
                bool split_start = kinds[from_index] == _stroke_vertex_t::unshared || (start_end && round_cap) || (start_reversal && round_join);
                bool split_end = kinds[to_index] == _stroke_vertex_t::unshared || (end_end && round_cap) || (end_reversal && round_join);
                // a stroke's own end is its outline and feathers under a butt or a square cap, as does
                // a reversal's flat end; every other end is a side a join or a round cap shares, and is hard
                uint32_t start_outline = (start_end && !round_cap) || (start_reversal && !round_join) ? 1u << 3 : 0u;
                uint32_t end_outline = (end_end && !round_cap) || (end_reversal && !round_join) ? 1u << 1 : 0u;
                if (!split_start && !split_end)
                {
                    _push_quad(stroke, start_left, end_left, end_right, start_right, (1u << 0) | (1u << 2) | start_outline | end_outline);
                    continue;
                }
                // Two pieces along the spine. At an end that is not split the spine runs to the left
                // corner, so the left piece is a triangle there and the right one keeps that end whole.
                vector2_t spine_start = split_start ? points[from_index] : start_left;
                vector2_t spine_end = split_end ? points[to_index] : end_left;
                _push_quad(stroke, start_left, end_left, spine_end, spine_start, 1u << 0);
                _push_quad(stroke, spine_start, spine_end, end_right, start_right, (1u << 2) | (split_end ? 0u : end_outline) | (split_start ? 0u : start_outline));
            }
            // the joins, each from the corners its two segments already have
            for (uint32_t vertex_index = 0; vertex_index < count; vertex_index++)
            {
                _stroke_vertex_t kind = kinds[vertex_index];
                bool reversal = kind == _stroke_vertex_t::reversal;
                if (kind != _stroke_vertex_t::shared && kind != _stroke_vertex_t::unshared && !(reversal && join == shapes::join_t::round))
                {
                    continue;
                }
                uint32_t incoming = (vertex_index + segment_count - 1) % segment_count;
                uint32_t outgoing = vertex_index % segment_count;
                vector2_t a = directions[incoming];
                vector2_t b = directions[outgoing];
                float32_t outer = outer_sides[vertex_index];
                vector2_t vertex = points[vertex_index];
                vector2_t outer_a = outer > 0.0f ? arriving_left[vertex_index] : arriving_right[vertex_index];
                vector2_t outer_b = outer > 0.0f ? leaving_left[vertex_index] : leaving_right[vertex_index];
                // The join piece reaches from the inner corner the two segments share to the two outer
                // points, so the three tile the stroke exactly; when the corner is not shared the piece
                // is based at the vertex, where both segments are split.
                bool shared = kind == _stroke_vertex_t::shared;
                vector2_t base = shared ? (outer > 0.0f ? arriving_right[vertex_index] : arriving_left[vertex_index]) : vertex;
                if (join == shapes::join_t::round)
                {
                    float32_t from = _angle_of({outer_a.x - vertex.x, outer_a.y - vertex.y});
                    float32_t to = _angle_of({outer_b.x - vertex.x, outer_b.y - vertex.y});
                    float32_t sweep = to - from;
                    while (sweep > PI)
                    {
                        sweep -= TAU;
                    }
                    while (sweep < -PI)
                    {
                        sweep += TAU;
                    }
                    if (reversal)
                    {
                        sweep = -PI * outer; // the half turn goes round the front, which an angle of pi cannot say
                    }
                    _push_arc(stroke, base, vertex, half, from, from + sweep, outer_a, outer_b);
                    continue;
                }
                bool mitered = false;
                if (join == shapes::join_t::miter)
                {
                    float32_t cosine = a.x * b.x + a.y * b.y;                                 // of the turn
                    float32_t half_angle_sine = sqrtf(maximum(0.0f, (1.0f + cosine) * 0.5f)); // sin of half the interior angle
                    float32_t limit = miter_limit > 0.0f ? miter_limit : shapes::_MITER_LIMIT_DEFAULT;
                    if (half_angle_sine > 1.0e-6f && 1.0f / half_angle_sine <= limit)
                    {
                        vector2_t normal_a = {-a.y, a.x};
                        vector2_t normal_b = {-b.y, b.x};
                        float32_t denominator = 1.0f + (normal_a.x * normal_b.x + normal_a.y * normal_b.y);
                        if (denominator > 1.0e-6f)
                        {
                            vector2_t tip = {vertex.x + (normal_a.x + normal_b.x) * half * outer / denominator, vertex.y + (normal_a.y + normal_b.y) * half * outer / denominator};
                            _push_quad(stroke, base, outer_a, tip, outer_b, (1u << 1) | (1u << 2)); // the two outer edges feather
                            mitered = true;
                        }
                    }
                }
                if (!mitered)
                {
                    _push_triangle(stroke, base, outer_a, outer_b, 1u << 1); // the bevel edge feathers
                }
            }
            // round caps, from the very corners the end segments have
            if (!closed && round_cap)
            {
                vector2_t start_direction = directions[0];
                vector2_t end_direction = directions[segment_count - 1];
                float32_t start_angle = _angle_of({-start_direction.y, start_direction.x});
                _push_arc(stroke, points[0], points[0], half, start_angle, start_angle + PI, leaving_left[0], leaving_right[0]);
                float32_t end_angle = _angle_of({end_direction.y, -end_direction.x});
                _push_arc(stroke, points[count - 1], points[count - 1], half, end_angle, end_angle + PI, arriving_right[count - 1], arriving_left[count - 1]);
            }
        }

        // ---- recording ------------------------------------------------------------------

        void _render_init(_builder_t *builder)
        {
            list_init(&builder->locals, &builder->allocator, 8);
            builder->overlay_local = 0;
            list_init(&builder->local_primitives, &builder->allocator, 16);
            list_init(&builder->local_next, &builder->allocator, 16);
            list_init(&builder->local_clips, &builder->allocator, 4);
            list_init(&builder->local_transforms, &builder->allocator, 4);
            list_init(&builder->images, &builder->allocator, 4);
            list_init(&builder->local_gradients, &builder->allocator, 4);
            list_init(&builder->local_masks, &builder->allocator, 4);
            list_init(&builder->local_decorations, &builder->allocator, 4);
            builder->local_gradient_last = 0;
            list_init(&builder->primitives, &builder->allocator);
            list_init(&builder->clips, &builder->allocator);
            list_init(&builder->transforms, &builder->allocator);
            list_init(&builder->gradients, &builder->allocator, 4);
            builder->gradient_last = 0;
            // Index 0 of each, into room asked first: refused, the frame begins abandoned.
            if (!list_reserve(&builder->locals, 1) || !list_reserve(&builder->local_primitives, 1) || !list_reserve(&builder->local_next, 1) || !list_reserve(&builder->local_clips, 1) ||
                !list_reserve(&builder->local_transforms, 1) || !list_reserve(&builder->local_gradients, 1) || !list_reserve(&builder->local_masks, 1) || !list_reserve(&builder->local_decorations, 1) ||
                !list_reserve(&builder->gradients, 1))
            {
                _abandon(builder, builder->part ? "a part's first drawing records" : "a frame's first drawing records");
                return;
            }
            list_push_reserved(&builder->locals); // index 0 = none
            list_push_reserved(&builder->local_primitives);
            list_push_reserved(&builder->local_next) = 0u;
            list_push_reserved(&builder->local_clips);
            list_push_reserved(&builder->local_transforms);
            list_push_reserved(&builder->local_gradients);   // [0]: an empty header, what a zeroed record names
            list_push_reserved(&builder->local_masks);       // [0] unused
            list_push_reserved(&builder->local_decorations); // [0] unused
            list_push_reserved(&builder->gradients);
        }

        static _builder_t *_buffer_builder(render_buffer_t buffer, const char *function, _local_t **out_local)
        {
            _builder_t *builder = _builder(buffer.builder);
            if (builder && buffer.local == 0 && (builder->placing || builder->abandoned))
            {
                return nullptr; // the buffer of a declaration a `placed` call or an abandoned frame refused: said once, and drawing into it draws nothing
            }
            if (!builder || buffer.local == 0 || buffer.local >= builder->locals.length)
            {
                set_error("ui: %s: invalid render buffer (its builder has ended, or it was never made by element_render / overlay_render)", function);
                return nullptr;
            }
            *out_local = &builder->locals.data[buffer.local];
            return builder;
        }

        static float32_t _element_opacity(const _builder_t *builder, uint32_t element)
        {
            if (!element)
            {
                return 1.0f;
            }
            const _element_t *record = &builder->elements.data[element];
            const scope_t *scope = &builder->scopes.data[record->scope];
            float32_t opacity = scope->opacity.set ? scope->opacity.value : 1.0f;
            if (record->box)
            {
                const style_t *style = &builder->boxes.data[record->box].style;
                if (style->opacity.set)
                {
                    opacity *= style->opacity.value;
                }
            }
            return clamp(opacity, 0.0f, 1.0f);
        }

        static _sink_t _local_sink(_builder_t *builder, uint32_t local_index)
        {
            const _local_t *local = &builder->locals.data[local_index];
            _sink_t sink = {};
            sink.builder = builder;
            sink.local = local_index;
            sink.clip = local->clip;
            sink.transform = local->transform;
            sink.opacity = _element_opacity(builder, local->element);
            sink.scale = local->scale; // the element's: what its records are in
            return sink;
        }

        render_buffer_t element_render(builder_t handle, element_t element)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                set_error("ui: element_render: invalid builder");
                return {};
            }
            if (builder->abandoned || (element.index == 0 && builder->placing))
            {
                // What a declaration refused inside a `placed` call hands back is none, and a
                // component goes on with it - a box and then its buffer, as an icon is drawn: the
                // refusal was said once, and none flows on with nothing more said.
                return {handle, 0};
            }
            if (element.index == 0 || element.index >= builder->elements.length)
            {
                set_error("ui: element_render: element %u is not in this builder", element.index);
                return {};
            }
            _element_t *record = &builder->elements.data[element.index];
            if (!record->render_local)
            {
                _local_t *local = list_push_zeroed(&builder->locals);
                if (!local)
                {
                    _abandon(builder, "an element's drawing");
                    return {handle, 0};
                }
                local->element = element.index;
                local->scale = record->scale; // its points are the element's own, a zoom's among them
                record->render_local = builder->locals.length - 1;
            }
            return {handle, record->render_local};
        }

        render_buffer_t overlay_render(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                set_error("ui: overlay_render: invalid builder");
                return {};
            }
            if (builder->abandoned)
            {
                return {handle, 0}; // draws nothing, quietly
            }
            if (!builder->overlay_local)
            {
                _local_t *local = list_push_zeroed(&builder->locals);
                if (!local)
                {
                    _abandon(builder, "the overlay's drawing");
                    return {handle, 0};
                }
                local->element = OVERLAY_ELEMENT;
                local->scale = builder->scale; // window pixels: the context's, wherever it is asked
                builder->overlay_local = builder->locals.length - 1;
            }
            return {handle, builder->overlay_local};
        }

        static rectangle_t _scaled(rectangle_t rectangle, float32_t scale)
        {
            return {rectangle.x * scale, rectangle.y * scale, rectangle.width * scale, rectangle.height * scale};
        }

        void add_rect(render_buffer_t buffer, rectangle_t rectangle, const style_t &style)
        {
            _local_t *local = nullptr;
            _builder_t *builder = _buffer_builder(buffer, "add_rect", &local);
            if (!builder)
            {
                return;
            }
            _sink_t sink = _local_sink(builder, buffer.local);
            _emit_style_rect(&sink, _scaled(rectangle, local->scale), style);
        }

        // The tessellation half of add_stroke, over points already in pixels: the sink is the
        // caller's, so the core can stroke an outline of its own (a floating root's arrow) with
        // the same code an element's add_stroke uses.
        static void _stroke_pixels(_sink_t *sink, const vector2_t *pixels, uint32_t pixel_count, rectangle_t bounds, const stroke_t &stroke, float32_t width, bool closed, float32_t feather)
        {
            _stroke_t record = {};
            record.sink = sink;
            record.feather = feather;
            _primitive_t scratch = {};
            record.flags = _paint_fill(sink, &scratch, stroke.paint, bounds);
            record.color = scratch.colors[0];
            record.color_end = scratch.colors[1];
            memcpy(record.gradient, scratch.gradient, sizeof(record.gradient));
            _tessellate_stroke(&record, pixels, pixel_count, width, stroke.cap, stroke.join, stroke.miter_limit, closed);
        }

        void add_stroke(render_buffer_t buffer, const vector2_t *points, uint32_t count, const stroke_t &stroke)
        {
            _local_t *local = nullptr;
            _builder_t *builder = _buffer_builder(buffer, "add_stroke", &local);
            if (!builder || !points || count == 0 || stroke.paint.kind == paint_kind_t::unset)
            {
                return;
            }
            float32_t scale = local->scale;
            // The paint is laid over the whole stroke's bounds, every run of it - so a gradient goes on
            // across a gap rather than starting again after it.
            float32_t left = 1.0e30f;
            float32_t top = 1.0e30f;
            float32_t right = -1.0e30f;
            float32_t bottom = -1.0e30f;
            uint32_t first_gap = count;
            for (uint32_t point_index = 0; point_index < count; point_index++)
            {
                vector2_t point = {points[point_index].x * scale, points[point_index].y * scale};
                if (!isfinite(point.x) || !isfinite(point.y))
                {
                    first_gap = first_gap < count ? first_gap : point_index;
                    continue;
                }
                left = minimum(left, point.x);
                top = minimum(top, point.y);
                right = maximum(right, point.x);
                bottom = maximum(bottom, point.y);
            }
            if (left > right)
            {
                return; // no finite point at all
            }
            _sink_t sink = _local_sink(builder, buffer.local);
            float32_t feather = QUAD_FEATHER;
            if (local->transform)
            {
                feather = QUAD_FEATHER / _affine_magnitude(_affine_of(builder->local_transforms.data[local->transform].transform)); // one pixel on screen, in the transform's units
            }
            rectangle_t bounds = {left, top, right - left, bottom - top};
            float32_t width = _render_length(stroke.width, scale, scale);
            // In pixels, a run at a time. A non-finite point is a **gap** - the line is stroked as the
            // runs between them, each with its own caps, as add_ribbon takes a non-finite pair - and a
            // point within a millionth of a pixel of the one before it is dropped. Those two are what
            // give every segment the tessellator is handed a direction: a NaN has none, and a NaN once
            // read as a zero direction and turned the segments either side of it into reversals. A
            // closed line with a gap is open there, so it is walked from just after its first gap and
            // its closing segment is the middle of a run like any other.
            bool gapped = first_gap < count;
            bool closed = stroke.closed && !gapped;
            uint32_t start = gapped && stroke.closed ? first_gap + 1 : 0;
            vector2_t *pixels = allocate_array<vector2_t>(allocator_temporary(), count);
            if (!pixels)
            {
                _abandon(builder, "a stroke's points");
                return;
            }
            uint32_t pixel_count = 0;
            for (uint32_t step = 0; step <= count; step++)
            {
                bool finite = false;
                vector2_t point = {};
                if (step < count)
                {
                    const vector2_t &source = points[(start + step) % count];
                    point = {source.x * scale, source.y * scale};
                    finite = isfinite(point.x) && isfinite(point.y);
                }
                if (finite)
                {
                    if (pixel_count && fabsf(point.x - pixels[pixel_count - 1].x) < 1.0e-6f && fabsf(point.y - pixels[pixel_count - 1].y) < 1.0e-6f)
                    {
                        continue;
                    }
                    pixels[pixel_count++] = point;
                    continue;
                }
                // a gap, or the end: what has been gathered is one run
                if (closed && pixel_count > 1 && fabsf(pixels[0].x - pixels[pixel_count - 1].x) < 1.0e-6f && fabsf(pixels[0].y - pixels[pixel_count - 1].y) < 1.0e-6f)
                {
                    pixel_count--; // a closed path that repeats its first point
                }
                if (pixel_count)
                {
                    _stroke_pixels(&sink, pixels, pixel_count, bounds, stroke, width, closed && pixel_count > 2, feather);
                }
                pixel_count = 0;
            }
        }

        // ---- convex polygons and meshes ---------------------------------------------------
        // The door onto the quad records every stroke join is already made of. A quad carries
        // four free corners (_push_quad above), so a triangle is one with p3 == p2 and a convex
        // polygon is a fan of them - nothing here is a new primitive kind, and both backends draw
        // them through the paths the stroker has always used.

        constexpr uint32_t QUAD_EDGE_0 = 1u << 0; // p0 -> p1
        constexpr uint32_t QUAD_EDGE_1 = 1u << 1; // p1 -> p2
        constexpr uint32_t QUAD_EDGE_2 = 1u << 2; // p2 -> p3
        constexpr uint32_t QUAD_EDGE_3 = 1u << 3; // p3 -> p0 (edge 2 has no length in a triangle)

        // The fan's shared record: paint, clip, transform and feather are one decision for the
        // whole polygon, as they are for one stroke.
        static _stroke_t _fan_record(_sink_t *sink, const paint_t &paint, rectangle_t bounds, float32_t feather)
        {
            _stroke_t record = {};
            record.sink = sink;
            record.feather = feather;
            _primitive_t scratch = {};
            record.flags = _paint_fill(sink, &scratch, paint, bounds);
            record.color = scratch.colors[0];
            record.color_end = scratch.colors[1];
            memcpy(record.gradient, scratch.gradient, sizeof(record.gradient));
            return record;
        }

        // Points into pixels, consecutive duplicates dropped, with the bounds the paint is
        // resolved against - the same first step add_stroke takes, and for the same reasons.
        static uint32_t _fan_pixels(float32_t scale, const vector2_t *points, uint32_t count, vector2_t *out, rectangle_t *bounds)
        {
            float32_t left = 1.0e30f;
            float32_t top = 1.0e30f;
            float32_t right = -1.0e30f;
            float32_t bottom = -1.0e30f;
            uint32_t written = 0;
            for (uint32_t point_index = 0; point_index < count; point_index++)
            {
                vector2_t point = {points[point_index].x * scale, points[point_index].y * scale};
                if (written && fabsf(point.x - out[written - 1].x) < 1.0e-6f && fabsf(point.y - out[written - 1].y) < 1.0e-6f)
                {
                    continue;
                }
                out[written++] = point;
                left = minimum(left, point.x);
                top = minimum(top, point.y);
                right = maximum(right, point.x);
                bottom = maximum(bottom, point.y);
            }
            // a closed polygon that repeats its first point: the fan would end in a zero-area triangle
            if (written > 1 && fabsf(out[0].x - out[written - 1].x) < 1.0e-6f && fabsf(out[0].y - out[written - 1].y) < 1.0e-6f)
            {
                written--;
            }
            *bounds = {left, top, right - left, bottom - top};
            return written;
        }

        // One pixel on screen, in whatever units the buffer's transform is in.
        static float32_t _buffer_feather(const _builder_t *builder, const _local_t *local)
        {
            if (local->transform)
            {
                return QUAD_FEATHER / _affine_magnitude(_affine_of(builder->local_transforms.data[local->transform].transform));
            }
            return QUAD_FEATHER;
        }

        void add_convex(render_buffer_t buffer, const vector2_t *points, uint32_t count, const paint_t &paint)
        {
            _local_t *local = nullptr;
            _builder_t *builder = _buffer_builder(buffer, "add_convex", &local);
            if (!builder || !points || paint.kind == paint_kind_t::unset)
            {
                return;
            }
            if (count < 3)
            {
                _diagnose(builder, diagnostic_kind_t::degenerate_polygon, local->element, "add_convex: %u points; a polygon needs at least 3", count);
                return;
            }
            vector2_t *pixels = allocate_array<vector2_t>(allocator_temporary(), count);
            if (!pixels)
            {
                _abandon(builder, "a polygon's points");
                return;
            }
            rectangle_t bounds = {};
            uint32_t pixel_count = _fan_pixels(local->scale, points, count, pixels, &bounds);
            if (pixel_count < 3)
            {
                return; // every point coincident: nothing to fill, and not worth a diagnostic - a degenerate slice is ordinary data
            }
            _sink_t sink = _local_sink(builder, buffer.local);
            _stroke_t record = _fan_record(&sink, paint, bounds, _buffer_feather(builder, local));
            // Only the polygon's own boundary is feathered. For the fan triangle (p0, p[i], p[i+1]):
            // p0 -> p[i] is the boundary only for the first triangle, p[i] -> p[i+1] always is, and
            // p[i+1] -> p0 only for the last. Feathering the interior ones leaves bright hairlines
            // radiating from p0 wherever the fill is not opaque.
            for (uint32_t point_index = 1; point_index + 1 < pixel_count; point_index++)
            {
                uint32_t edges = QUAD_EDGE_1;
                if (point_index == 1)
                {
                    edges |= QUAD_EDGE_0;
                }
                if (point_index + 2 == pixel_count)
                {
                    edges |= QUAD_EDGE_3;
                }
                _push_triangle(&record, pixels[0], pixels[point_index], pixels[point_index + 1], edges);
            }
        }

        // ---- a ribbon: the band between two polylines ---------------------------------------
        // One quad record a piece, the pieces being the quads between neighbouring pairs of
        // samples, with the outline feathered and every side two pieces share left hard. Four
        // rules make "shared" exact rather than approximate, and each is in the public comment:
        // a gap (a non-finite pair) and the ribbon's two ends are outline; a crossing splits a
        // piece into two triangles at the crossing; a flat piece - a stepped area's jump - draws
        // nothing and its neighbours are cut where their sides stop overlapping; and a closed
        // ring shares its first and last sides.

        constexpr float32_t RIBBON_FLAT = 1.0e-3f; // pixels: four points this close to one line are a piece of no area
        constexpr float32_t RIBBON_CUT = 1.0e-4f;  // of a side: cuts closer than this are one cut

        static bool _ribbon_finite(vector2_t point)
        {
            return isfinite(point.x) && isfinite(point.y);
        }

        static float32_t _ribbon_cross(vector2_t origin, vector2_t a, vector2_t b)
        {
            return (a.x - origin.x) * (b.y - origin.y) - (a.y - origin.y) * (b.x - origin.x);
        }

        static vector2_t _ribbon_lerp(vector2_t from, vector2_t to, float32_t at)
        {
            return {from.x + (to.x - from.x) * at, from.y + (to.y - from.y) * at};
        }

        // Whether four points lie on one line, measured against the longest segment between any
        // two of them - so a piece whose top or bottom merely has no length is not mistaken for a
        // piece of no area.
        static bool _ribbon_flat(const vector2_t corners[4])
        {
            float32_t longest = 0.0f;
            uint32_t from = 0;
            uint32_t to = 0;
            for (uint32_t first = 0; first < 4; first++)
            {
                for (uint32_t second = first + 1; second < 4; second++)
                {
                    float32_t dx = corners[second].x - corners[first].x;
                    float32_t dy = corners[second].y - corners[first].y;
                    float32_t length = dx * dx + dy * dy;
                    if (length > longest)
                    {
                        longest = length;
                        from = first;
                        to = second;
                    }
                }
            }
            if (longest < RIBBON_FLAT * RIBBON_FLAT)
            {
                return true;
            }
            float32_t length = sqrtf(longest);
            for (uint32_t corner = 0; corner < 4; corner++)
            {
                if (fabsf(_ribbon_cross(corners[from], corners[to], corners[corner])) / length > RIBBON_FLAT)
                {
                    return false;
                }
            }
            return true;
        }

        enum class _ribbon_piece_t : uint32_t
        {
            gap = 0, // a non-finite corner: not drawn, and nothing is shared across it
            flat,    // no area: not drawn, and its neighbours meet across it
            solid,
        };

        struct _ribbon_t
        {
            const vector2_t *top;    // `first`, in pixels
            const vector2_t *bottom; // `second`, in pixels
            uint32_t count;          // pairs; pieces are count - 1
            bool closed;
        };

        static void _ribbon_corners(const _ribbon_t &ribbon, uint32_t piece, vector2_t corners[4])
        {
            corners[0] = ribbon.top[piece];
            corners[1] = ribbon.top[piece + 1];
            corners[2] = ribbon.bottom[piece + 1];
            corners[3] = ribbon.bottom[piece];
        }

        static _ribbon_piece_t _ribbon_piece(const _ribbon_t &ribbon, uint32_t piece)
        {
            vector2_t corners[4];
            _ribbon_corners(ribbon, piece, corners);
            for (uint32_t corner = 0; corner < 4; corner++)
            {
                if (!_ribbon_finite(corners[corner]))
                {
                    return _ribbon_piece_t::gap;
                }
            }
            return _ribbon_flat(corners) ? _ribbon_piece_t::flat : _ribbon_piece_t::solid;
        }

        // The nearest solid piece in `step`'s direction, across any flat ones - or -1 at a gap, at
        // an open ribbon's end, or all the way round a closed one. `skipped` says whether a flat
        // piece was crossed on the way, which is what makes the two sides only partly shared.
        static int32_t _ribbon_neighbour(const _ribbon_t &ribbon, uint32_t piece, int32_t step, bool *skipped)
        {
            int32_t pieces = (int32_t)ribbon.count - 1;
            int32_t at = (int32_t)piece;
            *skipped = false;
            for (int32_t walked = 0; walked < pieces; walked++)
            {
                at += step;
                if (at < 0 || at >= pieces)
                {
                    if (!ribbon.closed)
                    {
                        return -1;
                    }
                    at = (at + pieces) % pieces;
                }
                if (at == (int32_t)piece)
                {
                    return -1;
                }
                _ribbon_piece_t kind = _ribbon_piece(ribbon, (uint32_t)at);
                if (kind == _ribbon_piece_t::gap)
                {
                    return -1;
                }
                if (kind == _ribbon_piece_t::solid)
                {
                    return at;
                }
                *skipped = true;
            }
            return -1;
        }

        // How much of a side is shared, as a span along it from its `first` end (0) to its
        // `second` end (1). All of it, none of it, or - across a flat piece - the part the
        // neighbour's facing side overlaps, both lying on the flat piece's one line.
        struct _ribbon_side_t
        {
            bool shared;
            float32_t from, to;
        };

        static _ribbon_side_t _ribbon_overlap(vector2_t side_first, vector2_t side_second, vector2_t other_first, vector2_t other_second)
        {
            float32_t dx = side_second.x - side_first.x;
            float32_t dy = side_second.y - side_first.y;
            float32_t length = dx * dx + dy * dy;
            if (!(length > 0.0f))
            {
                return {true, 0.0f, 1.0f}; // a side of no length has nothing to feather
            }
            // Shared only where the far side lies on this side's own line. A run of flat pieces
            // can pass through a point where the two polylines meet and go on along another line -
            // a step band that pinches shut and opens again further along - and a projection alone
            // would call part of this side shared with a side that is nowhere near it.
            float32_t reach = sqrtf(length);
            if (fabsf(_ribbon_cross(side_first, side_second, other_first)) / reach > RIBBON_FLAT ||
                fabsf(_ribbon_cross(side_first, side_second, other_second)) / reach > RIBBON_FLAT)
            {
                return {false, 0.0f, 0.0f};
            }
            float32_t at_first = ((other_first.x - side_first.x) * dx + (other_first.y - side_first.y) * dy) / length;
            float32_t at_second = ((other_second.x - side_first.x) * dx + (other_second.y - side_first.y) * dy) / length;
            float32_t from = clamp(minimum(at_first, at_second), 0.0f, 1.0f);
            float32_t to = clamp(maximum(at_first, at_second), 0.0f, 1.0f);
            return to - from > RIBBON_CUT ? _ribbon_side_t{true, from, to} : _ribbon_side_t{false, 0.0f, 0.0f};
        }

        static bool _ribbon_hard(const _ribbon_side_t &side, float32_t at)
        {
            return side.shared && at >= side.from - RIBBON_CUT && at <= side.to + RIBBON_CUT;
        }

        // One quad record, or a triangle where an edge has no length: moved round so the empty
        // edge is edge 2, which is the shape every triangle record already has.
        static void _ribbon_quad(_stroke_t *record, const vector2_t corners[4], uint32_t edges)
        {
            uint32_t empty = 4;
            uint32_t empties = 0;
            for (uint32_t edge = 0; edge < 4; edge++)
            {
                vector2_t from = corners[edge];
                vector2_t to = corners[(edge + 1) % 4];
                if (fabsf(to.x - from.x) < RIBBON_FLAT && fabsf(to.y - from.y) < RIBBON_FLAT)
                {
                    empty = edge;
                    empties++;
                }
            }
            if (empties == 0)
            {
                _push_quad(record, corners[0], corners[1], corners[2], corners[3], edges);
                return;
            }
            if (empties > 1)
            {
                return; // a line or a point: no area to fill
            }
            uint32_t turn = (empty + 2) % 4; // corner i of the turned quad is corner (i + turn) of this one
            vector2_t turned[4];
            uint32_t turned_edges = 0;
            for (uint32_t corner = 0; corner < 4; corner++)
            {
                turned[corner] = corners[(corner + turn) % 4];
                if (edges & (1u << ((corner + turn) % 4)))
                {
                    turned_edges |= 1u << corner;
                }
            }
            _push_triangle(record, turned[0], turned[1], turned[2], turned_edges & ~QUAD_EDGE_2);
        }

        // A part of a piece: its left side runs `left_first` -> `left_second` and its right side
        // `right_first` -> `right_second` (a side may be a single point, where two polylines
        // cross). Cut across wherever either side stops or starts being shared, at the same
        // fraction along both sides, which keeps every cut piece convex; the cuts are hard, the
        // ends along the two polylines feathered, and each side's portion as its sharing says.
        static void _ribbon_part(_stroke_t *record, vector2_t left_first, vector2_t left_second, vector2_t right_first, vector2_t right_second,
                                 const _ribbon_side_t &left, const _ribbon_side_t &right)
        {
            float32_t cuts[6];
            uint32_t cut_count = 0;
            cuts[cut_count++] = 0.0f;
            const _ribbon_side_t *sides[2] = {&left, &right};
            for (uint32_t side = 0; side < 2; side++)
            {
                if (!sides[side]->shared)
                {
                    continue;
                }
                float32_t ends[2] = {sides[side]->from, sides[side]->to};
                for (uint32_t end = 0; end < 2; end++)
                {
                    if (ends[end] > RIBBON_CUT && ends[end] < 1.0f - RIBBON_CUT)
                    {
                        cuts[cut_count++] = ends[end];
                    }
                }
            }
            cuts[cut_count++] = 1.0f;
            for (uint32_t sorted = 1; sorted < cut_count; sorted++) // at most six: an insertion sort
            {
                for (uint32_t at = sorted; at > 0 && cuts[at - 1] > cuts[at]; at--)
                {
                    float32_t swap = cuts[at - 1];
                    cuts[at - 1] = cuts[at];
                    cuts[at] = swap;
                }
            }
            for (uint32_t cut = 0; cut + 1 < cut_count; cut++)
            {
                float32_t from = cuts[cut];
                float32_t to = cuts[cut + 1];
                if (to - from < RIBBON_CUT)
                {
                    continue;
                }
                float32_t middle = (from + to) * 0.5f;
                vector2_t corners[4] = {_ribbon_lerp(left_first, left_second, from), _ribbon_lerp(right_first, right_second, from),
                                        _ribbon_lerp(right_first, right_second, to), _ribbon_lerp(left_first, left_second, to)};
                uint32_t edges = 0;
                if (from == 0.0f)
                {
                    edges |= QUAD_EDGE_0; // along `first`: outline
                }
                if (!_ribbon_hard(right, middle))
                {
                    edges |= QUAD_EDGE_1;
                }
                if (to == 1.0f)
                {
                    edges |= QUAD_EDGE_2; // along `second`: outline
                }
                if (!_ribbon_hard(left, middle))
                {
                    edges |= QUAD_EDGE_3;
                }
                _ribbon_quad(record, corners, edges);
            }
        }

        // A ribbon's pieces into `record`, whose paint is already placed: the pairs in pixels,
        // closed when the last repeats the first exactly. What add_ribbon and a box's border ring
        // are both drawn by.
        static void _ribbon_emit(_stroke_t *record, const vector2_t *top, const vector2_t *bottom, uint32_t count)
        {
            _ribbon_t ribbon = {};
            ribbon.top = top;
            ribbon.bottom = bottom;
            ribbon.count = count;
            // Closed when the caller repeated the first pair as the last, **exactly**: a ring is
            // closed by copying the point, never by computing it again, since cosf and sinf at 0
            // and 2 pi disagree in the last few bits and a tolerance is a rule nobody can state.
            ribbon.closed = count >= 3 && top[0].x == top[count - 1].x && top[0].y == top[count - 1].y && bottom[0].x == bottom[count - 1].x &&
                            bottom[0].y == bottom[count - 1].y;
            for (uint32_t piece = 0; piece + 1 < count; piece++)
            {
                if (_ribbon_piece(ribbon, piece) != _ribbon_piece_t::solid)
                {
                    continue;
                }
                bool skipped = false;
                _ribbon_side_t left_side = {false, 0.0f, 0.0f};
                int32_t previous = _ribbon_neighbour(ribbon, piece, -1, &skipped);
                if (previous >= 0)
                {
                    left_side = skipped ? _ribbon_overlap(top[piece], bottom[piece], top[previous + 1], bottom[previous + 1]) : _ribbon_side_t{true, 0.0f, 1.0f};
                }
                _ribbon_side_t right_side = {false, 0.0f, 0.0f};
                int32_t next = _ribbon_neighbour(ribbon, piece, 1, &skipped);
                if (next >= 0)
                {
                    right_side = skipped ? _ribbon_overlap(top[piece + 1], bottom[piece + 1], top[next], bottom[next]) : _ribbon_side_t{true, 0.0f, 1.0f};
                }
                vector2_t corners[4];
                _ribbon_corners(ribbon, piece, corners);
                // Where the two polylines cross between these samples the piece is a bowtie, which
                // is no convex shape: two triangles meeting at the crossing, the left one keeping
                // this piece's left side and the right one its right side.
                float32_t below_first = _ribbon_cross(corners[0], corners[1], corners[3]);
                float32_t below_second = _ribbon_cross(corners[0], corners[1], corners[2]);
                float32_t along_first = _ribbon_cross(corners[3], corners[2], corners[0]);
                float32_t along_second = _ribbon_cross(corners[3], corners[2], corners[1]);
                if (below_first * below_second < 0.0f && along_first * along_second < 0.0f)
                {
                    vector2_t crossing = _ribbon_lerp(corners[0], corners[1], along_first / (along_first - along_second));
                    _ribbon_side_t point = {true, 0.0f, 1.0f};
                    _ribbon_part(record, corners[0], corners[3], crossing, crossing, left_side, point);
                    _ribbon_part(record, crossing, crossing, corners[1], corners[2], point, right_side);
                    continue;
                }
                _ribbon_part(record, corners[0], corners[3], corners[1], corners[2], left_side, right_side);
            }
        }

        // How many chords a quarter circle of `radius` pixels is cut into: shapes' own rule, a
        // chord's sagitta at most _TOLERANCE_PIXELS, so a box's corner is the curve an icon's is.
        static uint32_t _corner_segments(float32_t radius)
        {
            if (!(radius > 0.0f))
            {
                return 0;
            }
            if (radius <= shapes::_TOLERANCE_PIXELS)
            {
                return 1;
            }
            float32_t step = acosf(1.0f - shapes::_TOLERANCE_PIXELS / radius);                              // half the angle one chord may span
            return _bounded_count((float64_t)ceilf(PI * 0.5f / (2.0f * step)), 1, CORNER_SEGMENTS_MAXIMUM); // an infinite radius: step 0, held to the ceiling
        }

        // A border that is not one color is its own geometry: one closed ribbon between the box's
        // outer contour and its inner one - inset by the width, each corner's radius reduced by it
        // and floored at 0 - painted over the box's own rectangle, which is the ribbon's bounds
        // since the outer contour is the box. Each corner is flattened by shapes' chord rule for
        // its outer radius and the inner corner takes the same count, so the two contours pair up
        // point for point (an inner radius of 0 is its corner, every outer point of that corner
        // paired with it); the ring is closed by copying its first pair. The sides two pieces
        // share are hard, as every ribbon's are, so a translucent ring has no seam in it, and it
        // composites over the fill as the record's own ring does.
        static void _emit_border_ring(_sink_t *sink, rectangle_t rectangle, const float32_t radii[4], float32_t width, const paint_t &paint)
        {
            width = minimum(width, minimum(rectangle.width, rectangle.height) * 0.5f);
            if (!(width > 0.0f))
            {
                return;
            }
            float32_t left = rectangle.x;
            float32_t top = rectangle.y;
            float32_t right = rectangle.x + rectangle.width;
            float32_t bottom = rectangle.y + rectangle.height;
            // the record's corner order, clockwise on screen from the top left, each arc swept
            // clockwise from where the side before it arrives
            const float32_t starts[4] = {PI, PI * 1.5f, 0.0f, PI * 0.5f};
            const float32_t signs_x[4] = {1.0f, -1.0f, -1.0f, 1.0f}; // which way a corner's centre sits from its corner
            const float32_t signs_y[4] = {1.0f, 1.0f, -1.0f, -1.0f};
            const vector2_t corners[4] = {{left, top}, {right, top}, {right, bottom}, {left, bottom}};
            uint32_t segments[4];
            uint32_t total = 0;
            for (uint32_t corner = 0; corner < 4; corner++)
            {
                segments[corner] = _corner_segments(radii[corner]);
                total += segments[corner] + 1;
            }
            vector2_t *outer = allocate_array<vector2_t>(allocator_temporary(), total + 1);
            vector2_t *inner = allocate_array<vector2_t>(allocator_temporary(), total + 1);
            if (!outer || !inner)
            {
                _abandon(sink->builder, "a border's ring"); // never a frame drawn whole without it
                return;
            }
            uint32_t pair = 0;
            for (uint32_t corner = 0; corner < 4; corner++)
            {
                float32_t radius = radii[corner];
                float32_t inset = radius - width;
                vector2_t centre = {corners[corner].x + signs_x[corner] * radius, corners[corner].y + signs_y[corner] * radius};
                vector2_t sharp = {corners[corner].x + signs_x[corner] * width, corners[corner].y + signs_y[corner] * width}; // the inner corner when it has no radius left
                for (uint32_t step = 0; step <= segments[corner]; step++)
                {
                    float32_t angle = starts[corner] + (segments[corner] ? PI * 0.5f * (float32_t)step / (float32_t)segments[corner] : 0.0f);
                    float32_t cosine = cosf(angle);
                    float32_t sine = sinf(angle);
                    outer[pair] = {centre.x + radius * cosine, centre.y + radius * sine};
                    inner[pair] = inset > 0.0f ? vector2_t{centre.x + inset * cosine, centre.y + inset * sine} : sharp;
                    pair++;
                }
            }
            outer[total] = outer[0];
            inner[total] = inner[0];
            float32_t feather = sink->local ? _buffer_feather(sink->builder, &sink->builder->locals.data[sink->local]) : QUAD_FEATHER;
            _stroke_t record = _fan_record(sink, paint, rectangle, feather);
            _ribbon_emit(&record, outer, inner, total + 1);
        }

        void add_ribbon(render_buffer_t buffer, const vector2_t *first, const vector2_t *second, uint32_t count, const paint_t &paint)
        {
            _local_t *local = nullptr;
            _builder_t *builder = _buffer_builder(buffer, "add_ribbon", &local);
            if (!builder || !first || !second || paint.kind == paint_kind_t::unset)
            {
                return;
            }
            if (count < 2)
            {
                _diagnose(builder, diagnostic_kind_t::degenerate_polygon, local->element, "add_ribbon: %u pairs; a ribbon needs at least 2", count);
                return;
            }
            vector2_t *top = allocate_array<vector2_t>(allocator_temporary(), count);
            vector2_t *bottom = allocate_array<vector2_t>(allocator_temporary(), count);
            if (!top || !bottom)
            {
                _abandon(builder, "a ribbon's points"); // a recording door's room: never a ribbon dropped
                return;
            }
            float32_t scale = local->scale;
            float32_t left = 1.0e30f;
            float32_t upper = 1.0e30f;
            float32_t right = -1.0e30f;
            float32_t lower = -1.0e30f;
            for (uint32_t pair = 0; pair < count; pair++)
            {
                top[pair] = {first[pair].x * scale, first[pair].y * scale};
                bottom[pair] = {second[pair].x * scale, second[pair].y * scale};
                const vector2_t both[2] = {top[pair], bottom[pair]};
                for (uint32_t side = 0; side < 2; side++)
                {
                    if (_ribbon_finite(both[side]))
                    {
                        left = minimum(left, both[side].x);
                        upper = minimum(upper, both[side].y);
                        right = maximum(right, both[side].x);
                        lower = maximum(lower, both[side].y);
                    }
                }
            }
            if (right < left)
            {
                return; // nothing finite: nothing to draw
            }
            // The paint over the whole ribbon's bounds, once: a gradient runs on across the pieces
            // rather than starting again in each - the tiled path's rule.
            _sink_t sink = _local_sink(builder, buffer.local);
            _stroke_t record = _fan_record(&sink, paint, {left, upper, right - left, lower - upper}, _buffer_feather(builder, local));
            _ribbon_emit(&record, top, bottom, count);
        }

        void add_mesh(render_buffer_t buffer, const vector2_t *points, const color_t *colors, uint32_t count, const mesh_options_t &options)
        {
            _local_t *local = nullptr;
            _builder_t *builder = _buffer_builder(buffer, "add_mesh", &local);
            if (!builder || !points || count == 0)
            {
                return;
            }
            if (!colors)
            {
                _diagnose(builder, diagnostic_kind_t::degenerate_polygon, local->element, "add_mesh: %u triangles with no color array", count);
                return;
            }
            _sink_t sink = _local_sink(builder, buffer.local);
            float32_t scale = local->scale;
            float32_t feather = _buffer_feather(builder, local);
            uint32_t edges = options.feathered ? (QUAD_EDGE_0 | QUAD_EDGE_1 | QUAD_EDGE_3) : 0;
            for (uint32_t triangle = 0; triangle < count; triangle++)
            {
                vector2_t a = {points[triangle * 3 + 0].x * scale, points[triangle * 3 + 0].y * scale};
                vector2_t b = {points[triangle * 3 + 1].x * scale, points[triangle * 3 + 1].y * scale};
                vector2_t c = {points[triangle * 3 + 2].x * scale, points[triangle * 3 + 2].y * scale};
                _stroke_t record = {};
                record.sink = &sink;
                record.feather = feather;
                _primitive_t scratch = {};
                record.flags = _paint_fill(&sink, &scratch, solid(colors[triangle]), {});
                record.color = scratch.colors[0];
                record.color_end = scratch.colors[1];
                _push_triangle(&record, a, b, c, edges);
            }
        }

        // ---- text -----------------------------------------------------------------------

        _run_textures_t _primitive_textures(const _primitive_t &primitive)
        {
            uint32_t kind = _primitive_kind(primitive);
            _run_textures_t textures = {NO_TEXTURE, NO_TEXTURE, NO_TEXTURE};
            if (kind == (uint32_t)_primitive_kind_t::glyph || kind == (uint32_t)_primitive_kind_t::mask)
            {
                textures.page = primitive.header[3];
            }
            else if (kind == (uint32_t)_primitive_kind_t::color_glyph)
            {
                textures.color_page = primitive.header[3];
            }
            else if (kind == (uint32_t)_primitive_kind_t::image)
            {
                textures.image = primitive.header[3];
            }
            return textures;
        }

        bool _textures_join(const _run_textures_t &run, const _run_textures_t &record)
        {
            return (record.page == NO_TEXTURE || run.page == NO_TEXTURE || run.page == record.page) && (record.color_page == NO_TEXTURE || run.color_page == NO_TEXTURE || run.color_page == record.color_page) &&
                   (record.image == NO_TEXTURE || run.image == NO_TEXTURE || run.image == record.image);
        }

        void _textures_merge(_run_textures_t *run, const _run_textures_t &record)
        {
            run->page = record.page != NO_TEXTURE ? record.page : run->page;
            run->color_page = record.color_page != NO_TEXTURE ? record.color_page : run->color_page;
            run->image = record.image != NO_TEXTURE ? record.image : run->image;
        }

        // A glyph record from a quad the text module handed back. **A color glyph is drawn in its own colors**
        // from its color page, at the text's opacity and never its color, as browsers draw emoji: a solid
        // paint's alpha, a gradient's none - and the layer's opacity either way. One number, so both backends read it alike.
        static void _push_glyph(_sink_t *sink, const pyco::text::glyph_quad_t &quad, const paint_t &paint, rectangle_t paint_box)
        {
            if (quad.color)
            {
                _primitive_t *color = _push_primitive(sink, _primitive_kind_t::color_glyph, 0);
                if (!color)
                {
                    return; // abandoned, and said
                }
                _set_rectangle(color, quad.rectangle);
                color->colors[0] = _pack_color({1.0f, 1.0f, 1.0f, paint.kind == paint_kind_t::solid ? paint.color.a : 1.0f}, sink->opacity);
                color->uv[0] = quad.uv_minimum.x;
                color->uv[1] = quad.uv_minimum.y;
                color->uv[2] = quad.uv_maximum.x;
                color->uv[3] = quad.uv_maximum.y;
                color->header[3] = quad.page;
                return;
            }
            _primitive_t *primitive = _push_primitive(sink, _primitive_kind_t::glyph, 0);
            if (!primitive)
            {
                return; // abandoned, and said
            }
            _set_rectangle(primitive, quad.rectangle);
            primitive->header[0] |= _paint_fill(sink, primitive, paint, paint_box) << 8;
            primitive->uv[0] = quad.uv_minimum.x;
            primitive->uv[1] = quad.uv_minimum.y;
            primitive->uv[2] = quad.uv_maximum.x;
            primitive->uv[3] = quad.uv_maximum.y;
            primitive->header[3] = quad.page;
        }

        // One line's glyphs from a pen at the baseline: quads under one lock, a record each
        // for the ones that draw.
        static void _push_line(_sink_t *sink, pyco::text::context_t text, const pyco::text::glyph_t *glyphs, uint32_t count, vector2_t pen, const paint_t &paint, rectangle_t paint_box, pyco::text::glyph_quad_t *quads)
        {
            if (count == 0)
            {
                return;
            }
            pyco::text::glyph_quads(text, glyphs, count, pen, quads);
            for (uint32_t glyph_index = 0; glyph_index < count; glyph_index++)
            {
                if (quads[glyph_index].page != pyco::text::NO_PAGE)
                {
                    _push_glyph(sink, quads[glyph_index], paint, paint_box);
                }
            }
        }

        // **A text leaf's lit runs** (text_options_t::highlights) as the emission reads them: the leaf's ranges, whole
        // graphemes, sorted and apart, and every cluster its glyphs carry, sorted and distinct - what says which bytes a
        // glyph stands for.
        struct _text_lit_t
        {
            const pyco::text::match_span_t *ranges;
            uint32_t range_count;
            const uint32_t *stops;
            uint32_t stop_count;
            uint32_t text_end;
            paint_t paint;
        };

        static int _cluster_compare(const void *left, const void *right)
        {
            uint32_t a = *(const uint32_t *)left;
            uint32_t b = *(const uint32_t *)right;
            return a < b ? -1 : (a > b ? 1 : 0);
        }

        // **A glyph stands for** the bytes from its cluster up to the next greater cluster any glyph of the leaf carries
        // (the text's end after the last): its own codepoint, a ligature's other letters, and - for a truncation's
        // mark, whose cluster is the first byte it hides - every byte it hides. It is lit when any of them is.
        static bool _glyph_lit(const _text_lit_t &lit, uint32_t cluster)
        {
            uint32_t low = 0;
            uint32_t high = lit.stop_count;
            while (low < high) // the first stop past the cluster
            {
                uint32_t middle = low + (high - low) / 2;
                if (lit.stops[middle] <= cluster)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            uint32_t next = low < lit.stop_count ? lit.stops[low] : maximum(lit.text_end, cluster + 1);
            low = 0;
            high = lit.range_count;
            while (low < high) // the first range ending past the cluster
            {
                uint32_t middle = low + (high - low) / 2;
                if (lit.ranges[middle].end <= cluster)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low < lit.range_count && lit.ranges[low].begin < next;
        }

        // A text leaf drawn glyph by glyph: in part, or lit, or both. `limit` is the byte the reveal
        // stops at and `fade` the byte the soft edge starts from (UINT32_MAX both, for a leaf drawn whole): a glyph past
        // the limit is not drawn, and one inside the window is drawn at a fraction of its paint's alpha. A lit glyph's
        // paint is the highlight's, faded the same. The quads are computed for the whole line either way, so what is
        // drawn sits exactly where it will sit when the rest of it arrives.
        static void _push_line_painted(_sink_t *sink, pyco::text::context_t text, const pyco::text::glyph_t *glyphs, uint32_t count, vector2_t pen,
                                       const paint_t &paint, rectangle_t paint_box, pyco::text::glyph_quad_t *quads, uint32_t limit, uint32_t fade, const _text_lit_t *lit)
        {
            if (count == 0)
            {
                return;
            }
            pyco::text::glyph_quads(text, glyphs, count, pen, quads);
            for (uint32_t glyph_index = 0; glyph_index < count; glyph_index++)
            {
                if (quads[glyph_index].page == pyco::text::NO_PAGE || glyphs[glyph_index].cluster >= limit)
                {
                    continue;
                }
                paint_t faded = lit && _glyph_lit(*lit, glyphs[glyph_index].cluster) ? lit->paint : paint;
                if (fade < limit && glyphs[glyph_index].cluster >= fade)
                {
                    float32_t through = (float32_t)(glyphs[glyph_index].cluster - fade) / (float32_t)(limit - fade);
                    faded.color.a *= clamp(1.0f - through, 0.0f, 1.0f);
                    faded.color_end.a *= clamp(1.0f - through, 0.0f, 1.0f);
                }
                _push_glyph(sink, quads[glyph_index], faded, paint_box);
            }
        }

        static float32_t _aligned_x(pyco::text::align_t align, float32_t free)
        {
            if (align == pyco::text::align_t::center)
            {
                return floorf(free * 0.5f + 0.5f);
            }
            return align == pyco::text::align_t::right ? free : 0.0f;
        }

        static void _decoration_record(_sink_t *sink, const _pending_decoration_t &decoration); // below, with the seen area

        // A line's decoration as rects beside its glyphs, at the metrics of the style of its
        // first glyph - its `style_face`, never the face that supplied it, so a line that begins
        // with a fallback's glyph is underlined where its own text is (the paragraph's base style
        // when the line is empty).
        static void _push_decoration(_sink_t *sink, pyco::text::context_t text, const pyco::text::glyph_t *glyphs, uint32_t count, const pyco::text::text_style_t &base, rectangle_t line_box, float32_t baseline, const paint_t &paint, text_decoration_t decoration)
        {
            pyco::text::face_t face = count ? glyphs[0].style_face : base.face;
            float32_t pixel_size = count ? glyphs[0].pixel_size : base.pixel_size;
            pyco::text::face_metrics_t values = pyco::text::metrics(text, face, pixel_size);
            float32_t thickness = maximum(floorf(values.underline_thickness + 0.5f), 1.0f);
            style_t style = {};
            switch (decoration)
            {
            case text_decoration_t::underline:
                style.fill = paint;
                _emit_style_rect(sink, {line_box.x, floorf(baseline + values.underline_position + 0.5f), line_box.width, thickness}, style);
                break;
            case text_decoration_t::strikethrough:
            {
                float32_t middle = values.x_height > 0.0f ? values.x_height * 0.5f : values.ascent * 0.3f;
                style.fill = paint;
                _emit_style_rect(sink, {line_box.x, floorf(baseline - middle + 0.5f), line_box.width, thickness}, style);
                break;
            }
            case text_decoration_t::box:
                style.border = paint;
                style.border_width = pixels(thickness);
                _emit_style_rect(sink, {line_box.x - thickness, line_box.y - thickness, line_box.width + 2.0f * thickness, line_box.height + 2.0f * thickness}, style);
                break;
            case text_decoration_t::squiggle:
            case text_decoration_t::dotted:
            {
                // a wavy run: a zigzag under the baseline, thickness tall, two thicknesses per half period; a dotted
                // run: squares of the underline's thickness, a square apart - each made where it is seen
                _pending_decoration_t run = {};
                run.kind = decoration;
                run.paint = paint;
                run.line_box = line_box;
                run.top = floorf(baseline + values.underline_position + 0.5f);
                run.thickness = thickness;
                run.opacity = sink->opacity;
                run.scale = sink->scale;
                _decoration_record(sink, run);
                break;
            }
            case text_decoration_t::none:
                break;
            }
        }

        // Runs are a contract: sorted by byte_begin and not overlapping. A component that breaks it
        // is told once and its paragraph is drawn in the base paint, which is a picture that says
        // "the colors are wrong" rather than one that hides the bug.
        static bool _runs_valid(const text_run_t *runs, uint32_t count)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                if (runs[index].byte_end < runs[index].byte_begin)
                {
                    return false;
                }
                if (index && runs[index].byte_begin < runs[index - 1].byte_end)
                {
                    return false;
                }
            }
            return true;
        }

        // The run a glyph belongs to, walked forward with the glyphs: they arrive in cluster order
        // and the runs are sorted, so the pair is one pass over both.
        static uint32_t _run_at(const text_run_t *runs, uint32_t count, uint32_t cursor, uint32_t cluster)
        {
            while (cursor < count && runs[cursor].byte_end <= cluster)
            {
                cursor++;
            }
            return cursor;
        }

        static bool _run_holds(const text_run_t *runs, uint32_t count, uint32_t cursor, uint32_t cluster)
        {
            return cursor < count && cluster >= runs[cursor].byte_begin && cluster < runs[cursor].byte_end;
        }

        // **A run's fill** (text_run_t::background): before a line's glyphs, a box behind each piece of a run
        // the line holds - across, its glyphs' advances (a span's inset among them); down, the line's ascent and descent -
        // padded, and rounded only at the run's own ends: square where the line's edge cut it, as a browser draws inline
        // code a wrap splits. The walk is the decorations', its own cursor, forward only.
        static void _push_backgrounds(_sink_t *sink, const text_run_t *runs, uint32_t run_count, uint32_t *walk, const pyco::text::glyph_t *glyphs, uint32_t count, uint32_t line_end,
                                      float32_t x, float32_t top, float32_t height, float32_t scale)
        {
            uint32_t glyph_index = 0;
            while (glyph_index < count)
            {
                *walk = _run_at(runs, run_count, *walk, glyphs[glyph_index].cluster);
                if (!_run_holds(runs, run_count, *walk, glyphs[glyph_index].cluster) || runs[*walk].background.kind == paint_kind_t::unset)
                {
                    x += glyphs[glyph_index].advance;
                    glyph_index++;
                    continue;
                }
                uint32_t first = glyph_index;
                float32_t begin_x = x;
                while (glyph_index < count && _run_holds(runs, run_count, *walk, glyphs[glyph_index].cluster))
                {
                    x += glyphs[glyph_index].advance;
                    glyph_index++;
                }
                const text_run_t &run = runs[*walk];
                bool opens = glyphs[first].cluster <= run.byte_begin;          // its first byte on this line
                bool closes = glyph_index < count || run.byte_end <= line_end; // and its last
                float32_t radius = maximum(run.background_radius, 0.0f) * scale;
                float32_t padding_x = maximum(run.background_padding.x, 0.0f) * scale;
                float32_t padding_y = maximum(run.background_padding.y, 0.0f) * scale;
                style_t style = {};
                style.fill = run.background;
                style.corner_radius = {pixels(opens ? radius : 0.0f), pixels(closes ? radius : 0.0f), pixels(closes ? radius : 0.0f), pixels(opens ? radius : 0.0f)};
                float32_t left = begin_x - (opens ? padding_x : 0.0f);
                float32_t right = x + (closes ? padding_x : 0.0f);
                _emit_style_rect(sink, {left, top - padding_y, right - left, height + 2.0f * padding_y}, style);
            }
        }

        void add_text(render_buffer_t buffer, const pyco::text::paragraph_t &paragraph, vector2_t position, const paint_t &paint, const text_run_t *runs, uint32_t run_count, text_decoration_t decoration)
        {
            _local_t *local = nullptr;
            _builder_t *builder = _buffer_builder(buffer, "add_text", &local);
            if (!builder || paint.kind == paint_kind_t::unset || paragraph.line_count == 0)
            {
                return;
            }
            if (run_count && (!runs || !_runs_valid(runs, run_count)))
            {
                _diagnose(builder, diagnostic_kind_t::invalid_text_runs, local->element, "add_text: the %u text runs must be sorted by byte_begin and must not overlap; the paragraph is drawn in the base paint", run_count);
                run_count = 0;
            }
            pyco::text::context_t text = builder->state->text;
            float32_t scale = local->scale;
            vector2_t origin = {position.x * scale, position.y * scale};
            _sink_t sink = _local_sink(builder, buffer.local);
            rectangle_t paint_box = {origin.x, origin.y, paragraph.width, paragraph.size.y};
            pyco::text::glyph_quad_t *quads = allocate_array<pyco::text::glyph_quad_t>(allocator_temporary(), paragraph.glyph_count ? paragraph.glyph_count : 1);
            if (!quads)
            {
                _abandon(builder, "a text's quads");
                return;
            }
            pyco::text::text_style_t base = {paragraph.face, paragraph.pixel_size}; // the style it was laid out under, never a glyph's: a paragraph may open with a span, or have no glyph at all
            uint32_t cursor = 0;                                                    // the run the last glyph was in: the walk never goes back
            uint32_t walk = 0;                                                      // and the same for the run whose decoration is being measured, which is why a run a wrap split is picked up again on the next line
            uint32_t filled = 0;                                                    // and for the run whose fill is drawn before a line's glyphs
            for (uint32_t line_index = 0; line_index < paragraph.line_count; line_index++)
            {
                const pyco::text::line_t &line = paragraph.lines[line_index];
                vector2_t line_origin = pyco::text::line_position(paragraph, line_index);
                float32_t baseline = floorf(origin.y + line.top + line.ascent + 0.5f);
                vector2_t pen = {origin.x + line_origin.x, baseline};
                const pyco::text::glyph_t *glyphs = paragraph.glyphs + line.glyph_begin;
                uint32_t count = line.glyph_end - line.glyph_begin;
                if (run_count)
                {
                    _push_backgrounds(&sink, runs, run_count, &filled, glyphs, count, line.byte_end, pen.x, floorf(origin.y + line.top + 0.5f), line.ascent + line.descent, scale);
                }
                if (!run_count)
                {
                    _push_line(&sink, text, glyphs, count, pen, paint, paint_box, quads);
                }
                else if (count)
                {
                    pyco::text::glyph_quads(text, glyphs, count, pen, quads);
                    for (uint32_t glyph_index = 0; glyph_index < count; glyph_index++)
                    {
                        cursor = _run_at(runs, run_count, cursor, glyphs[glyph_index].cluster);
                        bool inside = _run_holds(runs, run_count, cursor, glyphs[glyph_index].cluster);
                        const paint_t &glyph_paint = inside && runs[cursor].paint.kind != paint_kind_t::unset ? runs[cursor].paint : paint;
                        if (quads[glyph_index].page != pyco::text::NO_PAGE)
                        {
                            _push_glyph(&sink, quads[glyph_index], glyph_paint, paint_box);
                        }
                    }
                }
                rectangle_t line_box = {floorf(pen.x + 0.5f), floorf(origin.y + line.top + 0.5f), line.width, line.ascent + line.descent};
                if (decoration != text_decoration_t::none)
                {
                    _push_decoration(&sink, text, glyphs, count, base, line_box, baseline, paint, decoration);
                }
                // A run's decoration is drawn under the part of the run this line holds, so a run a
                // wrap split is underlined on both of them.
                float32_t x = pen.x;
                uint32_t glyph_index = 0;
                while (run_count && glyph_index < count)
                {
                    walk = _run_at(runs, run_count, walk, glyphs[glyph_index].cluster);
                    if (!_run_holds(runs, run_count, walk, glyphs[glyph_index].cluster) ||
                        (runs[walk].decoration == text_decoration_t::none && runs[walk].strikethrough_paint.kind == paint_kind_t::unset))
                    {
                        x += glyphs[glyph_index].advance;
                        glyph_index++;
                        continue;
                    }
                    uint32_t first = glyph_index;
                    float32_t begin_x = x;
                    while (glyph_index < count && _run_holds(runs, run_count, walk, glyphs[glyph_index].cluster))
                    {
                        x += glyphs[glyph_index].advance;
                        glyph_index++;
                    }
                    const text_run_t &run = runs[walk];
                    const paint_t &under = run.decoration_paint.kind != paint_kind_t::unset ? run.decoration_paint : (run.paint.kind != paint_kind_t::unset ? run.paint : paint);
                    rectangle_t box = {floorf(begin_x + 0.5f), line_box.y, x - begin_x, line_box.height};
                    _push_decoration(&sink, text, glyphs + first, glyph_index - first, base, box, baseline, under, run.decoration);
                    if (run.strikethrough_paint.kind != paint_kind_t::unset)
                    {
                        _push_decoration(&sink, text, glyphs + first, glyph_index - first, base, box, baseline, run.strikethrough_paint, text_decoration_t::strikethrough);
                    }
                }
            }
        }

        void add_text(render_buffer_t buffer, const pyco::text::paragraph_t &paragraph, vector2_t position, const paint_t &paint, text_decoration_t decoration)
        {
            add_text(buffer, paragraph, position, paint, nullptr, 0, decoration);
        }

        // A path, or an icon, filled through a coverage mask cached in the atlas - a path by the hash
        // of its geometry, rule and scale, an icon by text::_icon_key - so what is drawn every frame
        // is rasterised once. The sink is the caller's:
        // an element's own buffer for add_path, and the core's own for a floating root's arrow,
        // which is drawn from what the solve worked out rather than declared.
        //
        // **A mask is not limited to what one atlas entry can hold.** An entry is at most a page
        // less its padding - 1023 pixels on the default page - and a path larger than that was
        // refused by the atlas and drawn as nothing at all: a histogram 520 points wide on a
        // Retina display is already past it, and so is a symbol close in. So a
        // mask larger than one entry is cut into tiles that each fit, every tile rasterised from the
        // same outline through its own window and
        // cached under its own key, and drawn as one mask record per tile. The tiles meet on whole
        // pixels, so every pixel belongs to exactly one of them and there is no seam to see; the
        // paint is placed against the **whole** mask, so a gradient runs on across the tiles
        // rather than restarting in each; and a mask that fits is one tile under the key it has
        // always had.
        //
        // Each tile carries a one-texel **apron** on every side it shares with another tile: the
        // neighbour's own coverage, rasterised into the entry just outside the region the record
        // draws. Drawn 1:1 nothing reads it. Drawn through a transform that scales, a bilinear
        // sample at the tile's edge reaches one texel past it - and without the apron that texel is
        // the atlas's padding, zero, which is right at a path's own outline and a dark seam at a
        // join between two tiles.
        //
        // **What fills one tile's window of a mask**: the coverage a path or an icon has there, into a mask whose (0,
        // 0) is the window's top-left - `window_x`, `window_y` in the frame's pixels, the mask's own `x`, `y` its
        // offset into the whole, both the apron included. It answers which of three: drawn;
        // failed, a figure that is not one, the tile left out as on every frame; or refused, a room - the frame then
        // abandoned, never drawn whole without the tile.
        enum class _coverage_t : uint32_t
        {
            drawn = 0,
            failed,
            refused,
        };

        // **What a mask's tile is made of**: the coverage a path or an icon has in the tile's window, into a
        // mask whose (0, 0) is the window's top-left - `window_x`, `window_y` the window in the record's pixels, `x`, `y`
        // its offset into the whole mask, both the apron included. An icon's offset fits 32 bits: an icon is held to a
        // 32-bit side where it is recorded.
        static _coverage_t _tile_coverage(const _pending_mask_t &source, shapes::mask_t *mask, float32_t window_x, float32_t window_y, int64_t x, int64_t y, int64_t level_x, int64_t level_y,
                                          shapes::_shape_counts_t *counts)
        {
            if (source.icon)
            {
                bool refused = false;
                if (pyco::text::_icon_rasterize(mask, source.set, source.index, (uint32_t)source.width, (uint32_t)source.height, source.turn, source.mirror, (uint32_t)x, (uint32_t)y, (uint32_t)level_x,
                                                (uint32_t)level_y, allocator_temporary(), &refused, counts))
                {
                    return _coverage_t::drawn;
                }
                return refused ? _coverage_t::refused : _coverage_t::failed;
            }
            // the path's points into the level's texels: its scale, reduced by the level along each axis (1 at level 0)
            shapes::transform_t to_mask = shapes::transform_multiply(shapes::transform_scale({source.scale * ldexpf(1.0f, -(int32_t)level_x), source.scale * ldexpf(1.0f, -(int32_t)level_y)}),
                                                                     shapes::transform_translate({-window_x, -window_y}));
            return shapes::_fill_window(mask, source.path, to_mask, source.rule, allocator_temporary(), counts, true) ? _coverage_t::drawn : _coverage_t::refused; // the mask has its storage: a fill fails only for a room
        }

        static rectangle_t _rectangle_intersection(rectangle_t first, rectangle_t second)
        {
            float32_t left = maximum(first.x, second.x);
            float32_t top = maximum(first.y, second.y);
            float32_t right = minimum(first.x + first.width, second.x + second.width);
            float32_t bottom = minimum(first.y + first.height, second.y + second.height);
            return {left, top, maximum(right - left, 0.0f), maximum(bottom - top, 0.0f)};
        }

        static rectangle_t _clip_rectangle(const _clip_t &clip) { return {clip.rectangle[0], clip.rectangle[1], clip.rectangle[2], clip.rectangle[3]}; }

        // **What a frame can show of a record**: the window, narrowed by the record's own clip where that
        // is in the frame's space or the record's, as a rectangle in the record's space - the window's corners through
        // the inverse of the record's transform where it has one. The innermost clip alone, never a walk of its parents:
        // a superset of what the chain shows, the window's own preimage at most. False when nothing is seen - an empty
        // area, or one that is no number (a transform that cannot be inverted answers no area).
        static bool _seen_area(const _builder_t *builder, uint32_t clip, uint32_t transform, rectangle_t *out)
        {
            const _context_t *state = builder->state;
            rectangle_t area = {0.0f, 0.0f, floorf(state->size.x * builder->scale + 0.5f), floorf(state->size.y * builder->scale + 0.5f)};
            const _clip_t *innermost = clip ? &builder->clips.data[clip] : nullptr;
            if (innermost && innermost->transform == 0)
            {
                area = _rectangle_intersection(area, _clip_rectangle(*innermost));
            }
            if (transform)
            {
                const float32_t *inverse = builder->transforms.data[transform].inverse;
                shapes::transform_t back = {inverse[0], inverse[1], inverse[2], inverse[3], inverse[4], inverse[5]};
                const vector2_t corners[4] = {{area.x, area.y}, {area.x + area.width, area.y}, {area.x, area.y + area.height}, {area.x + area.width, area.y + area.height}};
                vector2_t first = shapes::transform_point(back, corners[0]);
                float32_t left = first.x;
                float32_t top = first.y;
                float32_t right = first.x;
                float32_t bottom = first.y;
                for (uint32_t corner_index = 0; corner_index < 4; corner_index++)
                {
                    vector2_t corner = shapes::transform_point(back, corners[corner_index]);
                    if (!isfinite(corner.x) || !isfinite(corner.y))
                    {
                        return false;
                    }
                    left = minimum(left, corner.x);
                    top = minimum(top, corner.y);
                    right = maximum(right, corner.x);
                    bottom = maximum(bottom, corner.y);
                }
                area = {left, top, right - left, bottom - top};
                if (innermost && innermost->transform == transform)
                {
                    area = _rectangle_intersection(area, _clip_rectangle(*innermost));
                }
            }
            *out = area;
            return area.width > 0.0f && area.height > 0.0f;
        }

        // **How many of a record's pixels one screen pixel can span** along the record's x and its y: the
        // norms of the inverse transform's rows, in float64 - 1 and 1 with no transform. The one quantity that bounds
        // what a record makes at any affine: the preimage of a W x H area spans at most (W + H) times it along that axis.
        static void _record_spans(const _builder_t *builder, uint32_t transform, float64_t *span_x, float64_t *span_y)
        {
            if (!transform)
            {
                *span_x = 1.0;
                *span_y = 1.0;
                return;
            }
            const float32_t *inverse = builder->transforms.data[transform].inverse; // x' = a x + c y + e, y' = b x + d y + f
            *span_x = sqrt((float64_t)inverse[0] * (float64_t)inverse[0] + (float64_t)inverse[2] * (float64_t)inverse[2]);
            *span_y = sqrt((float64_t)inverse[1] * (float64_t)inverse[1] + (float64_t)inverse[3] * (float64_t)inverse[3]);
        }

        // **A mask's level along one axis**: 0 while one screen pixel spans at most two of the record's,
        // so a transform at a scale of a half or more makes today's mask; past it, the octave of the span, so a texel is
        // never coarser than the screen - between one and two of them a screen pixel - and an animated scale makes a
        // new level once an octave, never a frame. Held at the level where the whole side is one texel.
        static int64_t _mask_level(float64_t span, int64_t side)
        {
            int64_t whole = 0;
            while (whole < 62 && ((int64_t)1 << whole) < side)
            {
                whole++;
            }
            if (!(span > 2.0))
            {
                return 0;
            }
            float64_t level = floor(log2(span));
            return level < (float64_t)whole ? (int64_t)level : whole;
        }

        typedef void (*_tile_push_t)(void *user_data, const _primitive_t &tile);

        // **A mask's tiles, those seen alone**: `seen` is the record's area a frame shows, in the record's
        // space, under the frame's `transform`. The mask is made at its level along each axis (`_mask_level`, from what
        // one screen pixel spans of it), so a tile covers (tile - 2) 2^level of the record's pixels, and the window's W x
        // H preimage at most (W + H) times the span: at most 2 (W + H) / (tile - 2) + 2 tiles along each axis at any
        // affine. The tile range is worked out from it and the mask's own size in 64 bits, through the pixel boundary, so
        // the loop cannot wrap by its making, and a mask a hundred thousand pixels across - or shrunk to a dot - costs the
        // tiles on screen. At level 0 everything below is today's arithmetic. Each tile seen is found in the atlas under the mask's
        // key and its place - the whole one under the key alone - or made and inserted, and drawn as `pending` with the
        // mask's kind, the tile's rectangle and its region of the page. The arithmetic of a tile's rectangle and its
        // window is the float arithmetic it always had, so a mask wholly seen draws the records it always drew.
        static void _mask_tiles(_builder_t *builder, const _pending_mask_t &mask, const _primitive_t &pending, rectangle_t seen, uint32_t transform, _tile_push_t push, void *user_data)
        {
            pyco::text::context_t atlas = builder->state->text;
            int64_t tile = (int64_t)pyco::text::_atlas_entry_maximum(atlas);
            if (mask.width <= 0 || mask.height <= 0 || tile == 0)
            {
                return;
            }
            float64_t span_x = 1.0;
            float64_t span_y = 1.0;
            _record_spans(builder, transform, &span_x, &span_y);
            int64_t level_x = _mask_level(span_x, mask.width);
            int64_t level_y = _mask_level(span_y, mask.height);
            float32_t reduce_x = ldexpf(1.0f, -(int32_t)level_x); // exact: a power of two, 1 at level 0
            float32_t reduce_y = ldexpf(1.0f, -(int32_t)level_y);
            int64_t width = (mask.width + ((int64_t)1 << level_x) - 1) >> level_x; // in the level's texels
            int64_t height = (mask.height + ((int64_t)1 << level_y) - 1) >> level_y;
            uint64_t key = level_x || level_y ? hash_combine(mask.key, hash_combine(pyco::hash_key((uint64_t)level_x), pyco::hash_key((uint64_t)level_y))) : mask.key;
            bool tiled = width > tile || height > tile;
            if (tiled)
            {
                if (tile < 3)
                {
                    return; // no room for a texel of drawing between two aprons
                }
                tile -= 2; // an interior tile has an apron on both sides, and the entry holds all three
            }
            int64_t across = (width + tile - 1) / tile;
            int64_t down = (height + tile - 1) / tile;
            int64_t first_column = 0;
            int64_t end_column = 0;
            int64_t first_row = 0;
            int64_t end_row = 0;
            float64_t tile_across = (float64_t)tile * (float64_t)((int64_t)1 << level_x); // a tile's extent in the record's pixels
            float64_t tile_down = (float64_t)tile * (float64_t)((int64_t)1 << level_y);
            if (!float_to_integer(floor(((float64_t)seen.x - (float64_t)mask.origin_x) / tile_across), 0, across, &first_column) ||
                !float_to_integer(ceil(((float64_t)seen.x + (float64_t)seen.width - (float64_t)mask.origin_x) / tile_across), 0, across, &end_column) ||
                !float_to_integer(floor(((float64_t)seen.y - (float64_t)mask.origin_y) / tile_down), 0, down, &first_row) ||
                !float_to_integer(ceil(((float64_t)seen.y + (float64_t)seen.height - (float64_t)mask.origin_y) / tile_down), 0, down, &end_row))
            {
                return;
            }
            float32_t page_size = (float32_t)pyco::text::atlas_page_size(atlas);
            for (int64_t row = first_row; row < end_row; row++)
            {
                for (int64_t column = first_column; column < end_column; column++)
                {
                    int64_t tile_x = column * tile;
                    int64_t tile_y = row * tile;
                    uint32_t tile_width = (uint32_t)minimum(tile, width - tile_x);
                    uint32_t tile_height = (uint32_t)minimum(tile, height - tile_y);
                    // the apron: one texel on each side this tile shares with another, none on the
                    // mask's own outer edges and none at all for a mask that fits
                    uint32_t apron_left = tile_x > 0 ? 1u : 0u;
                    uint32_t apron_top = tile_y > 0 ? 1u : 0u;
                    uint32_t apron_right = tile_x + (int64_t)tile_width < width ? 1u : 0u;
                    uint32_t apron_bottom = tile_y + (int64_t)tile_height < height ? 1u : 0u;
                    uint64_t tile_key = tiled ? hash_combine(key, hash_combine(pyco::hash_key((uint64_t)tile_x), pyco::hash_key((uint64_t)tile_y))) : key;
                    pyco::text::_atlas_entry_t entry = {};
                    if (!pyco::text::_atlas_find(atlas, tile_key, &entry))
                    {
                        uint32_t mask_width = apron_left + tile_width + apron_right;
                        uint32_t mask_height = apron_top + tile_height + apron_bottom;
                        shapes::mask_t coverage = {};
                        if (!shapes::mask_init(&coverage, allocator_temporary(), mask_width, mask_height))
                        {
                            _abandon(builder, "a mask's room"); // never a frame drawn whole without it
                            return;
                        }
                        float32_t window_x = mask.origin_x * reduce_x + (float32_t)tile_x - (float32_t)apron_left; // in the level's texels
                        float32_t window_y = mask.origin_y * reduce_y + (float32_t)tile_y - (float32_t)apron_top;
                        _coverage_t made = _tile_coverage(mask, &coverage, window_x, window_y, tile_x - (int64_t)apron_left, tile_y - (int64_t)apron_top, level_x, level_y, &builder->state->mask_counts);
                        if (made != _coverage_t::drawn)
                        {
                            shapes::mask_free(&coverage);
                            if (made == _coverage_t::refused)
                            {
                                _abandon(builder, "a mask's coverage");
                            }
                            return;
                        }
                        builder->state->masks_made++;
                        bool inserted = pyco::text::_atlas_insert(atlas, tile_key, mask_width, mask_height, coverage.coverage, &entry);
                        shapes::mask_free(&coverage);
                        if (!inserted)
                        {
                            continue; // the atlas said why; the other tiles are still worth drawing
                        }
                    }
                    if (entry.width == 0 || entry.height == 0)
                    {
                        continue;
                    }
                    _primitive_t record = pending;
                    record.header[0] = (record.header[0] & ~0xffu) | (uint32_t)_primitive_kind_t::mask;
                    // the tile's extent in the record's pixels: its texels stretched over 2^level of them each
                    _set_rectangle(&record, {mask.origin_x + (float32_t)(tile_x << level_x), mask.origin_y + (float32_t)(tile_y << level_y), (float32_t)((int64_t)tile_width << level_x),
                                             (float32_t)((int64_t)tile_height << level_y)});
                    // the region the record draws is the entry less its apron
                    record.uv[0] = (float32_t)(entry.x + apron_left) / page_size;
                    record.uv[1] = (float32_t)(entry.y + apron_top) / page_size;
                    record.uv[2] = (float32_t)(entry.x + apron_left + tile_width) / page_size;
                    record.uv[3] = (float32_t)(entry.y + apron_top + tile_height) / page_size;
                    record.header[3] = entry.page;
                    push(user_data, record);
                }
            }
        }

        static void _push_frame_tile(void *user_data, const _primitive_t &tile)
        {
            _builder_t *builder = (_builder_t *)user_data;
            if (!list_push(&builder->primitives, tile))
            {
                _abandon(builder, "a record of the frame's");
            }
        }

        // **A mask into its sink**. Into an element's buffer or the overlay: a `mask_pending` record, its
        // source kept beside it in `local_masks` and its paint set against the whole mask, whose tiles emission makes where
        // the record is placed - nothing rasterized here, where the record's place is not yet known. Into the frame's own
        // records, which the core writes at emission already placed: the tiles seen, made at once.
        static void _mask_record(_sink_t *sink, const _pending_mask_t &mask, const paint_t &paint)
        {
            _builder_t *builder = sink->builder;
            rectangle_t whole = {mask.origin_x, mask.origin_y, (float32_t)mask.width, (float32_t)mask.height};
            if (sink->local)
            {
                if (!list_push(&builder->local_masks, mask))
                {
                    _abandon(builder, "a mask's record");
                    return;
                }
                _primitive_t *primitive = _push_primitive(sink, _primitive_kind_t::mask_pending, 0);
                if (!primitive)
                {
                    return; // abandoned, and said
                }
                _set_rectangle(primitive, whole);
                primitive->header[0] |= _paint_fill(sink, primitive, paint, whole) << 8;
                primitive->header[3] = builder->local_masks.length - 1;
                return;
            }
            _primitive_t pending = {};
            pending.header[0] = (uint32_t)_primitive_kind_t::mask | (sink->band << 16) | (sink->layer << 20);
            pending.header[1] = sink->clip;
            pending.header[2] = sink->transform;
            pending.header[0] |= _paint_fill(sink, &pending, paint, whole) << 8;
            rectangle_t seen = {};
            if (_seen_area(builder, sink->clip, sink->transform, &seen))
            {
                _mask_tiles(builder, mask, pending, seen, sink->transform, _push_frame_tile, builder);
            }
        }

        // ---- decorations made where they are seen -----------------------------
        // A wavy or a dotted run is a grid of places `step` apart from its line's left: a point of the zigzag or a
        // square. Only the places of the stretch a frame shows are made, so its cost is the screen's, never the line's -
        // and a place's x is a function of its index alone, so a scroll never moves the phase.

        // The places made either side of the stretch seen: a zigzag's first and last points made end in a butt end, and
        // two periods out the end and its feather are off the stretch, which then shows the joins the whole line has.
        constexpr int64_t _DECORATION_MARGIN = 2;
        // The places one run makes at most. A run is made place by place only while its step is longer than what one
        // screen pixel spans along the line (`_record_spans`), and the window's preimage spans at most (W + H) of those -
        // so at most W + H places, at any affine, plus the margins and the end: both of the surface's sides at most.
        // `_bounded_count`'s range, derived, never what shapes a picture.
        constexpr int64_t _DECORATION_MADE_MAXIMUM = 2 * (int64_t)SOFTWARE_SURFACE_MAXIMUM + 2 * _DECORATION_MARGIN + 2;
        // A place's index at most: one a double holds exactly, so the range below is worked out in 64 bits.
        constexpr int64_t _DECORATION_INDEX_MAXIMUM = ((int64_t)1 << 53) - 2;

        // The indices from `*first` to `*last` of a run's places `step` apart from `origin`, up to `last_index`, that
        // `seen` shows: the place at or before its left and the one at or after its right, with the margin, in 64 bits
        // through the pixel boundary. False when the run lies wholly outside the stretch seen.
        static bool _decoration_indices(float32_t origin, float32_t step, int64_t last_index, rectangle_t seen, int64_t *first, int64_t *last)
        {
            float64_t from = floor(((float64_t)seen.x - (float64_t)origin) / (float64_t)step) - (float64_t)_DECORATION_MARGIN;
            float64_t to = ceil(((float64_t)seen.x + (float64_t)seen.width - (float64_t)origin) / (float64_t)step) + (float64_t)_DECORATION_MARGIN;
            if (!(to >= 0.0) || !(from <= (float64_t)last_index))
            {
                return false;
            }
            return float_to_integer(from, 0, last_index, first) && float_to_integer(to, 0, last_index, last);
        }

        // A dotted run's square `index`: on the line's own grid, worked out in 64 bits and rounded once - never
        // accumulated, whose float32 sum drifts a ulp a binade and stops moving at 2^25.
        static float32_t _dotted_x(float32_t origin, float32_t step, int64_t index)
        {
            return (float32_t)((float64_t)origin + (float64_t)index * (float64_t)step);
        }

        // The dotted rule's end, as it has always been: a square is drawn while its right edge is within half a pixel of
        // the line's.
        static bool _dotted_fits(float32_t origin, float32_t step, float32_t thickness, float32_t end, int64_t index)
        {
            return _dotted_x(origin, step, index) + thickness <= end;
        }

        // A run's paint over the whole line box, as a stroke's: what its zigzag and its average are filled with.
        static _stroke_t _decoration_stroke(_sink_t *sink, const _pending_decoration_t &decoration)
        {
            _stroke_t stroke = {};
            stroke.sink = sink;
            stroke.feather = QUAD_FEATHER;
            _primitive_t scratch = {};
            stroke.flags = _paint_fill(sink, &scratch, decoration.paint, decoration.line_box);
            stroke.color = scratch.colors[0];
            stroke.color_end = scratch.colors[1];
            memcpy(stroke.gradient, scratch.gradient, sizeof(stroke.gradient));
            return stroke;
        }

        // **A run's places in `seen`** - the record's area a frame shows, in its own space - into `sink`, `span_x` of the
        // record's pixels to one screen pixel along the line.
        static void _make_decoration(_sink_t *sink, const _pending_decoration_t &decoration, rectangle_t seen, float64_t span_x)
        {
            float32_t thickness = decoration.thickness;
            float32_t step = 2.0f * thickness;
            rectangle_t line_box = decoration.line_box;
            float32_t top = decoration.top;
            float64_t reach = (float64_t)_DECORATION_MARGIN * (float64_t)step;
            if (!((float64_t)top + (float64_t)thickness + reach >= (float64_t)seen.y && (float64_t)top - reach <= (float64_t)seen.y + (float64_t)seen.height))
            {
                return; // the line's band is above or below what is seen
            }
            float32_t end = line_box.x + line_box.width + 0.5f;
            int64_t last_index = 0; // a squiggle's last point, a dotted run's last square
            if (decoration.kind == text_decoration_t::squiggle)
            {
                int64_t periods = 0;
                if (!float_to_integer((float64_t)(line_box.width / step), 0, _DECORATION_INDEX_MAXIMUM - 1, &periods))
                {
                    return; // a width that is no number
                }
                last_index = periods + 1;
            }
            else
            {
                if (!float_to_integer(floor(((float64_t)end - (float64_t)thickness - (float64_t)line_box.x) / (float64_t)step), -1, _DECORATION_INDEX_MAXIMUM, &last_index))
                {
                    return;
                }
                // the estimate against the rule itself, in its own float32: at most two places either way
                for (uint32_t pass = 0; pass < 2 && last_index < _DECORATION_INDEX_MAXIMUM && _dotted_fits(line_box.x, step, thickness, end, last_index + 1); pass++)
                {
                    last_index++;
                }
                for (uint32_t pass = 0; pass < 2 && last_index >= 0 && !_dotted_fits(line_box.x, step, thickness, end, last_index); pass++)
                {
                    last_index--;
                }
                if (last_index < 0 || !_dotted_fits(line_box.x, step, thickness, end, last_index))
                {
                    return; // not one square fits
                }
            }
            if (!((float64_t)step > span_x))
            {
                // one screen pixel spans a step - finer than the screen, decided by the transform alone, never a scroll or
                // a clip: the run's average, one record - a rule of its thickness across a zigzag's band, a dotted run's
                // extent at half its paint's alpha (a square every two)
                float32_t right = line_box.x + line_box.width;
                _sink_t averaged = *sink;
                if (decoration.kind == text_decoration_t::dotted)
                {
                    right = _dotted_x(line_box.x, step, last_index) + thickness;
                    averaged.opacity *= 0.5f;
                }
                _stroke_t stroke = _decoration_stroke(&averaged, decoration);
                vector2_t rule[2] = {{line_box.x, top + 0.5f * thickness}, {right, top + 0.5f * thickness}};
                _tessellate_stroke(&stroke, rule, 2, thickness, shapes::cap_t::butt, shapes::join_t::miter, 4.0f, false);
                return;
            }
            int64_t first = 0;
            int64_t last = 0;
            if (!_decoration_indices(line_box.x, step, last_index, seen, &first, &last))
            {
                return;
            }
            uint32_t count = _bounded_count((float64_t)(last - first + 1), 0, (uint32_t)_DECORATION_MADE_MAXIMUM);
            if (decoration.kind == text_decoration_t::dotted)
            {
                style_t style = {};
                style.fill = decoration.paint;
                for (uint32_t made = 0; made < count && !sink->builder->abandoned; made++)
                {
                    _emit_style_rect(sink, {_dotted_x(line_box.x, step, first + (int64_t)made), top, thickness, thickness}, style);
                }
                return;
            }
            if (count < 2)
            {
                return;
            }
            vector2_t *points = allocate_array<vector2_t>(allocator_temporary(), count);
            if (!points)
            {
                _abandon(sink->builder, "a wavy underline's points");
                return;
            }
            for (uint32_t made = 0; made < count; made++)
            {
                int64_t point_index = first + (int64_t)made;
                float32_t x = minimum(line_box.x + (float32_t)point_index * step, line_box.x + line_box.width); // main's own arithmetic: a point is where it always was
                points[made] = {x, (point_index & 1) ? top + thickness : top};
            }
            _stroke_t stroke = _decoration_stroke(sink, decoration);
            _tessellate_stroke(&stroke, points, count, thickness, shapes::cap_t::butt, shapes::join_t::miter, 4.0f, false);
        }

        // **A decoration into its sink**. Into an element's buffer or the overlay: a `decoration_pending`
        // record, its run kept beside it in `local_decorations`, made at emission where the record is placed. Into the
        // frame's own records, already placed: the stretch seen, made at once.
        static void _decoration_record(_sink_t *sink, const _pending_decoration_t &decoration)
        {
            _builder_t *builder = sink->builder;
            if (sink->local)
            {
                if (!list_push(&builder->local_decorations, decoration))
                {
                    _abandon(builder, "a decoration's record");
                    return;
                }
                _primitive_t *primitive = _push_primitive(sink, _primitive_kind_t::decoration_pending, 0);
                if (!primitive)
                {
                    return; // abandoned, and said
                }
                _set_rectangle(primitive, decoration.line_box);
                primitive->header[3] = builder->local_decorations.length - 1;
                return;
            }
            rectangle_t seen = {};
            if (_seen_area(builder, sink->clip, sink->transform, &seen))
            {
                float64_t span_x = 1.0;
                float64_t span_y = 1.0;
                _record_spans(builder, sink->transform, &span_x, &span_y);
                _make_decoration(sink, decoration, seen, span_x);
            }
        }

        // A mask's side at most, in pixels: a side a double holds exactly, since the tile range is worked out from it in
        // 64 bits. A path past 2^31 pixels at its zoom is a mask that large, of which emission makes only the tiles seen.
        constexpr int64_t _MASK_SIDE_MAXIMUM = (int64_t)1 << 53;

        static void _emit_path(_sink_t *sink, _builder_t *builder, const shapes::path_t &path, const paint_t &paint, shapes::fill_rule_t rule, float32_t scale)
        {
            if (path.refused)
            {
                _abandon(builder, "a path's room"); // asked once, where it is used: every path drawn comes here
                return;
            }
            if (paint.kind == paint_kind_t::unset || shapes::is_empty(path))
            {
                return;
            }
            pyco::text::context_t atlas = builder->state->text;
            if (!pyco::text::is_valid(atlas))
            {
                set_error("ui: add_path: the context has no text context to cache the mask in");
                return;
            }
            shapes::bounds_t bounds = shapes::bounds(path);
            if (bounds.minimum.x > bounds.maximum.x || bounds.minimum.y > bounds.maximum.y)
            {
                return;
            }
            float32_t origin_x = floorf(bounds.minimum.x * scale);
            float32_t origin_y = floorf(bounds.minimum.y * scale);
            // The whole mask's size through the pixel boundary: bounds that are no number are no mask.
            int64_t width = 0;
            int64_t height = 0;
            if (!float_to_integer((float64_t)(ceilf(bounds.maximum.x * scale) - origin_x), 0, _MASK_SIDE_MAXIMUM, &width) ||
                !float_to_integer((float64_t)(ceilf(bounds.maximum.y * scale) - origin_y), 0, _MASK_SIDE_MAXIMUM, &height) || !isfinite(origin_x) || !isfinite(origin_y))
            {
                return;
            }
            uint64_t key = hash_combine(hash_fnv1a_64(path.commands.data, path.commands.length), hash_fnv1a_64(path.points.data, (size_t)path.points.length * sizeof(vector2_t)));
            uint32_t scale_bits = 0;
            memcpy(&scale_bits, &scale, sizeof(scale_bits));
            key = hash_combine(hash_combine(key, pyco::hash_key(scale_bits)), pyco::hash_key((uint32_t)rule));
            _pending_mask_t mask = {};
            mask.key = key;
            mask.origin_x = origin_x;
            mask.origin_y = origin_y;
            mask.width = width;
            mask.height = height;
            mask.rule = rule;
            mask.scale = scale;
            mask.path = path; // the caller's, while the frame's own records are made at once
            if (sink->local)
            {
                // **A buffer's record keeps its own copy**: the caller's path may be freed once `add_path`
                // returns, and the tiles are made at emission. Into the builder's arena, which lives through the emission
                // - a part's through the frame it is spliced into; its room refused, the frame abandoned.
                mask.path = {};
                mask.path.commands.data = (uint8_t *)allocate(&builder->allocator, path.commands.length);
                mask.path.points.data = (vector2_t *)allocate(&builder->allocator, (size_t)path.points.length * sizeof(vector2_t));
                if (!mask.path.commands.data || !mask.path.points.data)
                {
                    _abandon(builder, "a path's copy");
                    return;
                }
                memcpy(mask.path.commands.data, path.commands.data, path.commands.length);
                memcpy(mask.path.points.data, path.points.data, (size_t)path.points.length * sizeof(vector2_t));
                mask.path.commands.length = path.commands.length;
                mask.path.commands.capacity = path.commands.length;
                mask.path.points.length = path.points.length;
                mask.path.points.capacity = path.points.length;
            }
            _mask_record(sink, mask, paint);
        }

        // ---- icons ------------------------------------------------------------------------------
        // The square form is the rectangle form unturned, which keeps the record it always drew: the
        // same pixels, the same corner and the same atlas entry (text::_icon_key).

        void add_icon(render_buffer_t buffer, const shapes::figure_set_t &set, uint32_t index, rectangle_t box, rotation_t turn, bool mirror, const paint_t &paint)
        {
            _local_t *local = nullptr;
            _builder_t *builder = _buffer_builder(buffer, "add_icon", &local);
            if (!builder || paint.kind == paint_kind_t::unset || !(box.width > 0.0f) || !(box.height > 0.0f))
            {
                return;
            }
            pyco::text::context_t atlas = builder->state->text;
            if (!pyco::text::is_valid(atlas))
            {
                set_error("ui: add_icon: the context has no text context to cache the icon in");
                return;
            }
            if (index >= set.count)
            {
                set_error("ui: add_icon: icon %u is not in the set (%u icons)", index, set.count);
                return;
            }
            float32_t scale = local->scale;
            // The icon's pixel size through the pixel boundary, held to 32 bits a side - what its raster and
            // its key are made in; emission makes only the tiles seen of an icon that large.
            int64_t width = 0;
            int64_t height = 0;
            if (!float_to_integer((float64_t)ceilf(box.width * scale - 0.001f), 0, UINT32_MAX, &width) || !float_to_integer((float64_t)ceilf(box.height * scale - 0.001f), 0, UINT32_MAX, &height) || width == 0 ||
                height == 0)
            {
                return;
            }
            _pending_mask_t mask = {};
            mask.key = pyco::text::_icon_key(set, index, (uint32_t)width, (uint32_t)height, turn, mirror);
            mask.origin_x = floorf(box.x * scale + 0.5f);
            mask.origin_y = floorf(box.y * scale + 0.5f);
            mask.width = width;
            mask.height = height;
            mask.icon = true;
            mask.set = set;
            mask.index = index;
            mask.turn = turn;
            mask.mirror = mirror;
            if (!isfinite(mask.origin_x) || !isfinite(mask.origin_y))
            {
                return;
            }
            _sink_t sink = _local_sink(builder, buffer.local);
            _mask_record(&sink, mask, paint);
        }

        void add_icon(render_buffer_t buffer, const shapes::figure_set_t &set, uint32_t index, vector2_t position, float32_t size, const paint_t &paint)
        {
            add_icon(buffer, set, index, {position.x, position.y, size, size}, rotation_t::none, false, paint);
        }

        void add_path(render_buffer_t buffer, const shapes::path_t &path, const paint_t &paint, shapes::fill_rule_t rule)
        {
            _local_t *local = nullptr;
            _builder_t *builder = _buffer_builder(buffer, "add_path", &local);
            if (!builder)
            {
                return;
            }
            _sink_t sink = _local_sink(builder, buffer.local);
            _emit_path(&sink, builder, path, paint, rule, local->scale);
        }

        void clip_push(render_buffer_t buffer, rectangle_t rectangle, corners_t radius)
        {
            _local_t *local = nullptr;
            _builder_t *builder = _buffer_builder(buffer, "clip_push", &local);
            if (!builder)
            {
                return;
            }
            rectangle_t pixels = _scaled(rectangle, local->scale);
            _clip_t clip = {};
            clip.rectangle[0] = pixels.x;
            clip.rectangle[1] = pixels.y;
            clip.rectangle[2] = pixels.width;
            clip.rectangle[3] = pixels.height;
            _corner_radii(radius, local->scale, pixels, clip.radii);
            clip.transform = local->transform;
            clip.parent = local->clip;
            if (!list_push(&builder->local_clips, clip))
            {
                _abandon(builder, "a clip"); // an abandoned frame is never emitted, so the pop it is owed reads nothing
            }
            local->clip = builder->local_clips.length - 1;
        }

        void clip_pop(render_buffer_t buffer)
        {
            _local_t *local = nullptr;
            _builder_t *builder = _buffer_builder(buffer, "clip_pop", &local);
            if (!builder)
            {
                return;
            }
            if (!local->clip)
            {
                _diagnose(builder, diagnostic_kind_t::unbalanced, local->element, "clip_pop with nothing pushed on \"%s\"", local->element ? builder->elements.data[local->element].name : "overlay");
                return;
            }
            local->clip = builder->local_clips.data[local->clip].parent;
        }

        void transform_push(render_buffer_t buffer, const transform_t &transform)
        {
            _local_t *local = nullptr;
            _builder_t *builder = _buffer_builder(buffer, "transform_push", &local);
            if (!builder)
            {
                return;
            }
            shapes::transform_t affine = _box_affine(transform, local->scale);
            if (local->transform)
            {
                affine = shapes::transform_multiply(affine, _affine_of(builder->local_transforms.data[local->transform].transform)); // the new one applies first, then the enclosing
            }
            _local_transform_t record = {};
            record.transform = _transform_record(affine);
            record.previous = local->transform;
            if (!list_push(&builder->local_transforms, record))
            {
                _abandon(builder, "a transform");
            }
            local->transform = builder->local_transforms.length - 1;
        }

        void transform_pop(render_buffer_t buffer)
        {
            _local_t *local = nullptr;
            _builder_t *builder = _buffer_builder(buffer, "transform_pop", &local);
            if (!builder)
            {
                return;
            }
            if (!local->transform)
            {
                _diagnose(builder, diagnostic_kind_t::unbalanced, local->element, "transform_pop with nothing pushed on \"%s\"", local->element ? builder->elements.data[local->element].name : "overlay");
                return;
            }
            local->transform = builder->local_transforms.data[local->transform].previous;
        }

        // ---- splicing -------------------------------------------------------------------

        // Every room `_render_splice` writes into, had before the splice writes anything.
        bool _render_splice_reserve(_builder_t *frame, const _builder_t *part)
        {
            return list_reserve_more(&frame->local_primitives, part->local_primitives.length) && list_reserve_more(&frame->local_next, part->local_next.length) &&
                   list_reserve_more(&frame->local_clips, part->local_clips.length) && list_reserve_more(&frame->local_gradients, part->local_gradients.length) &&
                   list_reserve_more(&frame->local_transforms, part->local_transforms.length) && list_reserve_more(&frame->locals, part->locals.length) &&
                   list_reserve_more(&frame->images, part->images.length) && list_reserve_more(&frame->local_masks, part->local_masks.length) &&
                   list_reserve_more(&frame->local_decorations, part->local_decorations.length);
        }

        void _render_splice(_builder_t *frame, const _builder_t *part, uint32_t element_offset)
        {
            uint32_t primitive_offset = frame->local_primitives.length - 1;
            uint32_t clip_offset = frame->local_clips.length - 1;
            uint32_t transform_offset = frame->local_transforms.length - 1;
            uint32_t local_offset = frame->locals.length - 1;
            uint32_t image_offset = frame->images.length;
            uint32_t gradient_offset = frame->local_gradients.length - 1;
            uint32_t mask_offset = frame->local_masks.length - 1;
            for (uint32_t index = 1; index < part->local_masks.length; index++)
            {
                list_push_reserved(&frame->local_masks) = part->local_masks.data[index]; // its path's copy stays in the part's arena, which lives through the frame
            }
            uint32_t decoration_offset = frame->local_decorations.length - 1;
            for (uint32_t index = 1; index < part->local_decorations.length; index++)
            {
                list_push_reserved(&frame->local_decorations) = part->local_decorations.data[index];
            }
            for (uint32_t index = 1; index < part->local_primitives.length; index++)
            {
                _primitive_t primitive = part->local_primitives.data[index];
                if (primitive.header[1])
                {
                    primitive.header[1] += clip_offset;
                }
                if ((_primitive_flags(primitive) & PRIMITIVE_GRADIENT) && primitive.colors[1])
                {
                    primitive.colors[1] += gradient_offset;
                }
                if (primitive.header[2])
                {
                    primitive.header[2] += transform_offset;
                }
                if (_primitive_kind(primitive) == (uint32_t)_primitive_kind_t::image)
                {
                    primitive.header[3] += image_offset;
                }
                if (_primitive_kind(primitive) == (uint32_t)_primitive_kind_t::mask_pending)
                {
                    primitive.header[3] += mask_offset;
                }
                if (_primitive_kind(primitive) == (uint32_t)_primitive_kind_t::decoration_pending)
                {
                    primitive.header[3] += decoration_offset;
                }
                list_push_reserved(&frame->local_primitives) = primitive;
                uint32_t next = part->local_next.data[index];
                list_push_reserved(&frame->local_next) = next ? next + primitive_offset : 0u;
            }
            for (uint32_t index = 1; index < part->local_clips.length; index++)
            {
                _clip_t clip = part->local_clips.data[index];
                if (clip.parent)
                {
                    clip.parent += clip_offset;
                }
                if (clip.transform)
                {
                    clip.transform += transform_offset;
                }
                list_push_reserved(&frame->local_clips) = clip;
            }
            for (uint32_t index = 1; index < part->local_gradients.length; index++)
            {
                list_push_reserved(&frame->local_gradients) = part->local_gradients.data[index];
            }
            for (uint32_t index = 1; index < part->local_transforms.length; index++)
            {
                _local_transform_t transform = part->local_transforms.data[index];
                if (transform.previous)
                {
                    transform.previous += transform_offset;
                }
                list_push_reserved(&frame->local_transforms) = transform;
            }
            for (uint32_t index = 1; index < part->locals.length; index++)
            {
                _local_t local = part->locals.data[index];
                if (local.element)
                {
                    local.element += element_offset;
                }
                if (local.first)
                {
                    local.first += primitive_offset;
                }
                if (local.last)
                {
                    local.last += primitive_offset;
                }
                if (local.clip)
                {
                    local.clip += clip_offset;
                }
                if (local.transform)
                {
                    local.transform += transform_offset;
                }
                list_push_reserved(&frame->locals) = local;
            }
            for (uint32_t index = 0; index < part->images.length; index++)
            {
                list_push_reserved(&frame->images) = part->images.data[index];
            }
            for (uint32_t index = element_offset + 1; index < frame->elements.length; index++)
            {
                _element_t *element = &frame->elements.data[index];
                if (element->render_local)
                {
                    element->render_local += local_offset;
                }
            }
        }

        // ---- emission -------------------------------------------------------------------

        struct _emit_open_t // an element whose subtree is being walked
        {
            uint32_t element;
            uint32_t clip;      // what its children are clipped by
            uint32_t transform; // the space its children are in
            uint32_t end;       // the walk position after its subtree
        };

        struct _lit_t // the drop highlight waiting for its element's subtree to close
        {
            bool pending;
            uint32_t element;
            uint32_t clip;      // what the element itself sits under: its own rectangle is what is lit
            uint32_t transform; // ... and the space it is in
        };

        // Each element is emitted at its own scale (`_element_t::scale`): its
        // corners, its border and shadow, its text's padding, its thumbs, its focus ring, the
        // drop highlight on it and a transform root's affine. The window's clip and a modal's
        // dimmer are the context's.
        struct _emit_t
        {
            _builder_t *builder;
            uint32_t window_clip;
            uint32_t *local_clip_map;       // local clip index -> frame clip index, for the element being emitted; 0 = not yet
            uint32_t *local_transform_map;  // likewise for transforms
            list_t<uint32_t> touched_clips; // what to reset after the element
            list_t<uint32_t> touched_transforms;
            // the element being emitted
            uint32_t own_clip;
            uint32_t own_transform;
            float32_t origin_x, origin_y;
        };

        static uint32_t _push_clip(_builder_t *builder, rectangle_t rectangle, const float32_t radii[4], uint32_t transform, uint32_t parent)
        {
            _clip_t clip = {};
            clip.rectangle[0] = rectangle.x;
            clip.rectangle[1] = rectangle.y;
            clip.rectangle[2] = rectangle.width;
            clip.rectangle[3] = rectangle.height;
            if (radii)
            {
                memcpy(clip.radii, radii, sizeof(clip.radii));
            }
            clip.transform = transform;
            clip.parent = parent;
            if (!list_push(&builder->clips, clip))
            {
                _abandon(builder, "a clip of the frame's"); // never the index before it, which a record would then name
                return 0;
            }
            return builder->clips.length - 1;
        }

        static uint32_t _push_transform(_builder_t *builder, const shapes::transform_t &affine)
        {
            if (!list_push(&builder->transforms, _transform_record(affine)))
            {
                _abandon(builder, "a transform of the frame's");
                return 0;
            }
            return builder->transforms.length - 1;
        }

        static bool _clip_has_radii(const _clip_t &clip)
        {
            return clip.radii[0] > 0.0f || clip.radii[1] > 0.0f || clip.radii[2] > 0.0f || clip.radii[3] > 0.0f;
        }

        // A clip for an element's children: chained to the clip in effect, or - when both are
        // plain rectangles in one space - intersected into it, so chains only grow with the
        // rounded and transformed clips that need them.
        static uint32_t _emit_child_clip(_emit_t *emit, rectangle_t rectangle, const float32_t radii[4], uint32_t transform, uint32_t parent)
        {
            _builder_t *builder = emit->builder;
            bool rounded = radii && (radii[0] > 0.0f || radii[1] > 0.0f || radii[2] > 0.0f || radii[3] > 0.0f);
            if (parent && !rounded)
            {
                const _clip_t *parent_clip = &builder->clips.data[parent];
                if (parent_clip->transform == transform && !_clip_has_radii(*parent_clip))
                {
                    rectangle_t intersection = _rectangle_intersection(_clip_rectangle(*parent_clip), rectangle);
                    return _push_clip(builder, intersection, nullptr, transform, parent_clip->parent);
                }
            }
            return _push_clip(builder, rectangle, rounded ? radii : nullptr, transform, parent);
        }

        static uint32_t _map_local_transform(_emit_t *emit, uint32_t local_index);

        static uint32_t _map_local_clip(_emit_t *emit, uint32_t local_index)
        {
            if (!local_index)
            {
                return emit->own_clip;
            }
            if (emit->local_clip_map[local_index])
            {
                return emit->local_clip_map[local_index];
            }
            _builder_t *builder = emit->builder;
            const _clip_t *local = &builder->local_clips.data[local_index];
            uint32_t parent = _map_local_clip(emit, local->parent);
            uint32_t transform = _map_local_transform(emit, local->transform);
            rectangle_t rectangle = _clip_rectangle(*local);
            if (!local->transform)
            {
                rectangle.x += emit->origin_x;
                rectangle.y += emit->origin_y;
            }
            uint32_t index = _emit_child_clip(emit, rectangle, local->radii, transform, parent);
            emit->local_clip_map[local_index] = index;
            if (!list_push(&emit->touched_clips, local_index))
            {
                _abandon(builder, "an element's clips"); // a map entry never reset would be the next element's
            }
            return index;
        }

        static uint32_t _map_local_transform(_emit_t *emit, uint32_t local_index)
        {
            if (!local_index)
            {
                return emit->own_transform;
            }
            if (emit->local_transform_map[local_index])
            {
                return emit->local_transform_map[local_index];
            }
            _builder_t *builder = emit->builder;
            // local pixels -> the element's space (the local transform, then the element's origin) -> the frame
            shapes::transform_t affine = shapes::transform_multiply(_affine_of(builder->local_transforms.data[local_index].transform), shapes::transform_translate({emit->origin_x, emit->origin_y}));
            affine = shapes::transform_multiply(affine, _affine_of(builder->transforms.data[emit->own_transform]));
            uint32_t index = _push_transform(builder, affine);
            emit->local_transform_map[local_index] = index;
            if (!list_push(&emit->touched_transforms, local_index))
            {
                _abandon(builder, "an element's transforms");
            }
            return index;
        }

        static void _tag(_primitive_t *primitive, uint32_t band, uint32_t layer)
        {
            primitive->header[0] = (primitive->header[0] & 0xffffu) | (band << 16) | (layer << 20);
        }

        // A local record into the frame: positions in the element's space are offset by the
        // element's origin unless a local transform carries them; clips and transforms are
        // mapped on first use and the maps reset afterwards.
        static void _emit_local_record(_emit_t *emit, _primitive_t primitive, uint32_t band, uint32_t layer)
        {
            _builder_t *builder = emit->builder;
            uint32_t local_transform = primitive.header[2];
            primitive.header[1] = _map_local_clip(emit, primitive.header[1]);
            primitive.header[2] = _map_local_transform(emit, local_transform);
            if (_primitive_flags(primitive) & PRIMITIVE_GRADIENT)
            {
                primitive.colors[1] = _emit_run(builder, primitive.colors[1]);
            }
            if (!local_transform)
            {
                primitive.rectangle[0] += emit->origin_x;
                primitive.rectangle[1] += emit->origin_y;
                primitive.gradient[0] += emit->origin_x;
                primitive.gradient[1] += emit->origin_y;
                primitive.gradient[2] += emit->origin_x;
                primitive.gradient[3] += emit->origin_y;
                if (_primitive_kind(primitive) == (uint32_t)_primitive_kind_t::quad)
                {
                    primitive.radii[0] += emit->origin_x;
                    primitive.radii[1] += emit->origin_y;
                    primitive.radii[2] += emit->origin_x;
                    primitive.radii[3] += emit->origin_y;
                    primitive.uv[0] += emit->origin_x;
                    primitive.uv[1] += emit->origin_y;
                    primitive.uv[2] += emit->origin_x;
                    primitive.uv[3] += emit->origin_y;
                }
            }
            _tag(&primitive, band, layer);
            if (!list_push(&builder->primitives, primitive))
            {
                _abandon(builder, "a buffer's record in the frame's");
            }
        }

        struct _local_tile_t // where a buffer's mask tile goes: through the same placing as every local record
        {
            _emit_t *emit;
            uint32_t band, layer;
        };

        static void _push_local_tile(void *user_data, const _primitive_t &tile)
        {
            const _local_tile_t *target = (const _local_tile_t *)user_data;
            _emit_local_record(target->emit, tile, target->band, target->layer);
        }

        // The area a frame shows of a buffer's record made at emission, in the buffer's own space: its clip and transform
        // mapped as every record's are (the one `_map_local_clip` a record has always had, memoized - no walk of its
        // own), the area worked out in the frame's space and brought back into the buffer's, less the element's origin
        // where no local transform carries the record. `*transform` is the frame's transform it is drawn under. False when
        // nothing is seen.
        static bool _emit_seen(_emit_t *emit, const _primitive_t &pending, uint32_t *transform, rectangle_t *seen)
        {
            uint32_t clip = _map_local_clip(emit, pending.header[1]);
            *transform = _map_local_transform(emit, pending.header[2]);
            if (!_seen_area(emit->builder, clip, *transform, seen))
            {
                return false;
            }
            if (!pending.header[2])
            {
                seen->x -= emit->origin_x;
                seen->y -= emit->origin_y;
            }
            return true;
        }

        // **A buffer's mask, made where it is placed**: the area seen (`_emit_seen`), and only the tiles
        // there made, at the level the transform asks, each placed as a local record.
        static void _emit_pending_mask(_emit_t *emit, const _primitive_t &pending, uint32_t band, uint32_t layer)
        {
            _builder_t *builder = emit->builder;
            const _pending_mask_t &mask = builder->local_masks.data[pending.header[3]];
            uint32_t transform = 0;
            rectangle_t seen = {};
            if (!_emit_seen(emit, pending, &transform, &seen))
            {
                return;
            }
            _local_tile_t target = {emit, band, layer};
            _mask_tiles(builder, mask, pending, seen, transform, _push_local_tile, &target);
        }

        // **A buffer's decoration, made where it is placed**: the area seen worked out as a mask's is, and
        // the run's places there made into the buffer's own chain - as `add_text` made the whole run, with its clip, its
        // transform, its opacity and its scale - then placed as every local record is, and the chain given back. So a
        // place made here is the record the whole line made at add, and the room it took is the frame's no longer.
        static void _emit_pending_decoration(_emit_t *emit, uint32_t local_index, _primitive_t pending, uint32_t band, uint32_t layer)
        {
            _builder_t *builder = emit->builder;
            _pending_decoration_t decoration = builder->local_decorations.data[pending.header[3]];
            uint32_t transform = 0;
            rectangle_t seen = {};
            if (!_emit_seen(emit, pending, &transform, &seen))
            {
                return;
            }
            uint32_t kept = builder->local_primitives.length;
            uint32_t kept_last = builder->locals.data[local_index].last;
            uint32_t kept_count = builder->locals.data[local_index].count;
            _sink_t sink = {};
            sink.builder = builder;
            sink.local = local_index;
            sink.clip = pending.header[1];
            sink.transform = pending.header[2];
            sink.opacity = decoration.opacity;
            sink.scale = decoration.scale;
            float64_t span_x = 1.0;
            float64_t span_y = 1.0;
            _record_spans(builder, transform, &span_x, &span_y);
            _make_decoration(&sink, decoration, seen, span_x);
            for (uint32_t index = kept; index < builder->local_primitives.length && !builder->abandoned; index++)
            {
                _emit_local_record(emit, builder->local_primitives.data[index], band, layer);
            }
            list_truncate(&builder->local_primitives, kept);
            list_truncate(&builder->local_next, kept);
            builder->local_next.data[kept_last] = 0;
            builder->locals.data[local_index].last = kept_last;
            builder->locals.data[local_index].count = kept_count;
        }

        static void _emit_local(_emit_t *emit, uint32_t local_index, uint32_t band, uint32_t layer)
        {
            _builder_t *builder = emit->builder;
            const _local_t *local = &builder->locals.data[local_index];
            for (uint32_t index = local->first; index && !builder->abandoned; index = builder->local_next.data[index])
            {
                const _primitive_t &primitive = builder->local_primitives.data[index];
                if (_primitive_kind(primitive) == (uint32_t)_primitive_kind_t::mask_pending)
                {
                    _emit_pending_mask(emit, primitive, band, layer);
                }
                else if (_primitive_kind(primitive) == (uint32_t)_primitive_kind_t::decoration_pending)
                {
                    _emit_pending_decoration(emit, local_index, primitive, band, layer); // takes the record by value: it grows the list this one is in
                }
                else
                {
                    _emit_local_record(emit, primitive, band, layer);
                }
            }
            for (uint32_t touched_index = 0; touched_index < emit->touched_clips.length; touched_index++)
            {
                emit->local_clip_map[emit->touched_clips.data[touched_index]] = 0;
            }
            for (uint32_t touched_index = 0; touched_index < emit->touched_transforms.length; touched_index++)
            {
                emit->local_transform_map[emit->touched_transforms.data[touched_index]] = 0;
            }
            list_clear(&emit->touched_clips);
            list_clear(&emit->touched_transforms);
        }

        // A text leaf's lines at the element's solved rectangle: the glyphs of each line as
        // glyph records sharing the leaf's paint (a gradient runs over the element), aligned
        // inside the content box, the baseline snapped; one lock per leaf.
        static void _emit_text(_emit_t *emit, uint32_t element_index, _sink_t *sink)
        {
            _builder_t *builder = emit->builder;
            const _element_t *element = &builder->elements.data[element_index];
            const _text_leaf_t *leaf = &builder->texts.data[element->text];
            if (!leaf->measured || leaf->line_count == 0 || leaf->paint.kind == paint_kind_t::unset)
            {
                return;
            }
            const box_t *box = &builder->boxes.data[element->box];
            float32_t scale = element->scale;
            float32_t left = element->rectangle.x + _render_length(box->padding.left, scale, 0.0f);
            float32_t top = element->rectangle.y + _render_length(box->padding.top, scale, 0.0f);
            float32_t content_width = element->rectangle.width - _render_length(box->padding.left, scale, 0.0f) - _render_length(box->padding.right, scale, 0.0f);
            pyco::text::glyph_quad_t *quads = allocate_array<pyco::text::glyph_quad_t>(allocator_temporary(), leaf->glyph_count ? leaf->glyph_count : 1);
            if (!quads)
            {
                _abandon(builder, "a text's quads"); // the main thread's temporary arena, asked as any room
                return;
            }
            // Where the reveal stops, in bytes, on a grapheme boundary. Counted here rather than
            // kept, because a reveal is for a line of dialogue and not for a document, and because
            // a count that outlived the frame would be one more thing to invalidate.
            uint32_t limit = (uint32_t)leaf->text.length;
            uint32_t fade = limit;
            if (leaf->reveal < 1.0f)
            {
                uint32_t total = 0;
                for (uint32_t offset = 0; offset < leaf->text.length;)
                {
                    offset = pyco::text::next_grapheme(leaf->text, offset);
                    total++;
                }
                // Both through the pixel boundary, held to the graphemes there are: a reveal below 0 shows
                // none, a fade past the text fades all of it, and one that is no number fades none.
                uint32_t shown = _bounded_count((float64_t)(leaf->reveal * (float32_t)total + 0.5f), 0, total);
                uint32_t soft = _bounded_count((float64_t)(leaf->reveal_fade + 0.5f), 0, total);
                uint32_t index = 0;
                limit = 0;
                fade = 0;
                for (uint32_t offset = 0; offset < leaf->text.length && index < shown;)
                {
                    if (index + soft == shown)
                    {
                        fade = offset;
                    }
                    offset = pyco::text::next_grapheme(leaf->text, offset);
                    index++;
                    limit = offset;
                }
                if (soft == 0 || fade > limit)
                {
                    fade = limit;
                }
            }
            bool whole = limit >= leaf->text.length;
            if (whole)
            {
                limit = UINT32_MAX; // a truncation's mark may carry the text's end as its cluster: drawn whole, it is drawn
                fade = UINT32_MAX;
            }
            // The lit runs' stops: every cluster the glyphs carry, sorted and distinct, in the frame's scratch.
            _text_lit_t lit = {};
            if (leaf->highlight_count && leaf->glyph_count)
            {
                uint32_t *stops = allocate_array<uint32_t>(allocator_temporary(), leaf->glyph_count);
                if (!stops)
                {
                    _abandon(builder, "a text's lit runs"); // the main thread's temporary arena, asked as the quads are
                    return;
                }
                for (uint32_t glyph_index = 0; glyph_index < leaf->glyph_count; glyph_index++)
                {
                    stops[glyph_index] = leaf->glyphs[glyph_index].cluster;
                }
                qsort(stops, leaf->glyph_count, sizeof(uint32_t), _cluster_compare);
                uint32_t distinct = 0;
                for (uint32_t stop_index = 0; stop_index < leaf->glyph_count; stop_index++)
                {
                    if (distinct == 0 || stops[stop_index] != stops[distinct - 1])
                    {
                        stops[distinct++] = stops[stop_index];
                    }
                }
                lit = {leaf->highlights, leaf->highlight_count, stops, distinct, (uint32_t)leaf->text.length, leaf->highlight};
            }
            for (uint32_t line_index = 0; line_index < leaf->line_count; line_index++)
            {
                const pyco::text::line_t &line = leaf->lines[line_index];
                float32_t baseline = floorf(top + line.top + line.ascent + 0.5f);
                vector2_t pen = {left + _aligned_x(leaf->align, content_width - line.width), baseline};
                if (whole && !lit.range_count)
                {
                    _push_line(sink, builder->state->text, leaf->glyphs + line.glyph_begin, line.glyph_end - line.glyph_begin, pen, leaf->paint, element->rectangle, quads);
                    continue;
                }
                _push_line_painted(sink, builder->state->text, leaf->glyphs + line.glyph_begin, line.glyph_end - line.glyph_begin, pen, leaf->paint, element->rectangle,
                                   quads, limit, fade, lit.range_count ? &lit : nullptr);
            }
        }

        // The thumbs of a scroll container's tracks, over its content: what the solve made of
        // the container says how long and where.
        static void _emit_thumbs(_emit_t *emit, uint32_t element, uint32_t clip, uint32_t transform, uint32_t band, uint32_t layer)
        {
            _builder_t *builder = emit->builder;
            const _scroll_result_t *result = nullptr;
            for (uint32_t scroll_index = 0; scroll_index < builder->scrolls.length; scroll_index++)
            {
                if (builder->scrolls.data[scroll_index].element == element)
                {
                    result = &builder->scrolls.data[scroll_index];
                }
            }
            if (!result)
            {
                return;
            }
            float32_t scale = builder->elements.data[element].scale; // the container's: its bars are its frame
            const theme_t *theme = &builder->state->theme;
            color_t color = theme->text_muted;
            color.a *= THUMB_ALPHA;
            _sink_t sink = {};
            sink.builder = builder;
            sink.clip = clip;
            sink.transform = transform;
            sink.band = band;
            sink.layer = layer;
            sink.opacity = _element_opacity(builder, element);
            sink.scale = scale;
            for (uint32_t child = builder->elements.data[element].first_child; child; child = builder->elements.data[child].next_sibling)
            {
                const _element_t *track = &builder->elements.data[child];
                if (!(track->flags & (ELEMENT_TRACK_X | ELEMENT_TRACK_Y)) || track->hidden)
                {
                    continue;
                }
                uint32_t axis = (track->flags & ELEMENT_TRACK_X) ? 0 : 1;
                float32_t content = result->content[axis];
                float32_t viewport = result->viewport[axis];
                if (content <= viewport || content <= 0.0f)
                {
                    continue;
                }
                float32_t track_start = axis == 0 ? track->rectangle.x : track->rectangle.y;
                float32_t track_length = axis == 0 ? track->rectangle.width : track->rectangle.height;
                float32_t thumb_length = clamp(track_length * viewport / content, minimum(THUMB_MINIMUM * scale, track_length), track_length);
                float32_t travel = track_length - thumb_length;
                float32_t thumb_start = track_start + travel * clamp(result->offset[axis] / (content - viewport), 0.0f, 1.0f);
                float32_t inset = THUMB_INSET * scale;
                rectangle_t thumb;
                if (axis == 0)
                {
                    thumb = {thumb_start, track->rectangle.y + inset, thumb_length, maximum(track->rectangle.height - 2.0f * inset, 0.0f)};
                }
                else
                {
                    thumb = {track->rectangle.x + inset, thumb_start, maximum(track->rectangle.width - 2.0f * inset, 0.0f), thumb_length};
                }
                style_t style = {};
                style.fill = solid(color);
                style.corner_radius = corners(minimum(thumb.width, thumb.height) * 0.5f / scale);
                _emit_style_rect(&sink, thumb, style);
                if (!list_push(&builder->thumbs, {child, thumb})) // what the next frame classifies a press on the track against
                {
                    _abandon(builder, "a scroll thumb's record");
                    return;
                }
            }
        }

        // The keyboard focus ring, drawn last inside its layer so nothing the item declared can
        // cover it, just outside the item's own rectangle and following its rounding. Only for
        // focus that arrived by keyboard: a click never shows one, which is what every theme
        // setting focus_ring_width to 0 was working around.
        // A floating root's pointer at its anchor. The core draws it because only the solve knows
        // the two numbers it needs - the side the placement resolved to after a flip, and where
        // the anchor's middle fell along that edge once the sheet was clamped into the window.
        //
        // Two primitives, in this order for one reason: the fill is opaque and its base is pushed
        // *inside* the sheet, so it covers the segment of the sheet's own border that would
        // otherwise run straight across the arrow's mouth; the outline is then stroked along the
        // two edges that show, and meets the sheet's border at the base. Drawing it under the
        // sheet instead leaves that line across the mouth, and drawing no outline at all loses
        // the arrow entirely on the light presets, where `background_raised` is the page color
        // and the border is the only thing separating a floating sheet from the page.
        static void _emit_arrow(_emit_t *emit, uint32_t element, uint32_t clip, uint32_t transform, uint32_t band, uint32_t layer)
        {
            _builder_t *builder = emit->builder;
            const _arrow_result_t *arrow = nullptr;
            for (uint32_t index = 0; index < builder->arrows.length; index++)
            {
                if (builder->arrows.data[index].element == element)
                {
                    arrow = &builder->arrows.data[index];
                }
            }
            if (!arrow || arrow->size <= 0.0f)
            {
                return;
            }
            const _element_t *record = &builder->elements.data[element];
            const box_t *box = record->box ? &builder->boxes.data[record->box] : nullptr;
            if (!box || box->style.fill.kind == paint_kind_t::unset)
            {
                return; // nothing to point with: an arrow is the sheet's own fill reaching out
            }
            rectangle_t sheet = record->rectangle;
            float32_t size = arrow->size;
            float32_t scale = record->scale; // the root's: the window's unless the root says a zoom
            float32_t radii[4] = {};
            _corner_radii(box->style.corner_radius, scale, sheet, radii);
            float32_t corner = maximum(maximum(radii[0], radii[1]), maximum(radii[2], radii[3]));
            bool vertical = arrow->side == side_t::below || arrow->side == side_t::above;
            // Clear of the rounded corners and with its own base inside the straight run: an
            // arrow growing out of a curve has no edge to sit on.
            float32_t low = (vertical ? sheet.x : sheet.y) + corner + size;
            float32_t high = (vertical ? sheet.x + sheet.width : sheet.y + sheet.height) - corner - size;
            if (high < low)
            {
                return; // a sheet too small to carry one
            }
            float32_t center = clamp(arrow->center, low, high);
            float32_t border_width = _render_length(box->style.border_width, scale, scale);
            float32_t inside = border_width + scale; // far enough in to cover the sheet's own border line

            // the tip, and the two ends of the base - the base on the sheet's edge for the
            // outline, pushed `inside` for the fill
            vector2_t tip = {}, base_first = {}, base_second = {}, fill_first = {}, fill_second = {};
            if (arrow->side == side_t::below) // the sheet is below its anchor: the arrow points up
            {
                tip = {center, sheet.y - size};
                base_first = {center - size, sheet.y};
                base_second = {center + size, sheet.y};
                fill_first = {base_first.x, sheet.y + inside};
                fill_second = {base_second.x, sheet.y + inside};
            }
            else if (arrow->side == side_t::above)
            {
                float32_t edge = sheet.y + sheet.height;
                tip = {center, edge + size};
                base_first = {center - size, edge};
                base_second = {center + size, edge};
                fill_first = {base_first.x, edge - inside};
                fill_second = {base_second.x, edge - inside};
            }
            else if (arrow->side == side_t::right) // the sheet is right of its anchor: it points left
            {
                tip = {sheet.x - size, center};
                base_first = {sheet.x, center - size};
                base_second = {sheet.x, center + size};
                fill_first = {sheet.x + inside, base_first.y};
                fill_second = {sheet.x + inside, base_second.y};
            }
            else
            {
                float32_t edge = sheet.x + sheet.width;
                tip = {edge + size, center};
                base_first = {edge, center - size};
                base_second = {edge, center + size};
                fill_first = {edge - inside, base_first.y};
                fill_second = {edge - inside, base_second.y};
            }

            _sink_t sink = {};
            sink.builder = builder;
            sink.clip = clip;
            sink.transform = transform;
            sink.band = band;
            sink.layer = layer;
            sink.opacity = _element_opacity(builder, element);
            sink.scale = scale;

            // The mask is cached by the path's hash, so the handful of shapes an app's tooltips
            // come in are rasterised once between them however many are shown.
            shapes::path_t path = {};
            shapes::path_init(&path, allocator_temporary());
            shapes::move_to(&path, {fill_first.x / scale, fill_first.y / scale});
            shapes::line_to(&path, {tip.x / scale, tip.y / scale});
            shapes::line_to(&path, {fill_second.x / scale, fill_second.y / scale});
            shapes::line_to(&path, {fill_first.x / scale, fill_first.y / scale});
            _emit_path(&sink, builder, path, box->style.fill, shapes::fill_rule_t::nonzero, scale);
            shapes::path_free(&path);

            if (box->style.border.kind != paint_kind_t::unset && border_width > 0.0f)
            {
                vector2_t outline[3] = {base_first, tip, base_second};
                stroke_t stroke = {};
                stroke.paint = box->style.border;
                stroke.join = shapes::join_t::miter;
                stroke.miter_limit = 8.0f; // a 90-degree tip: the default limit would cut it flat
                rectangle_t bounds = {minimum(minimum(base_first.x, tip.x), base_second.x), minimum(minimum(base_first.y, tip.y), base_second.y),
                                      fabsf(base_second.x - base_first.x) + size, fabsf(base_second.y - base_first.y) + size};
                _stroke_pixels(&sink, outline, 3, bounds, stroke, border_width, false, QUAD_FEATHER);
            }
        }

        static void _emit_focus_ring(_emit_t *emit, uint32_t element, uint32_t clip, uint32_t transform, uint32_t band, uint32_t layer)
        {
            _builder_t *builder = emit->builder;
            const theme_t *theme = &builder->state->theme;
            const _element_t *record = &builder->elements.data[element];
            float32_t width = theme->focus_ring_width * record->scale;
            if (width <= 0.0f || theme->focus_ring.a <= 0.0f)
            {
                return;
            }
            const box_t *box = record->box ? &builder->boxes.data[record->box] : nullptr;
            float32_t radii[4] = {};
            if (box)
            {
                _corner_radii(box->style.corner_radius, record->scale, record->rectangle, radii);
            }
            _sink_t sink = {};
            sink.builder = builder;
            sink.clip = clip;
            sink.transform = transform;
            sink.band = band;
            sink.layer = layer;
            sink.opacity = _element_opacity(builder, element);
            sink.scale = record->scale;
            rectangle_t ring = {record->rectangle.x - width, record->rectangle.y - width, record->rectangle.width + 2.0f * width, record->rectangle.height + 2.0f * width};
            _primitive_t *primitive = _push_primitive(&sink, _primitive_kind_t::rect, 0);
            if (!primitive)
            {
                return; // abandoned, and said
            }
            _set_rectangle(primitive, ring);
            for (uint32_t corner = 0; corner < 4; corner++)
            {
                primitive->radii[corner] = radii[corner] > 0.0f ? radii[corner] + width : 0.0f;
            }
            style_t style = {};
            style.border = solid(theme->focus_ring);
            _set_border(primitive, style, width, sink.opacity);
        }

        // **The drop highlight**: what says "here" on the item that takes the payload
        // drag under the pointer - an `accent` border `focus_ring_width` wide and an `accent` wash
        // at DROP_HIGHLIGHT_WASH over its content. The border is **inside** the rectangle: a ring
        // outside it is clipped away by any container the target fills, which is what a focus
        // ring round a code view taught, and a drop target is as often as not a whole pane.
        // Emitted after the element's own subtree and its own scrollbar thumbs, so it is over
        // everything inside the target's rectangle - the border runs unbroken across a thumb at
        // the far edge - and under whatever is drawn after it: a later sibling, and the thumbs of
        // the container the target is in. One target at a time, so one highlight; an item that
        // says "here" its own way asks for `no_drop_highlight`.
        static void _emit_drop_highlight(_emit_t *emit, uint32_t element, uint32_t clip, uint32_t transform, uint32_t band, uint32_t layer)
        {
            _builder_t *builder = emit->builder;
            const theme_t *theme = &builder->state->theme;
            const _element_t *record = &builder->elements.data[element];
            const box_t *box = record->box ? &builder->boxes.data[record->box] : nullptr;
            _sink_t sink = {};
            sink.builder = builder;
            sink.clip = clip;
            sink.transform = transform;
            sink.band = band;
            sink.layer = layer;
            sink.opacity = _element_opacity(builder, element);
            sink.scale = record->scale; // the target's: its border is in its own points
            style_t style = {};
            color_t wash = theme->accent;
            wash.a *= DROP_HIGHLIGHT_WASH;
            style.fill = solid(wash);
            style.border = solid(theme->accent);
            style.border_width = points(theme->focus_ring_width);
            if (box)
            {
                style.corner_radius = box->style.corner_radius;
            }
            _emit_style_rect(&sink, record->rectangle, style);
        }

        // An element's subtree has been walked: its scrollbar thumbs and its arrow go over what it
        // holds, and then - when it is the item taking the drag - the drop highlight over all of
        // that. One function for the two places a subtree closes, so they cannot disagree about
        // the order.
        static void _emit_close(_emit_t *emit, const _emit_open_t &closed, uint32_t band, uint32_t layer, _lit_t *lit)
        {
            _emit_thumbs(emit, closed.element, closed.clip, closed.transform, band, layer);
            _emit_arrow(emit, closed.element, closed.clip, closed.transform, band, layer);
            if (lit->pending && lit->element == closed.element)
            {
                _emit_drop_highlight(emit, lit->element, lit->clip, lit->transform, band, layer);
                lit->pending = false;
            }
        }

        // A modal dims everything under it with the theme's shadow token, in its own layer and
        // before its tree, so the dimmer is under the modal and over everything else.
        // `opacity` is the modal root's own, which is where its entrance and its exit live. The
        // wash is emitted here rather than inside the layer's tree - a dimmer that were an
        // element of the sheet's would move with anything that moved the sheet - so it takes no
        // part in the tree's opacity fold and has to be handed the number. It was once a flat 1:
        // the sheet faded correctly under a wash that did not, and the wash is the
        // whole window, so a dismissal read as instant however carefully the sheet went.
        static void _emit_dimmer(_emit_t *emit, uint32_t clip, uint32_t band, uint32_t layer, float32_t opacity)
        {
            _builder_t *builder = emit->builder;
            const theme_t *theme = &builder->state->theme;
            if (theme->shadow.a <= 0.0f || opacity <= 0.0f)
            {
                return;
            }
            _sink_t sink = {};
            sink.builder = builder;
            sink.clip = clip;
            sink.band = band;
            sink.layer = layer;
            sink.opacity = opacity;
            sink.scale = builder->scale; // the window's
            style_t style = {};
            style.fill = solid(theme->shadow);
            _emit_style_rect(&sink, {0.0f, 0.0f, floorf(builder->state->size.x * builder->scale + 0.5f), floorf(builder->state->size.y * builder->scale + 0.5f)}, style);
        }

        // Where each element's subtree ends in a root's walk segment: the first later position
        // no deeper than it.
        struct _ring_t // a focus ring waiting to be drawn: the element, and the clip and transform it sits under
        {
            uint32_t element;
            uint32_t clip;
            uint32_t transform;
        };

        static void _subtree_ends(_emit_t *emit, const uint32_t *walk, uint32_t begin, uint32_t end, uint32_t *ends)
        {
            _builder_t *builder = emit->builder;
            list_t<uint32_t> open = {};
            list_init(&open, &builder->allocator, 32);
            for (uint32_t position = begin; position < end; position++)
            {
                uint32_t depth = builder->elements.data[walk[position]].depth;
                while (open.length && builder->elements.data[walk[*list_last(&open)]].depth >= depth)
                {
                    ends[list_pop(&open)] = position;
                }
                if (!list_push(&open, position))
                {
                    _abandon(builder, "a subtree's ends"); // the caller stops: no element is emitted past a refused walk
                    return;
                }
            }
            while (open.length)
            {
                ends[list_pop(&open)] = end;
            }
        }

        // **The emission stops at a refusal**: its records, maps and walks are had first, and
        // every room met on the way - a record, a clip, a transform, a gradient, a text's quads, a ring, a mask, a
        // thumb - abandons the frame and ends the walk. `end` asks at its return, so a buffer short of anything is
        // never drawn.
        void _emit_frame(_builder_t *builder)
        {
            _context_t *state = builder->state;
            _emit_t emit = {};
            emit.builder = builder;
            uint32_t root_count = builder->roots.length;
            // The records' room is a hint, its answer let go: every push answers its own room (`_push_primitive`, the
            // local records' copy in `_emit_local`), so a refusal here costs nothing a later push won't say.
            list_reserve(&builder->primitives, builder->local_primitives.length + builder->elements.length);
            emit.local_clip_map = allocate_array<uint32_t>(&builder->allocator, builder->local_clips.length);
            emit.local_transform_map = allocate_array<uint32_t>(&builder->allocator, builder->local_transforms.length);
            uint32_t *ends = allocate_array<uint32_t>(&builder->allocator, builder->walk_count);
            uint32_t *draw_order = allocate_array<uint32_t>(&builder->allocator, root_count);
            if (!list_reserve(&builder->clips, 16) || !list_reserve(&builder->transforms, 8) || !emit.local_clip_map ||
                !emit.local_transform_map || !ends || !draw_order)
            {
                _abandon(builder, "the frame's records");
                return;
            }
            list_push_reserved(&builder->clips) = {};
            list_push_reserved(&builder->transforms) = _transform_record(shapes::transform_identity());
            list_init(&emit.touched_clips, &builder->allocator, 8);
            list_init(&emit.touched_transforms, &builder->allocator, 8);
            float32_t window_width = floorf(state->size.x * builder->scale + 0.5f);
            float32_t window_height = floorf(state->size.y * builder->scale + 0.5f);
            emit.window_clip = _push_clip(builder, {0.0f, 0.0f, window_width, window_height}, nullptr, 0, 0);

            // pushes left open on a local buffer: closed for the caller, with a diagnostic
            for (uint32_t local_index = 1; local_index < builder->locals.length; local_index++)
            {
                _local_t *local = &builder->locals.data[local_index];
                if (local->clip || local->transform)
                {
                    _diagnose(builder, diagnostic_kind_t::unbalanced, local->element, "\"%s\": a clip or transform pushed on its render buffer was never popped; closed", local->element ? builder->elements.data[local->element].name : "overlay");
                    local->clip = 0;
                    local->transform = 0;
                }
            }

            list_t<_emit_open_t> stack = {};
            list_init(&stack, &builder->allocator, 32);
            list_t<_ring_t> rings = {}; // the focus rings of one root, drawn after its content
            list_init(&rings, &builder->allocator, 8);
            // The roots in layer order, which is painter's order: the frame, then popups, menus
            // and modals in open order, then tooltips, then overlays (layers.cpp decides it).
            for (uint32_t root_index = 0; root_index < root_count; root_index++)
            {
                draw_order[root_index] = root_index; // the layer numbers are a permutation of the roots (_layers_order, which ran just above): this is it until they say otherwise
            }
            for (uint32_t root_index = 0; root_index < root_count; root_index++)
            {
                uint32_t number = builder->root_layers.data[root_index].layer_number;
                PYCO_ASSERT(number < root_count);
                draw_order[number] = root_index;
            }
            uint64_t focused = builder->state->interaction.show_focus ? builder->state->interaction.focused : 0;
            // The item that takes the payload drag under the pointer, as this frame's resolve found
            // it: one id, so at most one element in the frame - highlighted where it is emitted
            // when it holds nothing, and otherwise remembered until its subtree closes.
            uint64_t drop_over = builder->state->interaction.drag.over;
            // ... and what lights for it: the item itself, or the element it names in its place - this frame's
            // word, read from this frame's declaration of the item, so a frame that changes its mind lights by the new
            // one. `no_drop_highlight` wins; a name no element of the frame has lights nothing.
            uint64_t drop_lit = 0;
            if (drop_over)
            {
                uint32_t over = _id_set_find(&builder->ids, drop_over);
                const _element_t *over_element = over && over < builder->elements.length ? &builder->elements.data[over] : nullptr;
                if (over_element && over_element->item && !builder->items.data[over_element->item].options.no_drop_highlight)
                {
                    uint64_t named = builder->items.data[over_element->item].options.drop_highlight;
                    drop_lit = named ? named : drop_over;
                }
            }
            _lit_t lit = {};
            for (uint32_t draw_index = 0; draw_index < root_count && !builder->abandoned; draw_index++)
            {
                uint32_t root_index = draw_order[draw_index];
                const _root_layer_t *root_layer = &builder->root_layers.data[root_index];
                // the band's index: log2 of its bit. The inspector has one of its own, so an app
                // drawing between bands can leave it out - or draw only it, over a frame it
                // rendered itself.
                uint32_t band = root_layer->inspector ? 3 : (root_index == 0 ? 0 : (root_layer->kind == layer_kind_t::overlay ? 2 : 1));
                uint32_t layer = root_layer->layer_number;
                uint32_t begin = builder->root_walks.data[root_index];
                uint32_t end = builder->root_walks.data[root_index + 1];
                if (root_index && root_layer->kind == layer_kind_t::modal && !root_layer->inspector && begin < end)
                {
                    // The inspector's picker is a press catcher, not a dialog: it dims nothing.
                    // The opacity is the layer root's - the first element of its own walk - so
                    // the wash arrives and leaves with the sheet it belongs to.
                    _emit_dimmer(&emit, emit.window_clip, band, layer, _element_opacity(builder, builder->preorder[begin]));
                }
                list_clear(&rings);
                _subtree_ends(&emit, builder->preorder, begin, end, ends);
                list_clear(&stack);
                uint32_t position = begin;
                while (position < end && !builder->abandoned)
                {
                    while (stack.length && list_last(&stack)->end <= position)
                    {
                        _emit_close(&emit, list_pop(&stack), band, layer, &lit);
                    }
                    uint32_t index = builder->preorder[position];
                    const _element_t *element = &builder->elements.data[index];
                    if (element->hidden)
                    {
                        position = ends[position];
                        continue;
                    }
                    uint32_t own_clip = stack.length ? list_last(&stack)->clip : emit.window_clip;
                    uint32_t own_transform = stack.length ? list_last(&stack)->transform : 0;
                    uint32_t child_clip = own_clip;
                    uint32_t child_transform = own_transform;
                    const box_t *box = element->box ? &builder->boxes.data[element->box] : nullptr;
                    float32_t radii[4] = {};
                    if (box)
                    {
                        _corner_radii(box->style.corner_radius, element->scale, element->rectangle, radii);
                        if ((element->flags & ELEMENT_TRANSFORM_ROOT) && box->transform)
                        {
                            shapes::transform_t affine = shapes::transform_multiply(_box_affine(*box->transform, element->scale), shapes::transform_translate({element->rectangle.x, element->rectangle.y}));
                            affine = shapes::transform_multiply(affine, _affine_of(builder->transforms.data[own_transform]));
                            child_transform = _push_transform(builder, affine);
                        }
                        if (_box_overflow(box) != overflow_t::visible || (element->flags & ELEMENT_VIRTUAL))
                        {
                            child_clip = _emit_child_clip(&emit, element->rectangle, radii, own_transform, own_clip);
                        }
                        // the element's own rect
                        _sink_t sink = {};
                        sink.builder = builder;
                        sink.clip = own_clip;
                        sink.transform = own_transform;
                        sink.band = band;
                        sink.layer = layer;
                        sink.opacity = _element_opacity(builder, index);
                        sink.scale = element->scale;
                        _emit_style_rect(&sink, element->rectangle, box->style);
                        if (element->text)
                        {
                            _emit_text(&emit, index, &sink);
                        }
                    }
                    // The ring shows for keyboard focus, and for a scope that forces `focused`:
                    // a gallery or a screenshot has no keyboard to focus with, and drawing as
                    // focused without the ring is not drawing as focused. Several elements can
                    // ask for one in the same root, so they are collected and drawn after the
                    // root's content - a ring must never be covered by a later sibling.
                    if (element->item && !builder->items.data[element->item].options.no_focus_ring &&
                        ((focused && element->id == focused) || _own_scope(builder->scopes.data[element->scope], box).forced_state == control_state_t::focused))
                    {
                        if (!list_push(&rings, {index, own_clip, own_transform}))
                        {
                            _abandon(builder, "a focus ring's record");
                        }
                    }
                    if (element->render_local)
                    {
                        // An element that clips its children clips its own drawing as well: what
                        // a control records into its buffer is that element's content, and a text
                        // field's scrolled line has to stop at its edge exactly as a child would.
                        // Taking the clip from `overflow` rather than from a rectangle the
                        // component passes in is also the only exact answer - the size it was
                        // given is not known where the drawing is recorded.
                        emit.own_clip = child_clip;
                        emit.own_transform = own_transform;
                        emit.origin_x = element->rectangle.x;
                        emit.origin_y = element->rectangle.y;
                        _emit_local(&emit, element->render_local, band, layer);
                    }
                    bool lights = drop_lit && element->id == drop_lit;
                    if (lights && !element->first_child)
                    {
                        _emit_drop_highlight(&emit, index, own_clip, own_transform, band, layer); // it holds nothing: there is no subtree to wait for
                    }
                    else if (lights)
                    {
                        lit = {true, index, own_clip, own_transform};
                    }
                    if (element->first_child && !list_push(&stack, {index, child_clip, child_transform, ends[position]}))
                    {
                        _abandon(builder, "the emission's open subtrees");
                    }
                    position++;
                }
                while (stack.length && !builder->abandoned)
                {
                    _emit_close(&emit, list_pop(&stack), band, layer, &lit);
                }
                for (uint32_t ring = 0; ring < rings.length && !builder->abandoned; ring++)
                {
                    _emit_focus_ring(&emit, rings.data[ring].element, rings.data[ring].clip, rings.data[ring].transform, band, layer);
                }
            }

            // the overlay buffers: above every layer, in window pixels
            for (uint32_t local_index = 1; local_index < builder->locals.length && !builder->abandoned; local_index++)
            {
                if (builder->locals.data[local_index].element != OVERLAY_ELEMENT)
                {
                    continue;
                }
                emit.own_clip = emit.window_clip;
                emit.own_transform = 0;
                emit.origin_x = 0.0f;
                emit.origin_y = 0.0f;
                _emit_local(&emit, local_index, 2, root_count);
            }
        }
    } // namespace ui
} // namespace pyco
