// render_software.cpp - the ui core's software renderer: the frame's
// buffer rasterised through shapes into the context's surface - rectangles with radii as
// paths (exact coverage), borders as rings, shadows by the analytic rounded-box formula the
// gpu shader evaluates too, gradients per pixel, images by blit (a tiled fit repeats the
// region, nine slices arrive as nine records, as on the gpu), glyphs and masks from the
// atlas's CPU pages, every clip in the chain by signed distance, transforms by transforming
// the paths and inverse-mapping the samples. present hands the surface to the window
// through SDL's software renderer as one texture per frame; without a window it only
// rasterises, and screenshot saves what the next present produces.

#include "internal.h"
#include <math.h> // floorf, ceilf, sqrtf, expf, fabsf

namespace pyco
{
    namespace ui
    {
        constexpr float32_t BEZIER_CIRCLE = 0.5522847498f;       // the cubic control distance that fits a quarter circle
        constexpr float32_t SHADOW_SIGMA_PER_BLUR = 1.0f / 3.0f; // a shadow fades over `blur` pixels: three sigmas
        constexpr float32_t MINIMUM_SIGMA = 0.001f;
        constexpr float32_t SHADOW_REACH = 3.0f; // sigmas beyond the box the shadow is evaluated over
        constexpr uint32_t SHADOW_SAMPLES = 4;   // a count: a float made a count goes through the pixel boundary, a constant need not

        // ---- geometry helpers ----------------------------------------------------------------

        static shapes::transform_t _record_affine(const _transform_t &record)
        {
            return {record.forward[0], record.forward[1], record.forward[2], record.forward[3], record.forward[4], record.forward[5]};
        }

        static shapes::transform_t _record_inverse(const _transform_t &record)
        {
            return {record.inverse[0], record.inverse[1], record.inverse[2], record.inverse[3], record.inverse[4], record.inverse[5]};
        }

        static bool _identity(const shapes::transform_t &transform)
        {
            return transform.a == 1.0f && transform.b == 0.0f && transform.c == 0.0f && transform.d == 1.0f && transform.e == 0.0f && transform.f == 0.0f;
        }

        static rectangle_t _primitive_rectangle(const _primitive_t &primitive)
        {
            return {primitive.rectangle[0], primitive.rectangle[1], primitive.rectangle[2], primitive.rectangle[3]};
        }

        static color_t _unpack_color(uint32_t packed)
        {
            return {(float32_t)(packed & 0xffu) / 255.0f, (float32_t)((packed >> 8) & 0xffu) / 255.0f, (float32_t)((packed >> 16) & 0xffu) / 255.0f, (float32_t)(packed >> 24) / 255.0f};
        }

        // A rectangle's extent on the surface under a transform: the box of its corners, grown
        // by `margin` in the rectangle's own units, clipped to the surface. False when empty.
        struct _box_t
        {
            int32_t left, top, right, bottom; // pixel columns and rows, right and bottom exclusive
        };

        static bool _surface_box(const shapes::surface_t *surface, rectangle_t rectangle, float32_t margin, const shapes::transform_t &transform, _box_t *box)
        {
            vector2_t corners[4] = {{rectangle.x - margin, rectangle.y - margin}, {rectangle.x + rectangle.width + margin, rectangle.y - margin}, {rectangle.x - margin, rectangle.y + rectangle.height + margin}, {rectangle.x + rectangle.width + margin, rectangle.y + rectangle.height + margin}};
            float32_t left = 1.0e30f;
            float32_t top = 1.0e30f;
            float32_t right = -1.0e30f;
            float32_t bottom = -1.0e30f;
            for (uint32_t corner_index = 0; corner_index < 4; corner_index++)
            {
                vector2_t corner = shapes::transform_point(transform, corners[corner_index]);
                left = minimum(left, corner.x);
                top = minimum(top, corner.y);
                right = maximum(right, corner.x);
                bottom = maximum(bottom, corner.y);
            }
            // Through the pixel boundary: a corner past 2^31 - a zoom, a scroll - is the surface's edge, and a
            // corner that is no number is no box. `minimum` answers a NaN by operand order, so a NaN corner is the seed's
            // answer until a finite corner replaces it, and a NaN left standing makes the span false.
            return _pixel_span(left, right, (int32_t)surface->width, &box->left, &box->right) && _pixel_span(top, bottom, (int32_t)surface->height, &box->top, &box->bottom);
        }

        // A rounded rectangle with a radius per corner, wound clockwise on screen.
        static void _rounded_rectangle(shapes::path_t *path, rectangle_t rectangle, const float32_t radii[4])
        {
            float32_t left = rectangle.x;
            float32_t top = rectangle.y;
            float32_t right = rectangle.x + rectangle.width;
            float32_t bottom = rectangle.y + rectangle.height;
            float32_t limit = minimum(rectangle.width, rectangle.height) * 0.5f;
            float32_t top_left = clamp(radii[0], 0.0f, limit);
            float32_t top_right = clamp(radii[1], 0.0f, limit);
            float32_t bottom_right = clamp(radii[2], 0.0f, limit);
            float32_t bottom_left = clamp(radii[3], 0.0f, limit);
            shapes::move_to(path, {left + top_left, top});
            shapes::line_to(path, {right - top_right, top});
            if (top_right > 0.0f)
            {
                shapes::cubic_to(path, {right - top_right + top_right * BEZIER_CIRCLE, top}, {right, top + top_right - top_right * BEZIER_CIRCLE}, {right, top + top_right});
            }
            shapes::line_to(path, {right, bottom - bottom_right});
            if (bottom_right > 0.0f)
            {
                shapes::cubic_to(path, {right, bottom - bottom_right + bottom_right * BEZIER_CIRCLE}, {right - bottom_right + bottom_right * BEZIER_CIRCLE, bottom}, {right - bottom_right, bottom});
            }
            shapes::line_to(path, {left + bottom_left, bottom});
            if (bottom_left > 0.0f)
            {
                shapes::cubic_to(path, {left + bottom_left - bottom_left * BEZIER_CIRCLE, bottom}, {left, bottom - bottom_left + bottom_left * BEZIER_CIRCLE}, {left, bottom - bottom_left});
            }
            shapes::line_to(path, {left, top + top_left});
            if (top_left > 0.0f)
            {
                shapes::cubic_to(path, {left, top + top_left - top_left * BEZIER_CIRCLE}, {left + top_left - top_left * BEZIER_CIRCLE, top}, {left + top_left, top});
            }
            shapes::close(path);
        }

        // The signed distance to a rounded rectangle's edge, negative inside, with the radius of
        // the corner the point is nearest to (top-left, top-right, bottom-right, bottom-left).
        static float32_t _rounded_box_distance(vector2_t point, rectangle_t rectangle, const float32_t radii[4])
        {
            vector2_t center = {rectangle.x + rectangle.width * 0.5f, rectangle.y + rectangle.height * 0.5f};
            vector2_t half = {rectangle.width * 0.5f, rectangle.height * 0.5f};
            vector2_t local = {point.x - center.x, point.y - center.y};
            float32_t radius = local.x < 0.0f ? (local.y < 0.0f ? radii[0] : radii[3]) : (local.y < 0.0f ? radii[1] : radii[2]);
            float32_t limit = minimum(half.x, half.y);
            radius = clamp(radius, 0.0f, limit);
            vector2_t q = {fabsf(local.x) - half.x + radius, fabsf(local.y) - half.y + radius};
            float32_t outside = sqrtf(maximum(q.x, 0.0f) * maximum(q.x, 0.0f) + maximum(q.y, 0.0f) * maximum(q.y, 0.0f));
            return outside + minimum(maximum(q.x, q.y), 0.0f) - radius;
        }

        // Evan Wallace's analytic rounded-box shadow: the box's coverage convolved with a
        // Gaussian, integrated exactly along x and sampled along y. The shader does the same.
        static float32_t _erf(float32_t x)
        {
            float32_t sign = x < 0.0f ? -1.0f : 1.0f;
            float32_t a = fabsf(x);
            float32_t t = 1.0f + (0.278393f + (0.230389f + 0.078108f * (a * a)) * a) * a;
            t *= t;
            return sign - sign / (t * t);
        }

        static float32_t _gaussian(float32_t x, float32_t sigma)
        {
            return expf(-(x * x) / (2.0f * sigma * sigma)) / (sqrtf(2.0f * PI) * sigma);
        }

        static float32_t _shadow_x(float32_t x, float32_t y, float32_t sigma, float32_t corner, vector2_t half)
        {
            float32_t delta = minimum(half.y - corner - fabsf(y), 0.0f);
            float32_t curved = half.x - corner + sqrtf(maximum(0.0f, corner * corner - delta * delta));
            float32_t scale = sqrtf(0.5f) / sigma;
            float32_t low = 0.5f + 0.5f * _erf((x - curved) * scale);
            float32_t high = 0.5f + 0.5f * _erf((x + curved) * scale);
            return high - low;
        }

        static float32_t _box_shadow(vector2_t point, rectangle_t rectangle, float32_t sigma, float32_t corner)
        {
            vector2_t center = {rectangle.x + rectangle.width * 0.5f, rectangle.y + rectangle.height * 0.5f};
            vector2_t half = {rectangle.width * 0.5f, rectangle.height * 0.5f};
            point = {point.x - center.x, point.y - center.y};
            float32_t low = point.y - half.y;
            float32_t high = point.y + half.y;
            float32_t start = clamp(-SHADOW_REACH * sigma, low, high);
            float32_t end = clamp(SHADOW_REACH * sigma, low, high);
            float32_t step = (end - start) / (float32_t)SHADOW_SAMPLES;
            float32_t y = start + step * 0.5f;
            float32_t value = 0.0f;
            for (uint32_t sample_index = 0; sample_index < SHADOW_SAMPLES; sample_index++)
            {
                value += _shadow_x(point.x, point.y - y, sigma, corner, half) * _gaussian(y, sigma) * step;
                y += step;
            }
            return clamp(value, 0.0f, 1.0f);
        }

        // ---- the raster --------------------------------------------------------------------

        struct _raster_t
        {
            _context_t *state;
            const _frame_t *frame;
            shapes::surface_t *surface;
            shapes::path_t path;  // reused per primitive
            shapes::path_t inner; // a border's inner outline
            shapes::mask_t mask;  // one surface-sized coverage buffer, viewed as a box-sized mask per primitive
            allocator_t *scratch;
            bool refused; // a path's room or a fill's was refused: the image is short, and is not shown
        };

        // The mask over a box: the shared coverage buffer, cleared, with the box's dimensions.
        static shapes::mask_t _box_mask(_raster_t *raster, const _box_t &box)
        {
            shapes::mask_t view = {};
            view.width = (uint32_t)(box.right - box.left);
            view.height = (uint32_t)(box.bottom - box.top);
            view.coverage = raster->mask.coverage;
            memset(view.coverage, 0, (size_t)view.width * view.height);
            return view;
        }

        // Every clip of a chain, multiplied into the mask by signed distance in the clip's own
        // space; a plain window-space clip that holds the whole box costs nothing.
        static void _apply_clips(_raster_t *raster, shapes::mask_t *mask, const _box_t &box, uint32_t clip_index)
        {
            const _frame_t *frame = raster->frame;
            for (uint32_t depth = 0; depth < MAXIMUM_CLIP_CHAIN && clip_index && clip_index < frame->clip_count; depth++)
            {
                const _clip_t *clip = &frame->clips[clip_index];
                rectangle_t rectangle = {clip->rectangle[0], clip->rectangle[1], clip->rectangle[2], clip->rectangle[3]};
                bool rounded = clip->radii[0] > 0.0f || clip->radii[1] > 0.0f || clip->radii[2] > 0.0f || clip->radii[3] > 0.0f;
                shapes::transform_t inverse = _record_inverse(frame->transforms[clip->transform]);
                bool plain = clip->transform == 0 && !rounded;
                if (plain && rectangle.x <= (float32_t)box.left && rectangle.y <= (float32_t)box.top && rectangle.x + rectangle.width >= (float32_t)box.right && rectangle.y + rectangle.height >= (float32_t)box.bottom)
                {
                    clip_index = clip->parent;
                    continue;
                }
                for (int32_t row = box.top; row < box.bottom; row++)
                {
                    uint8_t *coverage = mask->coverage + (size_t)(row - box.top) * mask->width;
                    for (int32_t column = box.left; column < box.right; column++)
                    {
                        uint8_t *value = &coverage[column - box.left];
                        if (!*value)
                        {
                            continue;
                        }
                        vector2_t point = {(float32_t)column + 0.5f, (float32_t)row + 0.5f};
                        if (clip->transform)
                        {
                            point = shapes::transform_point(inverse, point);
                        }
                        float32_t distance = _rounded_box_distance(point, rectangle, clip->radii);
                        float32_t factor = clamp(0.5f - distance, 0.0f, 1.0f);
                        int64_t covered = 0; // a factor that is no number covers nothing
                        float_to_integer((float64_t)((float32_t)*value * factor + 0.5f), 0, 255, &covered);
                        *value = (uint8_t)covered;
                    }
                }
                clip_index = clip->parent;
            }
        }

        // A gradient record's run, out of the frame's table: its stops unpacked into the value
        // gradient_evaluate walks - the same packed colors the gpu reads, so both backends start
        // from the same numbers - and the kind it is laid by. False for an index past the table.
        static bool _record_run(const _frame_t *frame, const _primitive_t &primitive, gradient_t *run, gradient_kind_t *kind)
        {
            uint32_t header = primitive.colors[1];
            if (!frame->gradients || header == 0 || header >= frame->gradient_count)
            {
                return false;
            }
            const _gradient_entry_t &description = frame->gradients[header];
            uint32_t count = minimum(description.data[3], GRADIENT_MAXIMUM_STOPS);
            if (header + count >= frame->gradient_count)
            {
                return false;
            }
            *run = {};
            *kind = (gradient_kind_t)description.data[0];
            run->space = (color_space_t)description.data[1];
            run->spread = (gradient_spread_t)description.data[2];
            run->stop_count = count;
            for (uint32_t stop = 0; stop < count; stop++)
            {
                const _gradient_entry_t &entry = frame->gradients[header + 1 + stop];
                memcpy(&run->stops[stop].position, &entry.data[0], sizeof(float32_t));
                memcpy(&run->stops[stop].midpoint, &entry.data[1], sizeof(float32_t));
                run->stops[stop].color = _unpack_color(entry.data[2]);
            }
            return true;
        }

        static void _composite_paint(_raster_t *raster, const shapes::mask_t &mask, const _box_t &box, const _primitive_t &primitive, uint32_t color_index, const shapes::transform_t &transform)
        {
            vector2_t origin = {(float32_t)box.left, (float32_t)box.top};
            if (color_index == 0 && (_primitive_flags(primitive) & PRIMITIVE_GRADIENT))
            {
                gradient_t run = {};
                gradient_kind_t kind = gradient_kind_t::linear;
                if (!_record_run(raster->frame, primitive, &run, &kind))
                {
                    return;
                }
                vector2_t start = shapes::transform_point(transform, {primitive.gradient[0], primitive.gradient[1]});
                vector2_t end = shapes::transform_point(transform, {primitive.gradient[2], primitive.gradient[3]});
                shapes::composite_gradient(raster->surface, mask, run, kind, start, end, origin);
                return;
            }
            shapes::composite(raster->surface, mask, _unpack_color(primitive.colors[color_index]), origin);
        }

        // Fills the path, transformed, into a box mask, clipped; false when nothing is covered.
        static bool _fill_path(_raster_t *raster, const shapes::path_t &path, shapes::fill_rule_t rule, const shapes::transform_t &transform, const _box_t &box, uint32_t clip, shapes::mask_t *mask)
        {
            *mask = _box_mask(raster, box);
            shapes::transform_t to_mask = shapes::transform_multiply(transform, shapes::transform_translate({-(float32_t)box.left, -(float32_t)box.top}));
            if (path.refused || !shapes::fill(mask, path, to_mask, rule, raster->scratch))
            {
                raster->refused = true; // asked once, where the path is used: the image is not shown short
                return false;
            }
            _apply_clips(raster, mask, box, clip);
            return true;
        }

        static void _raster_rect(_raster_t *raster, const _primitive_t &primitive)
        {
            const _frame_t *frame = raster->frame;
            shapes::transform_t transform = _record_affine(frame->transforms[primitive.header[2]]);
            rectangle_t rectangle = _primitive_rectangle(primitive);
            uint32_t clip = primitive.header[1];
            color_t shadow_color = _unpack_color(primitive.colors[3]);
            if (shadow_color.a > 0.0f)
            {
                float32_t blur = primitive.shadow[0];
                float32_t spread = primitive.shadow[3];
                rectangle_t shadow_rectangle = {rectangle.x + primitive.shadow[1] - spread, rectangle.y + primitive.shadow[2] - spread, rectangle.width + 2.0f * spread, rectangle.height + 2.0f * spread};
                float32_t corner = maximum(maximum(primitive.radii[0], primitive.radii[1]), maximum(primitive.radii[2], primitive.radii[3]));
                _box_t box = {};
                if (shadow_rectangle.width > 0.0f && shadow_rectangle.height > 0.0f && _surface_box(raster->surface, shadow_rectangle, blur + 1.0f, transform, &box))
                {
                    shapes::mask_t mask = _box_mask(raster, box);
                    shapes::transform_t inverse = _record_inverse(frame->transforms[primitive.header[2]]);
                    float32_t sigma = maximum(blur * SHADOW_SIGMA_PER_BLUR, MINIMUM_SIGMA);
                    for (int32_t row = box.top; row < box.bottom; row++)
                    {
                        uint8_t *coverage = mask.coverage + (size_t)(row - box.top) * mask.width;
                        for (int32_t column = box.left; column < box.right; column++)
                        {
                            vector2_t point = {(float32_t)column + 0.5f, (float32_t)row + 0.5f};
                            if (primitive.header[2])
                            {
                                point = shapes::transform_point(inverse, point);
                            }
                            float32_t value = blur > 0.0f ? _box_shadow(point, shadow_rectangle, sigma, corner) : clamp(0.5f - _rounded_box_distance(point, shadow_rectangle, primitive.radii), 0.0f, 1.0f);
                            int64_t covered = 0; // a shadow's value that is no number covers nothing
                            float_to_integer((float64_t)(value * 255.0f + 0.5f), 0, 255, &covered);
                            coverage[column - box.left] = (uint8_t)covered;
                        }
                    }
                    _apply_clips(raster, &mask, box, clip);
                    shapes::composite(raster->surface, mask, shadow_color, {(float32_t)box.left, (float32_t)box.top});
                }
            }
            _box_t box = {};
            if (rectangle.width <= 0.0f || rectangle.height <= 0.0f || !_surface_box(raster->surface, rectangle, 1.0f, transform, &box))
            {
                return;
            }
            color_t fill = _unpack_color(primitive.colors[0]);
            bool gradient = (_primitive_flags(primitive) & PRIMITIVE_GRADIENT) != 0;
            if (fill.a > 0.0f || gradient) // a run is drawn whatever its first stop's alpha: its others may show
            {
                shapes::path_clear(&raster->path);
                _rounded_rectangle(&raster->path, rectangle, primitive.radii);
                shapes::mask_t mask = {};
                _fill_path(raster, raster->path, shapes::fill_rule_t::nonzero, transform, box, clip, &mask);
                _composite_paint(raster, mask, box, primitive, 0, transform);
            }
            color_t border = _unpack_color(primitive.colors[2]);
            float32_t width = primitive.extra[0];
            if (border.a > 0.0f && width > 0.0f)
            {
                shapes::path_clear(&raster->path);
                _rounded_rectangle(&raster->path, rectangle, primitive.radii);
                float32_t inset = minimum(width, minimum(rectangle.width, rectangle.height) * 0.5f);
                rectangle_t inner_rectangle = {rectangle.x + inset, rectangle.y + inset, rectangle.width - 2.0f * inset, rectangle.height - 2.0f * inset};
                float32_t inner_radii[4] = {maximum(primitive.radii[0] - inset, 0.0f), maximum(primitive.radii[1] - inset, 0.0f), maximum(primitive.radii[2] - inset, 0.0f), maximum(primitive.radii[3] - inset, 0.0f)};
                if (inner_rectangle.width > 0.0f && inner_rectangle.height > 0.0f)
                {
                    _rounded_rectangle(&raster->path, inner_rectangle, inner_radii);
                }
                shapes::mask_t mask = {};
                _fill_path(raster, raster->path, shapes::fill_rule_t::even_odd, transform, box, clip, &mask);
                shapes::composite(raster->surface, mask, border, {(float32_t)box.left, (float32_t)box.top});
            }
        }

        static void _raster_image(_raster_t *raster, const _primitive_t &primitive)
        {
            const _frame_t *frame = raster->frame;
            uint32_t slot = primitive.header[3];
            if (slot >= frame->image_count || !frame->images[slot].surface || !frame->images[slot].surface->pixels)
            {
                return; // a texture without a surface: nothing the software backend can draw
            }
            const shapes::surface_t *source = frame->images[slot].surface;
            shapes::transform_t transform = _record_affine(frame->transforms[primitive.header[2]]);
            rectangle_t rectangle = _primitive_rectangle(primitive);
            _box_t box = {};
            if (rectangle.width <= 0.0f || rectangle.height <= 0.0f || !_surface_box(raster->surface, rectangle, 1.0f, transform, &box))
            {
                return;
            }
            shapes::path_clear(&raster->path);
            _rounded_rectangle(&raster->path, rectangle, primitive.radii);
            shapes::mask_t mask = {};
            _fill_path(raster, raster->path, shapes::fill_rule_t::nonzero, transform, box, primitive.header[1], &mask);
            rectangle_t source_rectangle = {primitive.uv[0] * (float32_t)source->width, primitive.uv[1] * (float32_t)source->height, (primitive.uv[2] - primitive.uv[0]) * (float32_t)source->width, (primitive.uv[3] - primitive.uv[1]) * (float32_t)source->height};
            shapes::blit_options_t options = {};
            options.tint = _unpack_color(primitive.colors[0]);
            options.transform = _identity(transform) ? nullptr : &transform;
            options.tile = (_primitive_flags(primitive) & PRIMITIVE_TILE) != 0;
            options.repeat = {primitive.extra[2], primitive.extra[3]};
            options.nearest = (_primitive_flags(primitive) & PRIMITIVE_NEAREST) != 0;
            options.rotation = (rotation_t)_primitive_rotation(primitive); // the sampler's permutation, the same one the shader applies
            options.coverage = &mask;
            options.coverage_origin = {(float32_t)box.left, (float32_t)box.top};
            shapes::blit(raster->surface, *source, source_rectangle, rectangle, options);
        }

        // A color glyph: the color page's premultiplied region resampled over the rectangle by `blit`,
        // as an image is, in its own colors at the record's opacity - what the shader's `shade_color_glyph` draws.
        static void _raster_color_glyph(_raster_t *raster, const _primitive_t &primitive)
        {
            const _frame_t *frame = raster->frame;
            uint64_t version = 0;
            const uint8_t *page = pyco::text::atlas_color_page(raster->state->text, primitive.header[3], &version);
            uint32_t page_size = pyco::text::atlas_page_size(raster->state->text);
            if (!page || !page_size)
            {
                return;
            }
            shapes::transform_t transform = _record_affine(frame->transforms[primitive.header[2]]);
            rectangle_t rectangle = _primitive_rectangle(primitive);
            _box_t box = {};
            if (rectangle.width <= 0.0f || rectangle.height <= 0.0f || !_surface_box(raster->surface, rectangle, 1.0f, transform, &box))
            {
                return;
            }
            // the rectangle's coverage and its clips, as an image's: a color glyph has no corners
            const float32_t square[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            shapes::path_clear(&raster->path);
            _rounded_rectangle(&raster->path, rectangle, square);
            shapes::mask_t mask = {};
            _fill_path(raster, raster->path, shapes::fill_rule_t::nonzero, transform, box, primitive.header[1], &mask);
            shapes::surface_t source = {page_size, page_size, (uint8_t *)page, nullptr}; // a view of the page: read, never written
            rectangle_t source_rectangle = {primitive.uv[0] * (float32_t)page_size, primitive.uv[1] * (float32_t)page_size, (primitive.uv[2] - primitive.uv[0]) * (float32_t)page_size, (primitive.uv[3] - primitive.uv[1]) * (float32_t)page_size};
            shapes::blit_options_t options = {};
            options.tint = {1.0f, 1.0f, 1.0f, _unpack_color(primitive.colors[0]).a};
            options.transform = _identity(transform) ? nullptr : &transform;
            options.coverage = &mask;
            options.coverage_origin = {(float32_t)box.left, (float32_t)box.top};
            options.premultiplied = true;
            shapes::blit(raster->surface, source, source_rectangle, rectangle, options);
        }

        // A glyph or a mask: the atlas page's region resampled over the rectangle.
        static void _raster_mask(_raster_t *raster, const _primitive_t &primitive)
        {
            const _frame_t *frame = raster->frame;
            uint64_t version = 0;
            const uint8_t *page = pyco::text::atlas_page(raster->state->text, primitive.header[3], &version);
            uint32_t page_size = pyco::text::atlas_page_size(raster->state->text);
            if (!page || !page_size)
            {
                return;
            }
            shapes::transform_t transform = _record_affine(frame->transforms[primitive.header[2]]);
            shapes::transform_t inverse = _record_inverse(frame->transforms[primitive.header[2]]);
            rectangle_t rectangle = _primitive_rectangle(primitive);
            _box_t box = {};
            if (rectangle.width <= 0.0f || rectangle.height <= 0.0f || !_surface_box(raster->surface, rectangle, 1.0f, transform, &box))
            {
                return;
            }
            float32_t region_left = primitive.uv[0] * (float32_t)page_size;
            float32_t region_top = primitive.uv[1] * (float32_t)page_size;
            float32_t region_width = (primitive.uv[2] - primitive.uv[0]) * (float32_t)page_size;
            float32_t region_height = (primitive.uv[3] - primitive.uv[1]) * (float32_t)page_size;
            float32_t region_right = region_left + region_width - 1.0f;
            float32_t region_bottom = region_top + region_height - 1.0f;
            // The region's last texels on the page, through the pixel boundary: a region that is no number -
            // a record's uv that is not one - is no glyph.
            int64_t last_column = 0;
            int64_t last_row = 0;
            if (!float_to_integer((float64_t)region_right, 0, (int64_t)page_size - 1, &last_column) || !float_to_integer((float64_t)region_bottom, 0, (int64_t)page_size - 1, &last_row))
            {
                return;
            }
            shapes::mask_t mask = _box_mask(raster, box);
            for (int32_t row = box.top; row < box.bottom; row++)
            {
                uint8_t *coverage = mask.coverage + (size_t)(row - box.top) * mask.width;
                for (int32_t column = box.left; column < box.right; column++)
                {
                    vector2_t point = {(float32_t)column + 0.5f, (float32_t)row + 0.5f};
                    if (primitive.header[2])
                    {
                        point = shapes::transform_point(inverse, point);
                    }
                    float32_t u = (point.x - rectangle.x) / rectangle.width;
                    float32_t v = (point.y - rectangle.y) / rectangle.height;
                    if (u < 0.0f || u >= 1.0f || v < 0.0f || v >= 1.0f)
                    {
                        continue;
                    }
                    float32_t sample_x = clamp(region_left + u * region_width - 0.5f, region_left, region_right);
                    float32_t sample_y = clamp(region_top + v * region_height - 0.5f, region_top, region_bottom);
                    int64_t column0 = 0;
                    int64_t row0 = 0;
                    if (!float_to_integer(floor((float64_t)sample_x), 0, last_column, &column0) || !float_to_integer(floor((float64_t)sample_y), 0, last_row, &row0))
                    {
                        continue; // a sample that is no number: the pixel uncovered
                    }
                    float32_t fraction_x = sample_x - (float32_t)column0;
                    float32_t fraction_y = sample_y - (float32_t)row0;
                    int64_t column1 = minimum(column0 + 1, last_column);
                    int64_t row1 = minimum(row0 + 1, last_row);
                    float32_t top_row = (float32_t)page[(size_t)row0 * page_size + (size_t)column0] * (1.0f - fraction_x) + (float32_t)page[(size_t)row0 * page_size + (size_t)column1] * fraction_x;
                    float32_t bottom_row = (float32_t)page[(size_t)row1 * page_size + (size_t)column0] * (1.0f - fraction_x) + (float32_t)page[(size_t)row1 * page_size + (size_t)column1] * fraction_x;
                    int64_t covered = 0;
                    float_to_integer((float64_t)(top_row * (1.0f - fraction_y) + bottom_row * fraction_y + 0.5f), 0, 255, &covered);
                    coverage[column - box.left] = (uint8_t)covered;
                }
            }
            _apply_clips(raster, &mask, box, primitive.header[1]);
            _composite_paint(raster, mask, box, primitive, 0, transform);
        }

        // A run of quads sharing their paint, clip and transform - one stroke - filled as one
        // path under nonzero, every piece wound the same way, so the pieces union exactly
        // where the gpu blends them one by one.
        static bool _same_stroke(const _primitive_t &first, const _primitive_t &second)
        {
            return _primitive_kind(second) == (uint32_t)_primitive_kind_t::quad && first.header[1] == second.header[1] && first.header[2] == second.header[2] && first.colors[0] == second.colors[0] && first.colors[1] == second.colors[1] && (_primitive_flags(first) & PRIMITIVE_GRADIENT) == (_primitive_flags(second) & PRIMITIVE_GRADIENT) && memcmp(first.gradient, second.gradient, sizeof(first.gradient)) == 0 && (first.header[0] >> 16) == (second.header[0] >> 16);
        }

        uint32_t _quad_runs(const _primitive_t *primitives, uint32_t count)
        {
            uint32_t runs = 0;
            uint32_t index = 0;
            while (index < count)
            {
                if (_primitive_kind(primitives[index]) != (uint32_t)_primitive_kind_t::quad)
                {
                    index++;
                    continue;
                }
                uint32_t run = 1;
                while (index + run < count && _same_stroke(primitives[index], primitives[index + run]))
                {
                    run++;
                }
                runs++;
                index += run;
            }
            return runs;
        }

        static uint32_t _raster_quads(_raster_t *raster, const _primitive_t *primitives, uint32_t count)
        {
            const _frame_t *frame = raster->frame;
            const _primitive_t &first = primitives[0];
            uint32_t run = 1;
            while (run < count && _same_stroke(first, primitives[run]))
            {
                run++;
            }
            shapes::transform_t transform = _record_affine(frame->transforms[first.header[2]]);
            shapes::path_clear(&raster->path);
            float32_t left = 1.0e30f;
            float32_t top = 1.0e30f;
            float32_t right = -1.0e30f;
            float32_t bottom = -1.0e30f;
            for (uint32_t quad_index = 0; quad_index < run; quad_index++)
            {
                const _primitive_t &quad = primitives[quad_index];
                vector2_t points[4] = {{quad.radii[0], quad.radii[1]}, {quad.radii[2], quad.radii[3]}, {quad.uv[0], quad.uv[1]}, {quad.uv[2], quad.uv[3]}};
                float32_t area = 0.0f;
                for (uint32_t point_index = 0; point_index < 4; point_index++)
                {
                    vector2_t from = points[point_index];
                    vector2_t to = points[(point_index + 1) % 4];
                    area += from.x * to.y - to.x * from.y;
                }
                if (fabsf(area) < 1.0e-9f)
                {
                    continue;
                }
                if (area < 0.0f)
                {
                    vector2_t swap = points[1];
                    points[1] = points[3];
                    points[3] = swap;
                }
                shapes::move_to(&raster->path, points[0]);
                shapes::line_to(&raster->path, points[1]);
                shapes::line_to(&raster->path, points[2]);
                shapes::line_to(&raster->path, points[3]);
                shapes::close(&raster->path);
                left = minimum(left, quad.rectangle[0]);
                top = minimum(top, quad.rectangle[1]);
                right = maximum(right, quad.rectangle[0] + quad.rectangle[2]);
                bottom = maximum(bottom, quad.rectangle[1] + quad.rectangle[3]);
            }
            _box_t box = {};
            if (shapes::is_empty(raster->path) || !_surface_box(raster->surface, {left, top, right - left, bottom - top}, 1.0f, transform, &box))
            {
                return run;
            }
            shapes::mask_t mask = {};
            _fill_path(raster, raster->path, shapes::fill_rule_t::nonzero, transform, box, first.header[1], &mask);
            _composite_paint(raster, mask, box, first, 0, transform);
            return run;
        }

        // `bands`: the BAND_* flags whose records are drawn, 0 = every band. A run of a stroke's
        // quads is one band's, so a run is drawn or passed over whole.
        // **False for an image drawn short**: its coverage buffer refused, or a path's room or a
        // fill's - said here, and never shown: the caller keeps what it showed before.
        static bool _rasterize(_context_t *state, const _frame_t *frame, shapes::surface_t *surface, uint32_t bands)
        {
            if (!frame->primitive_count || !surface->pixels)
            {
                return true;
            }
            _raster_t raster = {};
            raster.state = state;
            raster.frame = frame;
            raster.surface = surface;
            raster.scratch = allocator_temporary();
            shapes::path_init(&raster.path, state->allocator);
            shapes::path_init(&raster.inner, state->allocator);
            if (!shapes::mask_init(&raster.mask, state->allocator, surface->width, surface->height))
            {
                set_error("ui: the room to draw a %u x %u frame was refused: it is not shown", surface->width, surface->height);
                return false;
            }
            // The inspector's step slider draws only the first N primitives; its own band is
            // never limited, or the slider would go with the frame it is stepping through.
            uint32_t requested = _inspector_primitive_limit(state, frame);
            uint32_t limit = requested ? requested : frame->primitive_count;
            // **The walk advances in one place**: each kind says how many records it drew -
            // one, or a stroke's run of quads - and the loop adds it. A color glyph's case once broke without its own
            // `index++`, and the present drew the first emoji forever; a kind that consumes nothing is now a stall the
            // assert names, and not a case that forgets a line.
            uint32_t index = 0;
            while (index < frame->primitive_count)
            {
                const _primitive_t &primitive = frame->primitives[index];
                uint32_t consumed = 1;
                if ((index >= limit && (1u << _primitive_band(primitive)) != BAND_INSPECTOR) || (bands && !(bands & (1u << _primitive_band(primitive)))))
                {
                    index += consumed;
                    continue;
                }
                switch ((_primitive_kind_t)_primitive_kind(primitive))
                {
                case _primitive_kind_t::rect:
                    _raster_rect(&raster, primitive);
                    break;
                case _primitive_kind_t::image:
                    _raster_image(&raster, primitive);
                    break;
                case _primitive_kind_t::color_glyph:
                    _raster_color_glyph(&raster, primitive);
                    break;
                case _primitive_kind_t::glyph:
                case _primitive_kind_t::mask:
                    _raster_mask(&raster, primitive);
                    break;
                case _primitive_kind_t::mask_pending:
                case _primitive_kind_t::decoration_pending:
                    break; // never in a frame's records: emission makes a buffer's mask into its tiles seen, a decoration into its stretch seen
                case _primitive_kind_t::quad:
                {
                    // a stroke's quads are one run in one band: bounded by the limit unless they are the inspector's
                    uint32_t available = (1u << _primitive_band(primitive)) == BAND_INSPECTOR ? frame->primitive_count - index : minimum(frame->primitive_count, limit) - index;
                    consumed = _raster_quads(&raster, &frame->primitives[index], available);
                    break;
                }
                }
                PYCO_ASSERT(consumed > 0);
                index += consumed;
            }
            shapes::mask_free(&raster.mask);
            shapes::path_free(&raster.inner);
            shapes::path_free(&raster.path);
            if (raster.refused)
            {
                set_error("ui: a room to draw a path was refused: the frame is not shown");
                return false;
            }
            return true;
        }

        // ---- the checkerboard ------------------------------------------------------------

        void _checkerboard_texels(uint8_t out[16])
        {
            int64_t light = 0; // the configuration's two greys, as bytes through the pixel boundary
            int64_t dark = 0;
            float_to_integer((float64_t)(CHECKERBOARD_LIGHT * 255.0f + 0.5f), 0, 255, &light);
            float_to_integer((float64_t)(CHECKERBOARD_DARK * 255.0f + 0.5f), 0, 255, &dark);
            const uint8_t cells[4] = {(uint8_t)dark, (uint8_t)light, (uint8_t)light, (uint8_t)dark}; // dark at the painted rectangle's top-left corner, as the picker has always drawn it
            for (uint32_t cell = 0; cell < 4; cell++)
            {
                out[cell * 4 + 0] = cells[cell];
                out[cell * 4 + 1] = cells[cell];
                out[cell * 4 + 2] = cells[cell];
                out[cell * 4 + 3] = 255;
            }
        }

        bool _checkerboard_init(_context_t *state)
        {
            if (!shapes::surface_init(&state->checkerboard, state->allocator, 2, 2))
            {
                return false;
            }
            _checkerboard_texels(state->checkerboard.pixels);
            return true;
        }

        void _checkerboard_free(_context_t *state) { shapes::surface_free(&state->checkerboard); }

        // ---- the window ------------------------------------------------------------------

        bool _software_init(_context_t *state)
        {
            _software_t *software = &state->software;
            if (!handle_is_valid(state->window.handle))
            {
                return true; // headless: present rasterises, screenshot saves
            }
            return application::_window_surface_init(&software->window_surface, application::_sdl_window(state->window));
        }

        void _software_free(_context_t *state)
        {
            _software_t *software = &state->software;
            application::_window_surface_free(&software->window_surface);
            shapes::surface_free(&software->surface);
        }

        static void _save_screenshot(_software_t *software)
        {
            software->screenshot_requested = false;
            image_t image = {};
            image.width = software->surface.width;
            image.height = software->surface.height;
            image.pixels = software->surface.pixels;
            if (image_save_png(image, software->screenshot_path))
            {
                log_info("ui: screenshot saved to %s", software->screenshot_path);
            }
            else
            {
                log_error("%s", error());
            }
        }

        bool present(context_t context, color_t clear)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: present: invalid context");
                return false;
            }
            if (state->backend != backend_t::software)
            {
                set_error("ui: present: this context uses the gpu backend; call render(context, frame) inside the frame instead");
                return false;
            }
            PYCO_ASSERT(is_main_thread());
            _software_t *software = &state->software;
            // **A window nobody can see is not drawn for** - asked here, before the frame is
            // rasterised and not where its drawable would be asked for, which is too late by the
            // whole cost. The text frame is given back all the same, and a screenshot asked for
            // is made, seen or not.
            if (application::_window_unseen(state->window) && !software->screenshot_requested)
            {
                _text_frame_release(state);
                return true;
            }
            const _frame_t *frame = _last_ended(state);
            // **The surface's size, through the pixel boundary**: the frame's, else the window's at its scale.
            // A side past SOFTWARE_SURFACE_MAXIMUM, or a size that is no number - a scale of +inf - refuses the present as a
            // refused surface does: said once a spell, the window keeping what it showed.
            int64_t wide = frame ? (int64_t)frame->width : 0;
            int64_t tall = frame ? (int64_t)frame->height : 0;
            bool sized = frame != nullptr;
            if (!frame)
            {
                const int64_t PAST = (int64_t)SOFTWARE_SURFACE_MAXIMUM + 1; // held one past the limit, so a side past it is seen
                sized = float_to_integer((float64_t)floorf(state->size.x * state->scale + 0.5f), 0, PAST, &wide) &&
                        float_to_integer((float64_t)floorf(state->size.y * state->scale + 0.5f), 0, PAST, &tall);
            }
            if (!sized || wide > (int64_t)SOFTWARE_SURFACE_MAXIMUM || tall > (int64_t)SOFTWARE_SURFACE_MAXIMUM)
            {
                if (!software->size_refused_said)
                {
                    software->size_refused_said = true;
                    set_error("ui: present: the surface would be %g x %g pixels: a side past %u, or no number, is not drawn", frame ? (float64_t)frame->width : (float64_t)state->size.x * (float64_t)state->scale,
                              frame ? (float64_t)frame->height : (float64_t)state->size.y * (float64_t)state->scale, SOFTWARE_SURFACE_MAXIMUM);
                }
                _text_frame_release(state); // given back however the present ends
                return false;
            }
            software->size_refused_said = false;
            uint32_t width = (uint32_t)wide;
            uint32_t height = (uint32_t)tall;
            if (software->surface.width != width || software->surface.height != height)
            {
                shapes::surface_free(&software->surface);
                if (!shapes::surface_init(&software->surface, state->allocator, width, height))
                {
                    _text_frame_release(state); // given back however the present ends
                    return false;
                }
            }
            shapes::surface_clear(&software->surface, clear);
            if (frame)
            {
                float64_t started = now(); // the inspector's draw phase
                bool whole = _rasterize(state, frame, &software->surface, 0);
                _inspector_measure(state, false, started);
                if (!whole)
                {
                    _text_frame_release(state); // given back however the present ends
                    return false;               // drawn short, and said: the window keeps what it showed
                }
            }
            _text_frame_release(state); // the pages are consumed: the atlas may compact before the next begin
            if (software->screenshot_requested)
            {
                _save_screenshot(software);
            }
            // The rasterised image is the whole window: it was cleared to `clear` above, so
            // there is nothing to clear underneath it and nothing to blend it against.
            return application::_window_surface_present(&software->window_surface, software->surface.pixels, width, height);
        }

        bool _rasterize_bands(context_t context, uint32_t bands, color_t clear, image_t *image, allocator_t *allocator)
        {
            _context_t *state = _context(context);
            const _frame_t *frame = state ? _last_ended(state) : nullptr;
            if (!state || state->backend != backend_t::software || !frame || !state->text_frame_held)
            {
                set_error("ui: _rasterize_bands: a software context with a frame ended and not yet presented");
                return false;
            }
            shapes::surface_t surface = {};
            if (!shapes::surface_init(&surface, allocator, frame->width, frame->height))
            {
                return false;
            }
            shapes::surface_clear(&surface, clear);
            if (!_rasterize(state, frame, &surface, bands))
            {
                shapes::surface_free(&surface);
                return false; // drawn short, and said
            }
            size_t size = (size_t)frame->width * frame->height * 4;
            uint8_t *pixels = (uint8_t *)allocate(allocator, size);
            if (pixels)
            {
                memcpy(pixels, surface.pixels, size);
                *image = {frame->width, frame->height, pixels, allocator};
            }
            shapes::surface_free(&surface);
            if (!pixels)
            {
                set_error("ui: _rasterize_bands: out of memory for a %u x %u image", frame->width, frame->height);
            }
            return pixels != nullptr;
        }

        void screenshot(context_t context, const char *path)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: screenshot: invalid context");
                return;
            }
            if (state->backend != backend_t::software)
            {
                set_error("ui: screenshot: this context uses the gpu backend; the frame is the window's, use graphics::screenshot");
                return;
            }
            state->software.screenshot_requested = true;
            SDL_strlcpy(state->software.screenshot_path, path, sizeof(state->software.screenshot_path));
        }
    } // namespace ui
} // namespace pyco
