// render_gpu.cpp - the ui core's gpu renderer: the frame's buffer drawn
// into whatever pass the caller has open, on any commands, as instanced signed-distance
// quads - one draw per texture change. Before anything is staged, upload weighs every record:
// a record nothing of which can show is dropped, and the others carry their
// verdicts in the staged copy's header[1] - a cover cut to the record's own shape, a clip chain
// the fragments need not walk - which change what is drawn only under a pixel-exact draw. The
// kept records live in storage buffers of at most RECORD_INDEX_CAPACITY records each (so a
// draw's first_instance stays addressable), the clip, transform and gradient tables in three
// more, each written every frame with exactly what the frame holds and cycled, so the update
// never stalls under a frame still in flight; the atlas pages are mirrored into textures of this
// context and re-uploaded when their version moves. One pipeline per pass shape (color format,
// sample count, depth format, depth test), cached on the context. The shader is
// shaders/ui.psl, compiled by the manual pyco-ui-shader target into ui_shader.h.

#include "internal.h"
#include "ui_shader.h"
#include <float.h> // FLT_MAX
#include <math.h>  // fabsf, fabs, floorf, floor, isfinite

namespace pyco
{
    namespace ui
    {
        static_assert(sizeof(_primitive_t) == sizeof(ui_shader::record_t), "the primitive record and the shader's record_t differ in size");
        static_assert(offsetof(_primitive_t, rectangle) == offsetof(ui_shader::record_t, rectangle) && offsetof(_primitive_t, radii) == offsetof(ui_shader::record_t, radii) && offsetof(_primitive_t, colors) == offsetof(ui_shader::record_t, colors) && offsetof(_primitive_t, gradient) == offsetof(ui_shader::record_t, gradient) && offsetof(_primitive_t, shadow) == offsetof(ui_shader::record_t, shadow) && offsetof(_primitive_t, uv) == offsetof(ui_shader::record_t, uv) && offsetof(_primitive_t, header) == offsetof(ui_shader::record_t, header) && offsetof(_primitive_t, extra) == offsetof(ui_shader::record_t, extra), "the primitive record and the shader's record_t differ in layout");
        static_assert(sizeof(_clip_t) == sizeof(ui_shader::clip_t) && offsetof(_clip_t, radii) == offsetof(ui_shader::clip_t, radii) && offsetof(_clip_t, transform) == offsetof(ui_shader::clip_t, links), "the clip record and the shader's clip_t differ");
        static_assert(sizeof(_transform_t) == sizeof(ui_shader::transform_t) && offsetof(_transform_t, inverse) == offsetof(ui_shader::transform_t, inverse_linear), "the transform record and the shader's transform_t differ");
        static_assert(sizeof(_gradient_entry_t) == sizeof(ui_shader::gradient_entry_t) && offsetof(_gradient_entry_t, data) == offsetof(ui_shader::gradient_entry_t, data), "the gradient entry and the shader's gradient_entry_t differ");

        constexpr uint32_t MINIMUM_RECORD_CAPACITY = 256;
        constexpr uint32_t MINIMUM_TABLE_CAPACITY = 64;
        constexpr uint32_t QUAD_VERTICES = 6;

        static uint32_t _power_of_two_at_least(uint32_t value, uint32_t floor)
        {
            uint32_t capacity = floor;
            while (capacity < value)
            {
                capacity *= 2;
            }
            return capacity;
        }

        // The ui's pipeline, depth tested or not. Its target formats, depth format and samples are left unset, so each
        // follows the pass it is applied in: graphics builds the pipeline for every pass shape it meets.
        static graphics::pipeline_t _make_pipeline(_context_t *state, bool depth_test)
        {
            graphics::pipeline_description_t description = {};
            description.shader = state->gpu.shader;
            description.primitive = graphics::primitive_t::triangles;
            description.cull = graphics::cull_t::none;
            description.blend[0].enabled = true; // premultiplied: the shader multiplies the color by its alpha
            description.blend[0].source_color = graphics::blend_factor_t::one;
            description.blend[0].destination_color = graphics::blend_factor_t::one_minus_source_alpha;
            description.blend[0].source_alpha = graphics::blend_factor_t::one;
            description.blend[0].destination_alpha = graphics::blend_factor_t::one_minus_source_alpha;
            if (depth_test)
            {
                description.depth_test = true;
                description.depth_write = false;
                description.depth_compare = graphics::compare_t::less_equal;
            }
            description.label = depth_test ? "ui depth tested" : "ui";
            return graphics::make_pipeline(state->graphics, description);
        }

        bool _gpu_init(_context_t *state)
        {
            _gpu_t *gpu = &state->gpu;
            graphics::context_t device = state->graphics;
            list_init(&gpu->chunks, state->allocator, 2);
            list_init(&gpu->mirrors, state->allocator, 4);
            list_init(&gpu->color_mirrors, state->allocator, 2);
            list_init(&gpu->runs, state->allocator, 32);
            list_init(&gpu->verdicts, state->allocator);
            list_init(&gpu->staged, state->allocator);
            list_init(&gpu->staged_index, state->allocator);
            list_init(&gpu->clip_weights, state->allocator);
            list_init(&gpu->transform_stretch, state->allocator);
            gpu->shader = graphics::make_shader(device, ui_shader::description());
            gpu->linear_sampler = graphics::make_sampler(device, {.wrap_u = graphics::wrap_t::clamp, .wrap_v = graphics::wrap_t::clamp, .label = "ui linear"});
            gpu->nearest_sampler = graphics::make_sampler(device, {.minification_filter = graphics::filter_t::nearest, .magnification_filter = graphics::filter_t::nearest, .wrap_u = graphics::wrap_t::clamp, .wrap_v = graphics::wrap_t::clamp, .label = "ui nearest"});
            const uint8_t WHITE[4] = {255, 255, 255, 255};
            gpu->white = graphics::make_texture(device, {.width = 1, .height = 1, .data = WHITE, .data_size = sizeof(WHITE), .label = "ui white"});
            uint8_t checker[16];
            _checkerboard_texels(checker);
            gpu->checkerboard = graphics::make_texture(device, {.width = 2, .height = 2, .data = checker, .data_size = sizeof(checker), .label = "ui checkerboard"});
            if (!handle_is_valid(gpu->shader.handle) || !handle_is_valid(gpu->linear_sampler.handle) || !handle_is_valid(gpu->nearest_sampler.handle) || !graphics::is_valid(device, gpu->white) ||
                !graphics::is_valid(device, gpu->checkerboard))
            {
                return false; // error() says what failed
            }
            // Both pipelines are made here, outside any pass, because graphics creates the buffer behind @record_index
            // with the first pipeline that reads it, and a resource made with data inside a pass has nowhere to upload.
            // The shape render() meets first - the window's swapchain format, single sample, no depth - is built ahead
            // (prepare); every other shape draw() meets is built where it is met.
            gpu->pipeline = _make_pipeline(state, false);
            gpu->depth_pipeline = _make_pipeline(state, true);
            if (!handle_is_valid(gpu->pipeline.handle) || !handle_is_valid(gpu->depth_pipeline.handle))
            {
                return false; // error() says what failed
            }
            graphics::pass_info_t info = {};
            info.color_formats[0] = handle_is_valid(state->window.handle) ? graphics::swapchain_format(device, state->window) : graphics::texture_format_t::rgba8;
            info.color_count = 1;
            info.sample_count = 1;
            if (!graphics::prepare(device, gpu->pipeline, info))
            {
                return false;
            }
            gpu->ready = true;
            return true;
        }

        void _gpu_free(_context_t *state)
        {
            _gpu_t *gpu = &state->gpu;
            if (!gpu->runs.allocator)
            {
                return; // never initialised (a software context)
            }
            graphics::context_t device = state->graphics;
            if (graphics::is_valid(device))
            {
                graphics::destroy(device, gpu->pipeline);
                graphics::destroy(device, gpu->depth_pipeline);
                for (uint32_t chunk_index = 0; chunk_index < gpu->chunks.length; chunk_index++)
                {
                    graphics::destroy(device, gpu->chunks.data[chunk_index].buffer);
                }
                for (uint32_t mirror_index = 0; mirror_index < gpu->mirrors.length; mirror_index++)
                {
                    graphics::destroy(device, gpu->mirrors.data[mirror_index].texture);
                }
                for (uint32_t mirror_index = 0; mirror_index < gpu->color_mirrors.length; mirror_index++)
                {
                    graphics::destroy(device, gpu->color_mirrors.data[mirror_index].texture);
                }
                graphics::destroy(device, gpu->clip_buffer);
                graphics::destroy(device, gpu->transform_buffer);
                graphics::destroy(device, gpu->gradient_buffer);
                graphics::destroy(device, gpu->white);
                graphics::destroy(device, gpu->checkerboard);
                graphics::destroy(device, gpu->linear_sampler);
                graphics::destroy(device, gpu->nearest_sampler);
                graphics::destroy(device, gpu->shader);
            }
            list_free(&gpu->chunks);
            list_free(&gpu->mirrors);
            list_free(&gpu->color_mirrors);
            list_free(&gpu->runs);
            list_free(&gpu->verdicts);
            list_free(&gpu->staged);
            list_free(&gpu->staged_index);
            list_free(&gpu->clip_weights);
            list_free(&gpu->transform_stretch);
            *gpu = {};
        }

        static bool _linear_format(graphics::texture_format_t format)
        {
            switch (format)
            {
            case graphics::texture_format_t::rgba8_srgb:
            case graphics::texture_format_t::bgra8_srgb:
            case graphics::texture_format_t::r16f:
            case graphics::texture_format_t::rg16f:
            case graphics::texture_format_t::rgba16f:
            case graphics::texture_format_t::r32f:
            case graphics::texture_format_t::rg32f:
            case graphics::texture_format_t::rgba32f:
            case graphics::texture_format_t::r11g11b10f:
                return true;
            default:
                return false;
            }
        }

        // A table's update: the buffer sized to a power of two at least the count (made again when short), and the count's
        // bytes written into it, cycled.
        static bool _update_table(_context_t *state, graphics::commands_t commands, graphics::buffer_t *buffer, uint32_t *capacity, const void *data, uint32_t count, uint32_t stride, uint32_t minimum, const char *label)
        {
            uint32_t needed = _power_of_two_at_least(count, minimum);
            if (!graphics::is_valid(state->graphics, *buffer) || *capacity < needed)
            {
                if (graphics::is_valid(state->graphics, *buffer))
                {
                    graphics::destroy(state->graphics, *buffer);
                }
                *buffer = graphics::make_buffer(state->graphics, {.usage = graphics::BUFFER_USAGE_STORAGE, .size = needed * stride, .label = label});
                *capacity = needed;
                if (!graphics::is_valid(state->graphics, *buffer))
                {
                    return false;
                }
            }
            // Exactly what the frame holds, straight from where it lies: nothing reads past it - a run draws
            // staged records only, and a record names clips, transforms and gradient entries the frame holds.
            uint32_t bytes = count * stride;
            state->gpu.uploaded_bytes += bytes;
            return graphics::_update_contents(commands, *buffer, data, bytes);
        }

        // Every page of one kind mirrored as a texture, re-uploaded whole when its version moved: the coverage pages as
        // r8, the color pages as rgba8, premultiplied as the atlas holds them.
        static bool _upload_page_mirrors(_context_t *state, graphics::commands_t commands, list_t<_atlas_mirror_t> *mirrors, bool color)
        {
            pyco::text::context_t text = state->text;
            uint32_t page_count = color ? pyco::text::atlas_color_page_count(text) : pyco::text::atlas_page_count(text);
            uint32_t page_size = pyco::text::atlas_page_size(text);
            uint32_t bytes_per_pixel = color ? 4 : 1;
            // The room for every page's mirror first: a refused push left the length where it was, and a loop
            // waiting on it never ended. Refused, said, and this frame is not drawn - the next asks again.
            if (!list_reserve(mirrors, page_count))
            {
                set_error("ui: the room to mirror %u atlas page(s) was refused: this frame is not drawn", page_count);
                return false;
            }
            for (uint32_t page_index = 0; page_index < page_count; page_index++)
            {
                while (mirrors->length <= page_index)
                {
                    list_push_reserved(mirrors); // within the room reserved above
                }
                _atlas_mirror_t *mirror = &mirrors->data[page_index];
                uint64_t version = 0;
                const uint8_t *pixels = color ? pyco::text::atlas_color_page(text, page_index, &version) : pyco::text::atlas_page(text, page_index, &version);
                if (!pixels)
                {
                    continue;
                }
                if (!graphics::is_valid(state->graphics, mirror->texture) || mirror->size != page_size)
                {
                    if (graphics::is_valid(state->graphics, mirror->texture))
                    {
                        graphics::destroy(state->graphics, mirror->texture);
                    }
                    mirror->texture = graphics::make_texture(state->graphics, {.width = page_size, .height = page_size, .format = color ? graphics::texture_format_t::rgba8 : graphics::texture_format_t::r8, .label = color ? "ui color atlas page" : "ui atlas page"});
                    mirror->size = page_size;
                    mirror->version = 0;
                    if (!graphics::is_valid(state->graphics, mirror->texture))
                    {
                        return false;
                    }
                }
                if (mirror->version != version)
                {
                    if (!graphics::update(commands, mirror->texture, pixels, page_size * page_size * bytes_per_pixel)) // whole: cycles
                    {
                        return false;
                    }
                    state->gpu.uploaded_bytes += (uint64_t)page_size * page_size * bytes_per_pixel;
                    mirror->version = version;
                }
            }
            return true;
        }

        static bool _upload_mirrors(_context_t *state, graphics::commands_t commands)
        {
            return _upload_page_mirrors(state, commands, &state->gpu.mirrors, false) && _upload_page_mirrors(state, commands, &state->gpu.color_mirrors, true);
        }

        // ---- the weighing ------------------------------------------------------------------------------------

        // A coordinate the weighing can reason about exactly: a whole number of at most 2^22, so every sum and half of it
        // the shader takes is exact in float32.
        static bool _whole(float32_t value)
        {
            return fabsf(value) <= 4194304.0f && floorf(value) == value;
        }

        bool _gpu_tight(const _primitive_t &primitive)
        {
            if (primitive.header[2] != 0) // the transform's index alone says identity: _emit_frame pushes the identity first, at 0
            {
                return false;
            }
            const float32_t *rectangle = primitive.rectangle;
            if (!_whole(rectangle[0]) || !_whole(rectangle[1]) || !_whole(rectangle[2]) || !_whole(rectangle[3]) || rectangle[2] < 0.0f || rectangle[3] < 0.0f)
            {
                return false;
            }
            switch ((_primitive_kind_t)(primitive.header[0] & 255u))
            {
            case _primitive_kind_t::glyph:
            case _primitive_kind_t::image:
            case _primitive_kind_t::mask:
            case _primitive_kind_t::color_glyph:
                return true;
            case _primitive_kind_t::rect:
                return (primitive.colors[3] >> 24) == 0; // ui.psl draws the shadow when its color's alpha is more than 0
            case _primitive_kind_t::quad:
            case _primitive_kind_t::mask_pending:
            case _primitive_kind_t::decoration_pending:
                return false;
            }
            return false; // a kind no emission writes: drawn as a quad, as ui.psl does
        }

        // ui.psl's cover_normal, its orientation over the side's length given (the length measured once).
        static vector2_t _cover_normal(vector2_t from, vector2_t to, float32_t scale)
        {
            vector2_t edge = {to.x - from.x, to.y - from.y};
            return {edge.y * scale, -edge.x * scale};
        }

        static float32_t _cover_turn(vector2_t before, vector2_t after, float32_t orientation)
        {
            return (before.x * after.y - before.y * after.x) * orientation;
        }

        static vector2_t _cover_corner(vector2_t point, vector2_t a, float32_t push_a, vector2_t b, float32_t push_b)
        {
            float32_t turn = a.x * b.y - a.y * b.x;
            return {point.x + (b.y * push_a - a.y * push_b) / turn, point.y + (-b.x * push_a + a.x * push_b) / turn};
        }

        static float32_t _length(vector2_t from, vector2_t to)
        {
            return sqrtf((to.x - from.x) * (to.x - from.x) + (to.y - from.y) * (to.y - from.y));
        }

        // ui.psl's quad_area and quad_cover, step for step: a quad record's own shape, each side pushed out,
        // in its own space; false keeps today's cover. Edited with the shader's.
        // The linear part's smallest singular value: how little a unit of the record's space may be on screen.
        static float32_t _smallest_stretch(const float32_t linear[4])
        {
            float32_t sum = linear[0] * linear[0] + linear[1] * linear[1] + linear[2] * linear[2] + linear[3] * linear[3];
            float32_t determinant = linear[0] * linear[3] - linear[1] * linear[2];
            return sqrtf(maximum(0.5f * (sum - sqrtf(maximum(sum * sum - 4.0f * determinant * determinant, 0.0f))), 0.0f));
        }

        static bool _quad_cover(const _primitive_t &primitive, float32_t smallest, vector2_t corners[4])
        {
            vector2_t p0 = {primitive.radii[0], primitive.radii[1]};
            vector2_t p1 = {primitive.radii[2], primitive.radii[3]};
            vector2_t p2 = {primitive.uv[0], primitive.uv[1]};
            vector2_t p3 = {primitive.uv[2], primitive.uv[3]};
            bool triangle = p2.x == p3.x && p2.y == p3.y;
            float32_t length0 = _length(p0, p1);
            float32_t length1 = _length(p1, p2);
            float32_t length2 = triangle ? 1.0f : _length(p2, p3);
            float32_t length3 = _length(p3, p0);
            float32_t shortest = minimum(minimum(length0, length1), minimum(length2, length3));
            if (!(smallest > 0.000001f) || !(shortest >= 0.000001f))
            {
                return false;
            }
            float32_t quarter = 0.25f / smallest;
            float32_t half_feather = 0.5f * maximum(primitive.extra[1], 0.001f);
            uint32_t edges = ((primitive.header[0] >> 8u) & 255u) >> 4u; // ui.psl's FLAG_EDGE_SHIFT
            float32_t push[4];
            for (uint32_t side = 0; side < 4; side++)
            {
                push[side] = (edges & (1u << side)) ? half_feather + quarter : quarter;
            }
            // quad_area: measured from the first corner
            float32_t area = ((p1.x - p0.x) * (p2.y - p0.y) - (p2.x - p0.x) * (p1.y - p0.y)) + ((p2.x - p0.x) * (p3.y - p0.y) - (p3.x - p0.x) * (p2.y - p0.y));
            float32_t orientation = area < 0.0f ? -1.0f : 1.0f;
            vector2_t n0 = _cover_normal(p0, p1, orientation / length0);
            vector2_t n1 = _cover_normal(p1, p2, orientation / length1);
            vector2_t n3 = _cover_normal(p3, p0, orientation / length3);
            vector2_t n2 = triangle ? n3 : _cover_normal(p2, p3, orientation / length2);
            float32_t turn = minimum(minimum(_cover_turn(n3, n0, orientation), _cover_turn(n0, n1, orientation)),
                                     triangle ? _cover_turn(n1, n3, orientation) : minimum(_cover_turn(n1, n2, orientation), _cover_turn(n2, n3, orientation)));
            if (!(turn >= QUAD_COVER_TURN))
            {
                return false;
            }
            corners[0] = _cover_corner(p0, n3, push[3], n0, push[0]);
            corners[1] = _cover_corner(p1, n0, push[0], n1, push[1]);
            corners[2] = triangle ? _cover_corner(p2, n1, push[1], n3, push[3]) : _cover_corner(p2, n1, push[1], n2, push[2]);
            corners[3] = triangle ? corners[2] : _cover_corner(p3, n2, push[2], n3, push[3]);
            float32_t margin = primitive.extra[1] + 1.0f;
            for (uint32_t corner = 0; corner < 4; corner++)
            {
                bool inside = corners[corner].x >= primitive.rectangle[0] - margin && corners[corner].y >= primitive.rectangle[1] - margin &&
                              corners[corner].x <= primitive.rectangle[0] + primitive.rectangle[2] + margin && corners[corner].y <= primitive.rectangle[1] + primitive.rectangle[3] + margin;
                if (!inside)
                {
                    return false;
                }
            }
            return true;
        }

        static void _cover(const _frame_t *frame, const _primitive_t &primitive, bool pixel_exact, bool tight, float32_t stretch, vector2_t corners[4]);

        // The record's transform's smallest stretch, which only a quad's own cover asks for.
        static float32_t _record_stretch(const _frame_t *frame, const _primitive_t &primitive)
        {
            static const float32_t IDENTITY[4] = {1.0f, 0.0f, 0.0f, 1.0f};
            uint32_t transform_index = primitive.header[2];
            return _smallest_stretch(transform_index < frame->transform_count ? frame->transforms[transform_index].forward : IDENTITY);
        }

        void _gpu_cover(const _frame_t *frame, const _primitive_t &primitive, bool pixel_exact, bool tight, vector2_t corners[4])
        {
            bool quad = (primitive.header[0] & 255u) == (uint32_t)_primitive_kind_t::quad;
            _cover(frame, primitive, pixel_exact, tight, pixel_exact && quad ? _record_stretch(frame, primitive) : 0.0f, corners);
        }

        // _gpu_cover with the record's transform's smallest stretch given: the weighing's, which works it out once a
        // transform a frame.
        static void _cover(const _frame_t *frame, const _primitive_t &primitive, bool pixel_exact, bool tight, float32_t stretch, vector2_t corners[4])
        {
            // ui.psl's vertex_main, step for step: the rectangle grown by the kind's margin, through the record's transform.
            uint32_t kind = primitive.header[0] & 255u;
            float32_t margin = 1.0f;
            if (pixel_exact && tight)
            {
                margin = 0.0f;
            }
            else if (kind == (uint32_t)_primitive_kind_t::rect)
            {
                margin = maximum(primitive.shadow[3] + primitive.shadow[0] + maximum(fabsf(primitive.shadow[1]), fabsf(primitive.shadow[2])), 0.0f) + 1.0f;
            }
            else if (kind == (uint32_t)_primitive_kind_t::quad)
            {
                margin = primitive.extra[1] + 1.0f;
            }
            float32_t left = primitive.rectangle[0] - margin;
            float32_t top = primitive.rectangle[1] - margin;
            float32_t right = left + (primitive.rectangle[2] + 2.0f * margin);
            float32_t bottom = top + (primitive.rectangle[3] + 2.0f * margin);
            vector2_t local[4] = {{left, top}, {right, top}, {right, bottom}, {left, bottom}};
            uint32_t transform_index = primitive.header[2];
            if (pixel_exact && kind == (uint32_t)_primitive_kind_t::quad)
            {
                vector2_t shaped[4];
                if (_quad_cover(primitive, stretch, shaped))
                {
                    for (uint32_t corner = 0; corner < 4; corner++)
                    {
                        local[corner] = shaped[corner];
                    }
                }
            }
            for (uint32_t corner = 0; corner < 4; corner++)
            {
                corners[corner] = local[corner];
                if (transform_index && transform_index < frame->transform_count)
                {
                    const float32_t *forward = frame->transforms[transform_index].forward;
                    corners[corner] = {forward[0] * local[corner].x + forward[2] * local[corner].y + forward[4], forward[1] * local[corner].x + forward[3] * local[corner].y + forward[5]};
                }
            }
        }

        float32_t _gpu_rounded_box(vector2_t point, const float32_t rectangle[4], const float32_t radii[4])
        {
            // ui.psl's rounded_box, step for step: edited together.
            vector2_t center = {rectangle[0] + rectangle[2] * 0.5f, rectangle[1] + rectangle[3] * 0.5f};
            vector2_t half = {rectangle[2] * 0.5f, rectangle[3] * 0.5f};
            vector2_t local = {point.x - center.x, point.y - center.y};
            float32_t radius = local.x >= 0.0f ? (local.y < 0.0f ? radii[1] : radii[2]) : (local.y < 0.0f ? radii[0] : radii[3]);
            radius = minimum(radius, minimum(half.x, half.y));
            vector2_t q = {fabsf(local.x) - half.x + radius, fabsf(local.y) - half.y + radius};
            if (q.x <= 0.0f && q.y <= 0.0f)
            {
                return maximum(q.x, q.y) - radius; // the square root of 0 and the rest: the same number, without the root
            }
            float32_t outside_x = maximum(q.x, 0.0f);
            float32_t outside_y = maximum(q.y, 0.0f);
            return sqrtf(outside_x * outside_x + outside_y * outside_y) + minimum(maximum(q.x, q.y), 0.0f) - radius;
        }

        // One side of Sutherland and Hodgman's clip: the polygon's part where `axis` is on `keep`'s side of `bound`.
        static uint32_t _clip_polygon_side(const vector2_t *points, uint32_t count, uint32_t axis, float32_t bound, bool keep_below, vector2_t *out)
        {
            uint32_t written = 0;
            for (uint32_t point_index = 0; point_index < count; point_index++)
            {
                vector2_t from = points[point_index];
                vector2_t to = points[(point_index + 1) % count];
                float32_t from_value = axis ? from.y : from.x;
                float32_t to_value = axis ? to.y : to.x;
                bool from_in = keep_below ? from_value <= bound : from_value >= bound;
                bool to_in = keep_below ? to_value <= bound : to_value >= bound;
                if (from_in)
                {
                    out[written++] = from;
                }
                if (from_in != to_in)
                {
                    float32_t amount = (bound - from_value) / (to_value - from_value);
                    out[written++] = {from.x + (to.x - from.x) * amount, from.y + (to.y - from.y) * amount};
                }
            }
            return written;
        }

        float64_t _gpu_cover_area(const vector2_t corners[4], float32_t width, float32_t height)
        {
            // A convex quad cut by four sides gains at most one point a side: eight.
            vector2_t first[8];
            vector2_t second[8];
            bool inside = true;
            for (uint32_t corner = 0; corner < 4; corner++)
            {
                first[corner] = corners[corner];
                inside = inside && corners[corner].x >= 0.0f && corners[corner].x <= width && corners[corner].y >= 0.0f && corners[corner].y <= height;
            }
            if (inside) // nothing to cut: the quad's own area (most covers, every frame)
            {
                float64_t twice = 0.0;
                for (uint32_t corner = 0; corner < 4; corner++)
                {
                    const vector2_t &from = corners[corner];
                    const vector2_t &to = corners[(corner + 1) % 4];
                    twice += (float64_t)from.x * (float64_t)to.y - (float64_t)to.x * (float64_t)from.y;
                }
                return fabs(twice) * 0.5;
            }
            uint32_t count = _clip_polygon_side(first, 4, 0, 0.0f, false, second);
            count = _clip_polygon_side(second, count, 0, width, true, first);
            count = _clip_polygon_side(first, count, 1, 0.0f, false, second);
            count = _clip_polygon_side(second, count, 1, height, true, first);
            float64_t twice = 0.0;
            for (uint32_t point_index = 0; point_index < count; point_index++)
            {
                const vector2_t &from = first[point_index];
                const vector2_t &to = first[(point_index + 1) % count];
                twice += (float64_t)from.x * (float64_t)to.y - (float64_t)to.x * (float64_t)from.y;
            }
            return fabs(twice) * 0.5;
        }

        static bool _finite_numbers(const float32_t *values, uint32_t count)
        {
            for (uint32_t value_index = 0; value_index < count; value_index++)
            {
                if (!isfinite(values[value_index]))
                {
                    return false;
                }
            }
            return true;
        }

        static _meet_t _meet_with(const _meet_t &meet, const _meet_t &other)
        {
            return {maximum(meet.left, other.left), maximum(meet.top, other.top), minimum(meet.right, other.right), minimum(meet.bottom, other.bottom)};
        }

        // Each clip's facts, once a frame: a record's weighing reads them by its chain.
        static void _weigh_clips(const _frame_t *frame, _clip_weight_t *weights)
        {
            for (uint32_t clip_index = 0; clip_index < frame->clip_count; clip_index++)
            {
                const _clip_t &clip = frame->clips[clip_index];
                _clip_weight_t *weight = &weights[clip_index];
                *weight = {};
                // A parent is pushed before its child (_push_clip), so a chain only ever walks down: one that does not is
                // no chain the weighing reasons about.
                weight->valid = clip.transform < frame->transform_count && clip.parent < clip_index && _finite_numbers(clip.rectangle, 4) && _finite_numbers(clip.radii, 4) &&
                                clip.rectangle[2] >= 0.0f && clip.rectangle[3] >= 0.0f;
                weight->square = clip.radii[0] == 0.0f && clip.radii[1] == 0.0f && clip.radii[2] == 0.0f && clip.radii[3] == 0.0f;
                weight->aligned = weight->valid && weight->square && clip.transform == 0 && _whole(clip.rectangle[0]) && _whole(clip.rectangle[1]) && _whole(clip.rectangle[2]) && _whole(clip.rectangle[3]);
                weight->left = clip.rectangle[0];
                weight->top = clip.rectangle[1];
                weight->right = clip.rectangle[0] + clip.rectangle[2];
                weight->bottom = clip.rectangle[1] + clip.rectangle[3];
                const float32_t *inverse = weight->valid ? frame->transforms[clip.transform].inverse : nullptr;
                weight->magnitude = weight->valid ? maximum(maximum(fabsf(inverse[4]), fabsf(inverse[5])), maximum(maximum(fabsf(weight->left), fabsf(weight->top)), maximum(fabsf(weight->right), fabsf(weight->bottom)))) : 0.0f;
                // **The chain's summary**, from the parent's, which was weighed before: how
                // deep it is, whether every clip of it is a plain rectangle under the identity, whether every one is
                // aligned, and where their rectangles meet - one rectangle that clips exactly as the whole chain.
                const _clip_weight_t *parent = clip.parent && weight->valid ? &weights[clip.parent] : nullptr;
                bool plain = weight->valid && weight->square && clip.transform == 0;
                weight->depth = parent ? minimum(parent->depth + 1, MAXIMUM_CLIP_CHAIN + 1) : 1;
                weight->chain_plain = plain && (!clip.parent || (parent && parent->chain_plain));
                // Two meets beside the whole one, because a clip holds a record by pixels only when aligned: the aligned
                // clips' meet and the other plain clips', each everything while it has no clip.
                const _meet_t everything = {-FLT_MAX, -FLT_MAX, FLT_MAX, FLT_MAX};
                const _meet_t own = {weight->left, weight->top, weight->right, weight->bottom};
                weight->meet = _meet_with(parent ? parent->meet : everything, own);
                weight->aligned_meet = weight->aligned ? _meet_with(parent ? parent->aligned_meet : everything, own) : (parent ? parent->aligned_meet : everything);
                weight->other_meet = !weight->aligned ? _meet_with(parent ? parent->other_meet : everything, own) : (parent ? parent->other_meet : everything);
                weight->chain_magnitude = parent ? maximum(weight->magnitude, parent->chain_magnitude) : weight->magnitude;
            }
        }

        // The verdict of a record whose transform is the identity and whose chain is plain, at most the shader's depth -
        // nearly every record of an ordinary ui - against the chain's meeting rectangles, a few compares,
        // the same verdict the general walk gives:
        // - dropped when the wide cover's box is past a side of the whole meet by the slack's rule: past the side of the
        //   clip that side is;
        // - contained when every aligned clip holds it - by pixels when it is tight (holding it by distance it holds it by
        //   pixels too: its rectangle is inside its wide cover), by distance when not - against the aligned clips' meet,
        //   and every other plain clip holds it by distance, against theirs.
        // One difference, cautious only: the slack is the chain's largest magnitude's, where the walk takes each clip's -
        // the same below 16 384, and only ever larger above it.
        static uint8_t _weigh_plain_chain(const _clip_weight_t &weight, const _primitive_t &primitive, bool tight, const vector2_t cover[4])
        {
            // an identity's cover is a box, its corners in order unless the record's width or height is negative: their
            // least and greatest, as the general walk takes them
            float32_t low_x = minimum(cover[0].x, cover[2].x);
            float32_t high_x = maximum(cover[0].x, cover[2].x);
            float32_t low_y = minimum(cover[0].y, cover[2].y);
            float32_t high_y = maximum(cover[0].y, cover[2].y);
            float32_t magnitude = maximum(weight.chain_magnitude, maximum(maximum(fabsf(low_x), fabsf(high_x)), maximum(fabsf(low_y), fabsf(high_y))));
            const float32_t BEYOND = 0.5f + maximum(CLIP_SLACK, magnitude * (1.0f / 262144.0f));
            const _meet_t &meet = weight.meet;
            if (high_x <= meet.left - BEYOND || low_x >= meet.right + BEYOND || high_y <= meet.top - BEYOND || low_y >= meet.bottom + BEYOND)
            {
                return GPU_VERDICT_DROPPED;
            }
            const float32_t *rectangle = primitive.rectangle;
            const _meet_t &aligned = weight.aligned_meet;
            const _meet_t &other = weight.other_meet;
            bool aligned_hold = tight ? rectangle[0] >= aligned.left && rectangle[1] >= aligned.top && rectangle[0] + rectangle[2] <= aligned.right && rectangle[1] + rectangle[3] <= aligned.bottom
                                      : low_x >= aligned.left + BEYOND && high_x <= aligned.right - BEYOND && low_y >= aligned.top + BEYOND && high_y <= aligned.bottom - BEYOND;
            bool others_hold = low_x >= other.left + BEYOND && high_x <= other.right - BEYOND && low_y >= other.top + BEYOND && high_y <= other.bottom - BEYOND;
            return aligned_hold && others_hold ? GPU_VERDICT_CONTAINED : 0;
        }

        // One record's verdict against its chain - GPU_VERDICT_DROPPED, GPU_VERDICT_CONTAINED or neither - given whether
        // it is tight. `cover` is its wide cover in the frame's pixels.
        static float32_t _largest_magnitude(const vector2_t *points, uint32_t count, float32_t largest)
        {
            for (uint32_t point = 0; point < count; point++)
            {
                largest = maximum(largest, maximum(fabsf(points[point].x), fabsf(points[point].y)));
            }
            return largest;
        }

        static uint8_t _weigh_chain(const _frame_t *frame, const _clip_weight_t *weights, const _primitive_t &primitive, bool tight, const vector2_t cover[4])
        {
            // The numbers the cpu and the gpu each round on the way to a distance: the cover's corners, the record's
            // offset, and per clip its corners, its inverse's offset and its bounds.
            const float32_t *forward = frame->transforms[primitive.header[2]].forward;
            float32_t record_magnitude = _largest_magnitude(cover, 4, maximum(fabsf(forward[4]), fabsf(forward[5])));
            bool contained = true;
            uint32_t clip_index = primitive.header[1];
            for (uint32_t depth = 0; depth < MAXIMUM_CLIP_CHAIN && clip_index; depth++)
            {
                const _clip_t &clip = frame->clips[clip_index];
                const _clip_weight_t &weight = weights[clip_index];
                if (!weight.valid)
                {
                    return 0; // drawn as today: every clip walked
                }
                vector2_t moved[4];
                const vector2_t *corners = cover;
                if (clip.transform)
                {
                    const float32_t *inverse = frame->transforms[clip.transform].inverse; // as ui.psl's clip_coverage takes it
                    for (uint32_t corner = 0; corner < 4; corner++)
                    {
                        moved[corner] = {inverse[0] * cover[corner].x + inverse[2] * cover[corner].y + inverse[4], inverse[1] * cover[corner].x + inverse[3] * cover[corner].y + inverse[5]};
                    }
                    corners = moved;
                }
                // The corners' bounds in the clip's space: four corners past one side are their bounds past it, and four
                // corners inside the rectangle drawn in by some amount are their bounds inside it.
                float32_t low_x = minimum(minimum(corners[0].x, corners[1].x), minimum(corners[2].x, corners[3].x));
                float32_t high_x = maximum(maximum(corners[0].x, corners[1].x), maximum(corners[2].x, corners[3].x));
                float32_t low_y = minimum(minimum(corners[0].y, corners[1].y), minimum(corners[2].y, corners[3].y));
                float32_t high_y = maximum(maximum(corners[0].y, corners[1].y), maximum(corners[2].y, corners[3].y));
                // **The slack grows with the numbers**: past 2^19 a float32's ulp is a
                // sixteenth and more, and a transform's a x + c y + e cancels large numbers into small ones, so the two
                // sides' corners may differ by more than CLIP_SLACK. About 32 ulps of the largest number met: a far record
                // is still beyond by far more, and one near a side at huge numbers is kept and walks its chain.
                float32_t magnitude = maximum(maximum(record_magnitude, weight.magnitude), maximum(maximum(fabsf(low_x), fabsf(high_x)), maximum(fabsf(low_y), fabsf(high_y))));
                const float32_t BEYOND = 0.5f + maximum(CLIP_SLACK, magnitude * (1.0f / 262144.0f));
                if (high_x <= weight.left - BEYOND || low_x >= weight.right + BEYOND || high_y <= weight.top - BEYOND || low_y >= weight.bottom + BEYOND)
                {
                    return GPU_VERDICT_DROPPED;
                }
                if (contained)
                {
                    const float32_t *rectangle = primitive.rectangle;
                    bool by_pixels = tight && weight.aligned && rectangle[0] >= weight.left && rectangle[1] >= weight.top && rectangle[0] + rectangle[2] <= weight.right && rectangle[1] + rectangle[3] <= weight.bottom;
                    if (!by_pixels)
                    {
                        // By distance: a point at a rounded-box distance of -BEYOND or less is inside the rectangle drawn
                        // in by BEYOND, whatever the radii, so the bounds decide most records with no distance at all,
                        // and a clip with no radii is that rectangle: only a rounded one is measured, corner by corner.
                        bool inset = low_x >= weight.left + BEYOND && high_x <= weight.right - BEYOND && low_y >= weight.top + BEYOND && high_y <= weight.bottom - BEYOND;
                        for (uint32_t corner = 0; inset && !weight.square && corner < 4; corner++)
                        {
                            inset = _gpu_rounded_box(corners[corner], clip.rectangle, clip.radii) <= -BEYOND;
                        }
                        contained = inset;
                    }
                }
                clip_index = clip.parent;
            }
            return contained ? GPU_VERDICT_CONTAINED : 0;
        }

        bool _gpu_weigh(_gpu_t *gpu, const _frame_t *frame, _weighing_t *weighing)
        {
            *weighing = {};
            list_clear(&gpu->staged);
            list_clear(&gpu->staged_index);
            gpu->counted_frame = 0; // a new upload: the pixels are counted again when asked
            // A frame of 2^30 clips or more has no room for the bits above a clip's index: no verdict at all, and no clip weighed.
            bool bits = frame->clip_count <= GPU_RECORD_CLIP_MASK;
            if (!list_resize(&gpu->verdicts, frame->primitive_count) || !list_reserve(&gpu->staged, frame->primitive_count) || !list_reserve(&gpu->staged_index, frame->primitive_count) ||
                !list_resize(&gpu->clip_weights, bits ? frame->clip_count : 0))
            {
                set_error("ui: the room to weigh %u record(s) was refused: this frame is not drawn", frame->primitive_count);
                return false;
            }
            if (bits)
            {
                _weigh_clips(frame, gpu->clip_weights.data);
            }
            for (uint32_t index = 0; index < frame->primitive_count; index++)
            {
                const _primitive_t &primitive = frame->primitives[index];
                uint8_t verdict = 0;
                vector2_t wide[4];
                _cover(frame, primitive, false, false, 0.0f, wide);
                bool finite = _finite_numbers(&wide[0].x, 2) && _finite_numbers(&wide[1].x, 2) && _finite_numbers(&wide[2].x, 2) && _finite_numbers(&wide[3].x, 2);
                // A clip or a transform past its table, or a cover that is not finite, gives the record no verdict: it is
                // drawn as today.
                uint32_t clip_index = primitive.header[1];
                if (bits && finite && clip_index < frame->clip_count && primitive.header[2] < frame->transform_count)
                {
                    bool tight = _gpu_tight(primitive);
                    const _clip_weight_t *weight = clip_index ? &gpu->clip_weights.data[clip_index] : nullptr;
                    uint8_t chain = 0;
                    if (!clip_index)
                    {
                        chain = GPU_VERDICT_CONTAINED; // no chain: nothing to walk
                    }
                    else if (primitive.header[2] == 0 && weight->chain_plain && weight->depth <= MAXIMUM_CLIP_CHAIN)
                    {
                        chain = _weigh_plain_chain(*weight, primitive, tight, wide);
                    }
                    else
                    {
                        chain = _weigh_chain(frame, gpu->clip_weights.data, primitive, tight, wide);
                    }
                    verdict = (uint8_t)((tight ? GPU_VERDICT_TIGHT : 0) | chain);
                }
                gpu->verdicts.data[index] = verdict;
                if (verdict & GPU_VERDICT_DROPPED)
                {
                    weighing->culled++;
                    continue;
                }
                _primitive_t *staged = &list_push_reserved(&gpu->staged); // within the room reserved above
                *staged = primitive;
                staged->header[1] |= ((verdict & GPU_VERDICT_TIGHT) ? GPU_RECORD_TIGHT : 0u) | ((verdict & GPU_VERDICT_CONTAINED) ? GPU_RECORD_CONTAINED : 0u);
                list_push_reserved(&gpu->staged_index) = index;
            }
            return true;
        }

        bool _gpu_count(_gpu_t *gpu, const _frame_t *frame, _weighing_t *weighing)
        {
            weighing->shaded_pixels = 0.0;
            weighing->clipped_pixels = 0.0;
            if (gpu->verdicts.length != frame->primitive_count || !list_resize(&gpu->transform_stretch, frame->transform_count))
            {
                return false;
            }
            // each transform's smallest stretch once, as its quads ask for it
            for (uint32_t transform_index = 0; transform_index < frame->transform_count; transform_index++)
            {
                gpu->transform_stretch.data[transform_index] = -1.0f;
            }
            float32_t width = (float32_t)frame->width;
            float32_t height = (float32_t)frame->height;
            for (uint32_t index = 0; index < frame->primitive_count; index++)
            {
                uint8_t verdict = gpu->verdicts.data[index];
                if (verdict & GPU_VERDICT_DROPPED)
                {
                    continue;
                }
                const _primitive_t &primitive = frame->primitives[index];
                float32_t stretch = 0.0f;
                if ((primitive.header[0] & 255u) == (uint32_t)_primitive_kind_t::quad)
                {
                    uint32_t transform_index = primitive.header[2];
                    if (transform_index < frame->transform_count)
                    {
                        float32_t *cached = &gpu->transform_stretch.data[transform_index];
                        *cached = *cached < 0.0f ? _smallest_stretch(frame->transforms[transform_index].forward) : *cached;
                        stretch = *cached;
                    }
                    else
                    {
                        stretch = _record_stretch(frame, primitive);
                    }
                }
                vector2_t corners[4];
                _cover(frame, primitive, true, (verdict & GPU_VERDICT_TIGHT) != 0, stretch, corners);
                float64_t area = _gpu_cover_area(corners, width, height);
                if (!isfinite(area))
                {
                    area = 0.0; // a rectangle or a transform that is not finite: a cover nobody can count, and no sum spoiled
                }
                weighing->shaded_pixels += area;
                if (primitive.header[1] && !(verdict & GPU_VERDICT_CONTAINED))
                {
                    weighing->clipped_pixels += area; // a chain the fragment stage walks
                }
            }
            return true;
        }

        bool _gpu_counted_pixels(_context_t *state, const _frame_t *frame, uint64_t *shaded, uint64_t *clipped)
        {
            _gpu_t *gpu = &state->gpu;
            *shaded = 0;
            *clipped = 0;
            if (state->backend != backend_t::gpu || !gpu->ready || !frame || gpu->uploaded_frame != frame->number)
            {
                return false; // not the frame uploaded: nothing to count
            }
            if (gpu->counted_frame != frame->number)
            {
                _weighing_t weighing = {};
                if (!_gpu_count(gpu, frame, &weighing))
                {
                    return false;
                }
                int64_t shaded_rounded = 0; // rounded once; a sum is finite (every area is), and float_to_integer holds it to the range
                int64_t clipped_rounded = 0;
                float_to_integer(floor(weighing.shaded_pixels + 0.5), 0, (int64_t)1 << 53, &shaded_rounded);
                float_to_integer(floor(weighing.clipped_pixels + 0.5), 0, (int64_t)1 << 53, &clipped_rounded);
                gpu->counted_shaded = (uint64_t)shaded_rounded;
                gpu->counted_clipped = (uint64_t)clipped_rounded;
                gpu->counted_frame = frame->number;
            }
            *shaded = gpu->counted_shaded;
            *clipped = gpu->counted_clipped;
            return true;
        }

        // The runs: consecutive staged records inside one chunk and one band that share their atlas page and image; a
        // record needing neither joins any run. Over the staged records, so a dropped one between two that join breaks
        // nothing. False, said, when a run's room was refused: the frame is not uploaded, so it is not drawn.
        static bool _plan_runs(_context_t *state)
        {
            _gpu_t *gpu = &state->gpu;
            list_clear(&gpu->runs);
            _draw_run_t *run = nullptr;
            for (uint32_t staged_index = 0; staged_index < gpu->staged.length; staged_index++)
            {
                const _primitive_t *primitive = &gpu->staged.data[staged_index];
                _run_textures_t textures = _primitive_textures(*primitive);
                uint32_t band = _primitive_band(*primitive);
                uint32_t chunk = staged_index / graphics::RECORD_INDEX_CAPACITY;
                bool joins = run && run->chunk == chunk && run->band == band && _textures_join(run->textures, textures);
                if (!joins)
                {
                    run = list_push_zeroed(&gpu->runs);
                    if (!run)
                    {
                        set_error("ui: the room for draw run %u was refused: this frame is not drawn", gpu->runs.length);
                        list_clear(&gpu->runs);
                        return false;
                    }
                    run->chunk = chunk;
                    run->first = staged_index % graphics::RECORD_INDEX_CAPACITY;
                    run->band = band;
                    run->textures = {NO_TEXTURE, NO_TEXTURE, NO_TEXTURE};
                    run->primitive = gpu->staged_index.data[staged_index];
                }
                _textures_merge(&run->textures, textures);
                run->count++;
            }
            return true;
        }

        // Of a run, the records whose index in the frame is below `limit`: `primitive_limit` is the first N records of the
        // frame, dropped ones among them, and the staged indices rise, so a search.
        static uint32_t _run_count_below(const _gpu_t *gpu, const _draw_run_t *run, uint32_t limit)
        {
            const uint32_t *indices = gpu->staged_index.data + (size_t)run->chunk * graphics::RECORD_INDEX_CAPACITY + run->first;
            uint32_t low = 0;
            uint32_t high = run->count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (indices[middle] < limit)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low;
        }

        void upload(context_t context, graphics::commands_t commands)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: upload: invalid context");
                return;
            }
            if (state->backend != backend_t::gpu || !state->gpu.ready)
            {
                set_error("ui: upload: this context uses the software backend; call present() instead");
                return;
            }
            if (graphics::in_pass(commands) || graphics::in_compute_pass(commands))
            {
                set_error("ui: upload: inside a pass; upload before the pass that draws");
                return;
            }
            PYCO_ASSERT(is_main_thread());
            float64_t started = now(); // the inspector's upload phase
            _gpu_t *gpu = &state->gpu;
            const _frame_t *frame = _last_ended(state);
            list_clear(&gpu->runs);
            gpu->uploaded_frame = 0;
            gpu->uploaded_bytes = 0;
            if (!frame)
            {
                return; // nothing ended yet: nothing to draw
            }
            // Resources made with data - the white texture, the record index buffer, the
            // caller's image textures - went through this thread's implicit upload commands;
            // submitted now, so commands submitted after this one read them (GPU order is
            // submit order). Inside a frame the implicit commands are the frame's and this is
            // a no-op.
            graphics::flush(state->graphics);
            bool mirrored = _upload_mirrors(state, commands);
            _text_frame_release(state); // the mirrors hold the pages the records point into: the atlas may compact before the next begin
            if (!mirrored)
            {
                return;
            }
            _weighing_t weighing = {};
            if (!_gpu_weigh(gpu, frame, &weighing))
            {
                return;
            }
            uint32_t chunk_count = (gpu->staged.length + graphics::RECORD_INDEX_CAPACITY - 1) / graphics::RECORD_INDEX_CAPACITY;
            if (!list_reserve(&gpu->chunks, chunk_count))
            {
                set_error("ui: the room for %u record chunk(s) was refused: this frame is not drawn", chunk_count); // as the mirrors'
                return;
            }
            for (uint32_t chunk_index = 0; chunk_index < chunk_count; chunk_index++)
            {
                while (gpu->chunks.length <= chunk_index)
                {
                    list_push_reserved(&gpu->chunks); // within the room reserved above
                }
                _chunk_t *chunk = &gpu->chunks.data[chunk_index];
                uint32_t first = chunk_index * graphics::RECORD_INDEX_CAPACITY;
                uint32_t count = minimum(gpu->staged.length - first, graphics::RECORD_INDEX_CAPACITY);
                if (!_update_table(state, commands, &chunk->buffer, &chunk->capacity, gpu->staged.data + first, count, sizeof(_primitive_t), MINIMUM_RECORD_CAPACITY, "ui records"))
                {
                    return;
                }
            }
            if (!_update_table(state, commands, &gpu->clip_buffer, &gpu->clip_capacity, frame->clips, frame->clip_count, sizeof(_clip_t), MINIMUM_TABLE_CAPACITY, "ui clips"))
            {
                return;
            }
            if (!_update_table(state, commands, &gpu->transform_buffer, &gpu->transform_capacity, frame->transforms, frame->transform_count, sizeof(_transform_t), MINIMUM_TABLE_CAPACITY, "ui transforms"))
            {
                return;
            }
            if (!_update_table(state, commands, &gpu->gradient_buffer, &gpu->gradient_capacity, frame->gradients, frame->gradient_count, sizeof(_gradient_entry_t), MINIMUM_TABLE_CAPACITY, "ui gradients"))
            {
                return;
            }
            if (!_plan_runs(state))
            {
                return;
            }
            gpu->uploaded_frame = frame->number;
            _inspector_weighed(state, weighing.culled);
            _inspector_measure(state, true, started);
        }

        static bool _matrix_set(const matrix4_t &matrix)
        {
            for (uint32_t element_index = 0; element_index < 16; element_index++)
            {
                if (matrix.elements[element_index] != 0.0f)
                {
                    return true;
                }
            }
            return false;
        }

        void draw(context_t context, graphics::commands_t commands, const draw_options_t &options)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: draw: invalid context");
                return;
            }
            if (state->backend != backend_t::gpu || !state->gpu.ready)
            {
                set_error("ui: draw: this context uses the software backend; call present() instead");
                return;
            }
            graphics::pass_info_t info = {};
            if (!graphics::pass_info(commands, &info))
            {
                set_error("ui: draw: not inside a render pass");
                return;
            }
            _gpu_t *gpu = &state->gpu;
            const _frame_t *frame = _last_ended(state);
            if (!frame || !gpu->runs.length || gpu->uploaded_frame != frame->number)
            {
                if (frame && gpu->uploaded_frame != frame->number && frame->primitive_count)
                {
                    set_error("ui: draw: frame %u was not uploaded (call upload outside the pass first)", frame->number);
                }
                return;
            }
            if (options.depth_test && info.depth_format == graphics::texture_format_t::none)
            {
                set_error("ui: draw: depth_test needs a pass with a depth attachment");
                return;
            }
            graphics::pipeline_t pipeline = options.depth_test ? gpu->depth_pipeline : gpu->pipeline;
            ui_shader::frame uniforms = {};
            // **Pixel-exact**: the default projection below maps the pass's target, info.width x info.height,
            // onto clip space, and the viewport maps clip space back onto exactly that rectangle of pixels when it is the
            // whole target - one unit one pixel. One sample, so a fragment is shaded at its pixel's centre.
            bool pixel_exact = !_matrix_set(options.transform) && info.sample_count <= 1 && graphics::_viewport_whole(commands);
            if (_matrix_set(options.transform))
            {
                uniforms.projection = options.transform;
            }
            else
            {
                // window pixels, y down, to clip space
                uniforms.projection = matrix4_identity();
                matrix4_set(uniforms.projection, 0, 0, 2.0f / (float32_t)maximum(info.width, 1u));
                matrix4_set(uniforms.projection, 1, 1, -2.0f / (float32_t)maximum(info.height, 1u));
                matrix4_set(uniforms.projection, 0, 3, -1.0f);
                matrix4_set(uniforms.projection, 1, 3, 1.0f);
            }
            uniforms.settings = {_linear_format(info.color_formats[0]) ? 1.0f : 0.0f, pixel_exact ? 1.0f : 0.0f, 0.0f, 0.0f};
            float64_t started = now(); // the inspector's draw phase
            graphics::apply_pipeline(commands, pipeline);
            graphics::apply_uniforms(commands, graphics::shader_stage_t::vertex, ui_shader::frame_SLOT, &uniforms, sizeof(uniforms));
            graphics::apply_uniforms(commands, graphics::shader_stage_t::fragment, ui_shader::frame_SLOT, &uniforms, sizeof(uniforms));
            uint32_t bands = options.bands ? options.bands : 0xffffffffu;
            // The step slider draws only the first N primitives. The inspector's own band is
            // never limited, or the slider would go with the frame it is stepping through.
            uint32_t requested = options.primitive_limit ? options.primitive_limit : _inspector_primitive_limit(state, frame);
            uint32_t limit = requested ? requested : frame->primitive_count;
            for (uint32_t run_index = 0; run_index < gpu->runs.length; run_index++)
            {
                const _draw_run_t *run = &gpu->runs.data[run_index];
                bool inspector = (1u << run->band) == BAND_INSPECTOR;
                if (!((1u << run->band) & bands) || (!inspector && run->primitive >= limit))
                {
                    continue;
                }
                uint32_t count = inspector || limit >= frame->primitive_count ? run->count : _run_count_below(gpu, run, limit);
                graphics::bindings_t bindings = {};
                graphics::buffer_t records = gpu->chunks.data[run->chunk].buffer;
                bindings.vertex.storage_buffers[0] = records;
                bindings.vertex.storage_buffers[1] = gpu->clip_buffer;
                bindings.vertex.storage_buffers[2] = gpu->transform_buffer;
                bindings.fragment.storage_buffers[0] = records;
                bindings.fragment.storage_buffers[1] = gpu->clip_buffer;
                bindings.fragment.storage_buffers[2] = gpu->transform_buffer;
                bindings.fragment.storage_buffers[3] = gpu->gradient_buffer;
                const _run_textures_t &textures = run->textures;
                graphics::texture_t page = textures.page != NO_TEXTURE && textures.page < gpu->mirrors.length && graphics::is_valid(state->graphics, gpu->mirrors.data[textures.page].texture) ? gpu->mirrors.data[textures.page].texture : gpu->white;
                graphics::texture_t color_page = textures.color_page != NO_TEXTURE && textures.color_page < gpu->color_mirrors.length && graphics::is_valid(state->graphics, gpu->color_mirrors.data[textures.color_page].texture) ? gpu->color_mirrors.data[textures.color_page].texture : gpu->white;
                graphics::texture_t image = gpu->white;
                if (textures.image != NO_TEXTURE && textures.image < frame->image_count && graphics::is_valid(state->graphics, frame->images[textures.image].texture))
                {
                    image = frame->images[textures.image].texture;
                }
                bindings.fragment.textures[0] = page;
                bindings.fragment.samplers[0] = gpu->linear_sampler;
                bindings.fragment.textures[1] = image;
                bindings.fragment.samplers[1] = gpu->linear_sampler;
                bindings.fragment.textures[2] = image;
                bindings.fragment.samplers[2] = gpu->nearest_sampler;
                bindings.fragment.textures[3] = color_page;
                bindings.fragment.samplers[3] = gpu->linear_sampler;
                graphics::apply_bindings(commands, bindings);
                graphics::draw(commands, 0, QUAD_VERTICES, count, run->first);
            }
            _inspector_measure(state, false, started);
        }

        void render(context_t context, graphics::commands_t frame)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: render: invalid context");
                return;
            }
            if (state->backend != backend_t::gpu)
            {
                set_error("ui: render: this context uses the software backend; call present() instead");
                return;
            }
            if (graphics::in_pass(frame))
            {
                set_error("ui: render: inside a pass; render runs its own pass after yours");
                return;
            }
            graphics::texture_t backbuffer = graphics::backbuffer(frame);
            if (!handle_is_valid(backbuffer.handle))
            {
                set_error("ui: render: no current window (inside begin_window / end_window of the context's window)");
                return;
            }
            upload(context, frame);
            graphics::pass_description_t pass = {};
            pass.color_targets[0].texture = backbuffer; // the resolved, single-sample texture on a multisample window
            pass.color_targets[0].load = graphics::load_action_t::load;
            pass.label = "ui";
            graphics::begin_pass(frame, pass);
            draw(context, frame, {});
            graphics::end_pass(frame);
        }
    } // namespace ui
} // namespace pyco
