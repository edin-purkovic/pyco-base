// occlusion - culling by a depth pyramid: the culling a renderer does instead of occlusion queries,
// all on the GPU and with no wait. The occluders - the scene's walls, said as such: a renderer would use the depth it
// drew last frame - are drawn into a depth texture in a pass of depth alone; a compute chain builds its pyramid, each
// level the farthest of four texels of the one above (a scratch level written, then copied in: SDL_GPU forbids reading
// a texture a compute pass writes, and has no view of one level); a compute pass projects every box's bounds, reads
// the level its screen size picks and writes an indirect draw record for it - an instance count of 1, or 0 when the
// walls hide it - and one draw_indexed_indirect draws them all, each box its index through first_instance and
// @record_index. A read request brings back how many were drawn, a frame or two late, never waited for.
//
// The cull is sure only at the depth's own resolution: a depth texel takes a wall's depth when the wall covers its
// center, so in the window, at a wall's edge, up to one depth texel's width of a box past the wall is cut with the
// rest of it, whatever the box's size. A renderer draws its occluders at the frame's resolution or shrinks them by a
// texel, or culls against last frame's own depth.
//
//   occlusion              a window: a field of boxes among walls, the camera going round; the panel says how many
//                          of the boxes were drawn, turns the culling off, and freezes the culling view - the walls'
//                          depth and the test stay where they were while the camera walks round to see what was cut
//   occlusion --selftest   no window - the application up (a device needs SDL's video) and the same scene seen from
//                          a still camera at 256 x 256: nothing with a visible texel is cut (every box's own id
//                          drawn into an r32u target, counted on the CPU, is the witness), every box the pyramid
//                          is sure the front wall hides is cut, the culling switched off draws everything, and with
//                          the walls taken away everything is drawn; exit 0 on pass
//
// The box count stays under graphics::RECORD_INDEX_CAPACITY: an indirect draw's first_instance comes from the GPU, so
// nothing on the CPU can check it against the record index buffer.

#include "pyco_base.h"
#include "occlusion_scene_shader.h"
#include "occlusion_depth_shader.h"
#include "occlusion_ids_shader.h"
#include "occlusion_reduce_depth_shader.h"
#include "occlusion_reduce_level_shader.h"
#include "occlusion_cull_shader.h"
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

using namespace pyco;

typedef occlusion_scene_shader::instance_t instance_t; // one buffer, read by every shader that declares the same element
static_assert(sizeof(instance_t) == sizeof(occlusion_depth_shader::instance_t) && sizeof(instance_t) == sizeof(occlusion_ids_shader::instance_t) && sizeof(instance_t) == sizeof(occlusion_cull_shader::instance_t), "every shader reads the same instance");

struct vertex_t
{
    float32_t x, y, z;
    float32_t nx, ny, nz;
};

// A unit box, 24 vertices so every face has its own normal.
static vertex_t BOX[24];
static uint16_t BOX_INDICES[36];

static void _build_box()
{
    const float32_t NORMALS[6][3] = {{0, 0, -1}, {0, 0, 1}, {0, -1, 0}, {0, 1, 0}, {-1, 0, 0}, {1, 0, 0}};
    const float32_t TANGENTS[6][3] = {{1, 0, 0}, {-1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {0, 0, 1}, {0, 0, -1}};
    for (uint32_t face = 0; face < 6; face++)
    {
        vector3_t normal = {NORMALS[face][0], NORMALS[face][1], NORMALS[face][2]};
        vector3_t tangent = {TANGENTS[face][0], TANGENTS[face][1], TANGENTS[face][2]};
        vector3_t bitangent = vector3_cross(tangent, normal);
        for (uint32_t corner = 0; corner < 4; corner++)
        {
            float32_t u = (corner == 1 || corner == 2) ? 0.5f : -0.5f;
            float32_t v = (corner >= 2) ? 0.5f : -0.5f;
            vector3_t position = normal * 0.5f + tangent * u + bitangent * v;
            BOX[face * 4 + corner] = {position.x, position.y, position.z, normal.x, normal.y, normal.z};
        }
        uint16_t base = (uint16_t)(face * 4);
        uint16_t *index = BOX_INDICES + face * 6;
        index[0] = base;
        index[1] = base + 1;
        index[2] = base + 2;
        index[3] = base;
        index[4] = base + 2;
        index[5] = base + 3;
    }
}

// ---- the scene ---------------------------------------------------------------------------------------------------
// A GRID x GRID field of boxes on the ground, and WALL_COUNT walls among them - the occluders. Instances 0 ..
// BOX_COUNT - 1 are the boxes, BOX_COUNT .. INSTANCE_COUNT - 1 the walls; wall 0 stands across the field facing the
// selftest's camera.

constexpr uint32_t GRID = 12;
constexpr uint32_t BOX_COUNT = GRID * GRID;
constexpr uint32_t WALL_COUNT = 3;
constexpr uint32_t INSTANCE_COUNT = BOX_COUNT + WALL_COUNT;
static_assert(INSTANCE_COUNT <= graphics::RECORD_INDEX_CAPACITY, "every instance is a record index");
constexpr uint32_t DEPTH_SIZE = 512;             // the occluders' depth, texels a side: a power of two
constexpr uint32_t LEVEL0_SIZE = DEPTH_SIZE / 2; // the pyramid's level 0: each texel four of the depth's
constexpr uint32_t LEVELS = 9;                   // 256 .. 1
constexpr uint32_t RECORD_UINTS = 5;             // an indirect_indexed_draw_t
constexpr uint32_t SELFTEST_SIZE = LEVEL0_SIZE;  // the witness's texels a side
static_assert((1u << (LEVELS - 1)) == LEVEL0_SIZE, "the pyramid goes down to one texel");
static_assert(sizeof(graphics::indirect_indexed_draw_t) == RECORD_UINTS * sizeof(uint32_t), "the cull writes the record as five uints");

struct wall_t
{
    vector3_t center;
    vector3_t half_extent;
};

const wall_t WALLS[WALL_COUNT] = {
    {{0.0f, 1.0f, -4.0f}, {4.0f, 2.5f, 0.2f}}, // across the field, facing -z: the selftest's
    {{-8.0f, 1.0f, 5.0f}, {0.2f, 2.0f, 4.0f}},
    {{6.0f, 1.0f, 4.0f}, {3.0f, 2.0f, 0.2f}},
};

static void _fill_instances(instance_t *instances)
{
    for (uint32_t index = 0; index < BOX_COUNT; index++)
    {
        float32_t x = -11.0f + 2.0f * (float32_t)(index % GRID);
        float32_t z = -11.0f + 2.0f * (float32_t)(index / GRID);
        instance_t &box = instances[index];
        box.center = {x, 0.5f, z, 0.0f};
        box.half_extent = {0.4f, 0.4f, 0.4f, 0.0f};
        float32_t hue = (float32_t)index / (float32_t)BOX_COUNT;
        box.color = {0.5f + 0.45f * cosf(6.2831853f * hue), 0.5f + 0.45f * cosf(6.2831853f * (hue - 0.333f)), 0.5f + 0.45f * cosf(6.2831853f * (hue - 0.667f)), 1.0f};
    }
    for (uint32_t wall = 0; wall < WALL_COUNT; wall++)
    {
        instance_t &instance = instances[BOX_COUNT + wall];
        instance.center = {WALLS[wall].center.x, WALLS[wall].center.y, WALLS[wall].center.z, 0.0f};
        instance.half_extent = {WALLS[wall].half_extent.x, WALLS[wall].half_extent.y, WALLS[wall].half_extent.z, 0.0f};
        instance.color = {0.45f, 0.45f, 0.5f, 1.0f};
    }
    for (uint32_t index = 0; index < INSTANCE_COUNT; index++)
    {
        instance_t &instance = instances[index];
        instance.model = matrix4_translate({instance.center.x, instance.center.y, instance.center.z}) * matrix4_scale({2.0f * instance.half_extent.x, 2.0f * instance.half_extent.y, 2.0f * instance.half_extent.z});
    }
}

static matrix4_t _view_projection(vector3_t eye, vector3_t target, float32_t aspect)
{
    return matrix4_perspective(radians(50.0f), aspect, 0.1f, 100.0f) * matrix4_look_at(eye, target, {0.0f, 1.0f, 0.0f});
}

// ---- the GPU side ----------------------------------------------------------------------------------------------------

struct culler_t
{
    graphics::buffer_t vertices;
    graphics::buffer_t indices;
    graphics::buffer_t instances; // INSTANCE_COUNT instance_t, read by every pass
    graphics::buffer_t draws;     // BOX_COUNT records, written by the cull, drawn by draw_indexed_indirect
    graphics::buffer_t drawn;     // one uint: the boxes the cull drew
    graphics::texture_t depth;    // the occluders' depth, DEPTH_SIZE a side
    graphics::texture_t pyramid;  // r32f, LEVELS levels from LEVEL0_SIZE
    graphics::texture_t scratch;  // r32f, LEVEL0_SIZE: a level written by compute, then copied into the pyramid
    graphics::shader_t depth_shader;
    graphics::pipeline_t depth_pipeline;
    graphics::compute_pipeline_t reduce_depth;
    graphics::compute_pipeline_t reduce_level;
    graphics::compute_pipeline_t cull;
};

static bool _culler_make(graphics::context_t gpu, culler_t *culler)
{
    if (!graphics::texture_format_supported(gpu, graphics::texture_format_t::r32f, graphics::TEXTURE_USAGE_STORAGE_WRITE) || !graphics::texture_format_supported(gpu, graphics::texture_format_t::r32f, graphics::TEXTURE_USAGE_SAMPLED))
    {
        log_error("occlusion: r32f is not a storage texture and a sampled one on this device");
        return false;
    }
    instance_t instances[INSTANCE_COUNT] = {};
    _fill_instances(instances);
    culler->vertices = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_VERTEX, .data = BOX, .data_size = sizeof(BOX), .label = "box"});
    culler->indices = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_INDEX, .data = BOX_INDICES, .data_size = sizeof(BOX_INDICES), .label = "box indices"});
    culler->instances = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_STORAGE, .data = instances, .data_size = sizeof(instances), .label = "instances"});
    culler->draws = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_INDIRECT | graphics::BUFFER_USAGE_STORAGE | graphics::BUFFER_USAGE_STORAGE_WRITE, .size = BOX_COUNT * RECORD_UINTS * sizeof(uint32_t), .label = "draws"});
    culler->drawn = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_STORAGE | graphics::BUFFER_USAGE_STORAGE_WRITE, .size = sizeof(uint32_t), .label = "drawn"});
    culler->depth = graphics::make_texture(gpu, {.width = DEPTH_SIZE, .height = DEPTH_SIZE, .format = graphics::texture_format_t::depth32f, .usage = graphics::TEXTURE_USAGE_DEPTH_TARGET | graphics::TEXTURE_USAGE_SAMPLED, .label = "occluders' depth"});
    culler->pyramid = graphics::make_texture(gpu, {.width = LEVEL0_SIZE, .height = LEVEL0_SIZE, .format = graphics::texture_format_t::r32f, .usage = graphics::TEXTURE_USAGE_SAMPLED, .mipmap_levels = LEVELS, .label = "depth pyramid"});
    culler->scratch = graphics::make_texture(gpu, {.width = LEVEL0_SIZE, .height = LEVEL0_SIZE, .format = graphics::texture_format_t::r32f, .usage = graphics::TEXTURE_USAGE_STORAGE_WRITE, .label = "pyramid scratch"});
    culler->depth_shader = graphics::make_shader(gpu, occlusion_depth_shader::description());
    graphics::pipeline_description_t depth = {};
    depth.shader = culler->depth_shader;
    depth.vertex_buffers[0].pitch = sizeof(vertex_t);
    depth.vertex_attributes[0] = {0, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, x)};
    depth.vertex_attributes[1] = {1, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, nx)};
    depth.cull = graphics::cull_t::back;
    depth.depth_test = true;
    depth.depth_write = true;
    depth.depth_format = graphics::texture_format_t::depth32f;
    depth.label = "occluders"; // no color format: the pass of depth alone decides it has none
    culler->depth_pipeline = graphics::make_pipeline(gpu, depth);
    culler->reduce_depth = graphics::make_compute_pipeline(gpu, occlusion_reduce_depth_shader::compute_description());
    culler->reduce_level = graphics::make_compute_pipeline(gpu, occlusion_reduce_level_shader::compute_description());
    culler->cull = graphics::make_compute_pipeline(gpu, occlusion_cull_shader::compute_description());
    return graphics::is_valid(gpu, culler->vertices) && graphics::is_valid(gpu, culler->indices) && graphics::is_valid(gpu, culler->instances) && graphics::is_valid(gpu, culler->draws) && graphics::is_valid(gpu, culler->drawn) &&
           graphics::is_valid(gpu, culler->depth) && graphics::is_valid(gpu, culler->pyramid) && graphics::is_valid(gpu, culler->scratch) && handle_is_valid(culler->depth_pipeline.handle) && handle_is_valid(culler->reduce_depth.handle) &&
           handle_is_valid(culler->reduce_level.handle) && handle_is_valid(culler->cull.handle);
}

static void _culler_free(graphics::context_t gpu, culler_t *culler)
{
    graphics::destroy(gpu, culler->cull);
    graphics::destroy(gpu, culler->reduce_level);
    graphics::destroy(gpu, culler->reduce_depth);
    graphics::destroy(gpu, culler->depth_pipeline);
    graphics::destroy(gpu, culler->depth_shader);
    graphics::destroy(gpu, culler->scratch);
    graphics::destroy(gpu, culler->pyramid);
    graphics::destroy(gpu, culler->depth);
    graphics::destroy(gpu, culler->drawn);
    graphics::destroy(gpu, culler->draws);
    graphics::destroy(gpu, culler->instances);
    graphics::destroy(gpu, culler->indices);
    graphics::destroy(gpu, culler->vertices);
    *culler = {};
}

static graphics::bindings_t _instance_bindings(const culler_t &culler)
{
    graphics::bindings_t bindings = {};
    bindings.vertex_buffers[0] = culler.vertices;
    bindings.index_buffer = culler.indices;
    bindings.vertex.storage_buffers[0] = culler.instances;
    return bindings;
}

// The cull of one frame, recorded on `commands`: the walls' depth (none when `walls` is false), the pyramid level by
// level, and the cull writing every box's record and the count. `culling` false draws every box.
static void _culler_record(graphics::commands_t commands, const culler_t &culler, const matrix4_t &view_projection, bool walls, bool culling)
{
    const uint32_t zero = 0;
    graphics::update(commands, culler.drawn, &zero, sizeof(zero));

    graphics::pass_description_t occluders = {};
    occluders.depth_only = true;                                                         // no color target
    occluders.depth = {.texture = culler.depth, .load = graphics::load_action_t::clear}; // cleared to 1: the farthest
    occluders.label = "occluders";
    graphics::begin_pass(commands, occluders);
    if (walls)
    {
        graphics::apply_pipeline(commands, culler.depth_pipeline);
        graphics::apply_bindings(commands, _instance_bindings(culler));
        occlusion_depth_shader::occluders uniforms = {};
        uniforms.view_projection = view_projection;
        graphics::apply_uniforms(commands, graphics::shader_stage_t::vertex, occlusion_depth_shader::occluders_SLOT, &uniforms, sizeof(uniforms));
        graphics::draw_indexed(commands, 0, PYCO_COUNT_OF(BOX_INDICES), 0, WALL_COUNT, BOX_COUNT); // the walls: records BOX_COUNT ..
    }
    graphics::end_pass(commands);

    // level 0 from the depth, each later level from the one above: computed into the scratch, copied into the pyramid
    for (uint32_t level = 0; level < LEVELS; level++)
    {
        uint32_t size = LEVEL0_SIZE >> level;
        graphics::compute_pass_description_t reduce = {};
        reduce.readwrite_textures[0].texture = culler.scratch;
        reduce.label = level == 0 ? "pyramid from depth" : "pyramid level";
        graphics::begin_compute_pass(commands, reduce);
        graphics::stage_bindings_t read = {};
        if (level == 0)
        {
            graphics::apply_compute_pipeline(commands, culler.reduce_depth);
            read.textures[0] = culler.depth; // gather reads it whatever its sampler filters: the default one serves
            occlusion_reduce_depth_shader::reduce uniforms = {};
            uniforms.size = size;
            graphics::apply_compute_bindings(commands, read);
            graphics::apply_uniforms(commands, graphics::shader_stage_t::compute, occlusion_reduce_depth_shader::reduce_SLOT, &uniforms, sizeof(uniforms));
        }
        else
        {
            graphics::apply_compute_pipeline(commands, culler.reduce_level);
            read.textures[0] = culler.pyramid; // load() by texel and level: no sampler reads it
            occlusion_reduce_level_shader::reduce uniforms = {};
            uniforms.size = size;
            uniforms.source = level - 1;
            graphics::apply_compute_bindings(commands, read);
            graphics::apply_uniforms(commands, graphics::shader_stage_t::compute, occlusion_reduce_level_shader::reduce_SLOT, &uniforms, sizeof(uniforms));
        }
        graphics::dispatch(commands, (size + 7) / 8, (size + 7) / 8);
        graphics::end_compute_pass(commands);
        graphics::copy_texture(commands, culler.scratch, culler.pyramid, {.destination_mipmap_level = level, .width = size, .height = size});
    }

    graphics::compute_pass_description_t cull = {};
    cull.readwrite_buffers[0].buffer = culler.draws;
    cull.readwrite_buffers[1].buffer = culler.drawn;
    cull.label = "cull";
    graphics::begin_compute_pass(commands, cull);
    graphics::apply_compute_pipeline(commands, culler.cull);
    graphics::stage_bindings_t read = {};
    read.textures[0] = culler.pyramid;
    read.storage_buffers[0] = culler.instances;
    graphics::apply_compute_bindings(commands, read);
    occlusion_cull_shader::culling uniforms = {};
    uniforms.view_projection = view_projection;
    uniforms.object_count = BOX_COUNT;
    uniforms.levels = LEVELS;
    uniforms.level0_size = LEVEL0_SIZE;
    uniforms.enabled = culling ? 1u : 0u;
    uniforms.index_count = PYCO_COUNT_OF(BOX_INDICES);
    graphics::apply_uniforms(commands, graphics::shader_stage_t::compute, occlusion_cull_shader::culling_SLOT, &uniforms, sizeof(uniforms));
    graphics::dispatch(commands, (BOX_COUNT + 63) / 64);
    graphics::end_compute_pass(commands);
}

// ---- the selftest's law, on the CPU ------------------------------------------------------------------------------------

// Where a point lands in the pyramid's level 0, and its depth; false when it lies behind the eye.
static bool _project(const matrix4_t &view_projection, vector3_t point, float32_t *x, float32_t *y, float32_t *depth)
{
    vector4_t clip = view_projection * vector4_t{point.x, point.y, point.z, 1.0f};
    if (clip.w <= 0.0001f)
    {
        return false;
    }
    *x = (clip.x / clip.w * 0.5f + 0.5f) * (float32_t)LEVEL0_SIZE;
    *y = (0.5f - clip.y / clip.w * 0.5f) * (float32_t)LEVEL0_SIZE;
    *depth = clip.z / clip.w;
    return true;
}

// **The boxes the pyramid must find hidden** behind wall 0, the cull kernel's own test made on the CPU: the box's
// rectangle at level 0, the level its size picks, and the texels it reads there - every one of them inside the
// wall's front face (shrunk by a texel for the raster's edge) and the box wholly behind that face. Boxes near the
// wall's edges the pyramid may keep (it is conservative: it reads up to two texels a side, past the box); these it
// may not.
static bool _surely_hidden(const matrix4_t &view_projection, const instance_t &box)
{
    float32_t low_x = 1.0e30f, low_y = 1.0e30f, high_x = -1.0e30f, high_y = -1.0e30f, nearest = 1.0f;
    for (uint32_t corner = 0; corner < 8; corner++)
    {
        vector3_t point = {box.center.x + ((corner & 1u) ? 1.0f : -1.0f) * box.half_extent.x, box.center.y + ((corner & 2u) ? 1.0f : -1.0f) * box.half_extent.y, box.center.z + ((corner & 4u) ? 1.0f : -1.0f) * box.half_extent.z};
        float32_t x = 0, y = 0, depth = 0;
        if (!_project(view_projection, point, &x, &y, &depth))
        {
            return false;
        }
        low_x = fminf(low_x, x);
        low_y = fminf(low_y, y);
        high_x = fmaxf(high_x, x);
        high_y = fmaxf(high_y, y);
        nearest = fminf(nearest, depth);
    }
    const float32_t last = (float32_t)(LEVEL0_SIZE - 1);
    low_x = fminf(fmaxf(low_x, 0.0f), last);
    low_y = fminf(fmaxf(low_y, 0.0f), last);
    high_x = fminf(fmaxf(high_x, 0.0f), last);
    high_y = fminf(fmaxf(high_y, 0.0f), last);
    float32_t extent = fmaxf(high_x - low_x, high_y - low_y);
    uint32_t level = 0;
    while (level + 1 < LEVELS && (float32_t)(1u << level) < extent)
    {
        level++;
    }
    // the level-0 texels the read covers
    float32_t read_low_x = (float32_t)(((uint32_t)low_x >> level) << level);
    float32_t read_low_y = (float32_t)(((uint32_t)low_y >> level) << level);
    float32_t read_high_x = (float32_t)((((uint32_t)high_x >> level) + 1) << level);
    float32_t read_high_y = (float32_t)((((uint32_t)high_y >> level) + 1) << level);
    // wall 0's front face, the side toward the eye
    const wall_t &wall = WALLS[0];
    float32_t face_low_x = 1.0e30f, face_low_y = 1.0e30f, face_high_x = -1.0e30f, face_high_y = -1.0e30f, face_far = 0.0f;
    for (uint32_t corner = 0; corner < 4; corner++)
    {
        vector3_t point = {wall.center.x + ((corner & 1u) ? 1.0f : -1.0f) * wall.half_extent.x, wall.center.y + ((corner & 2u) ? 1.0f : -1.0f) * wall.half_extent.y, wall.center.z - wall.half_extent.z};
        float32_t x = 0, y = 0, depth = 0;
        if (!_project(view_projection, point, &x, &y, &depth))
        {
            return false;
        }
        face_low_x = fminf(face_low_x, x);
        face_low_y = fminf(face_low_y, y);
        face_high_x = fmaxf(face_high_x, x);
        face_high_y = fmaxf(face_high_y, y);
        face_far = fmaxf(face_far, depth);
    }
    bool inside = read_low_x >= face_low_x + 1.0f && read_low_y >= face_low_y + 1.0f && read_high_x <= face_high_x - 1.0f && read_high_y <= face_high_y - 1.0f;
    return inside && nearest > face_far;
}

// ---- the selftest: the application up, no window ------------------------------------------------------------------

const vector3_t SELFTEST_EYE = {0.0f, 1.0f, -20.0f};
const vector3_t SELFTEST_TARGET = {0.0f, 1.0f, 0.0f};

struct selftest_reads_t
{
    graphics::read_request_t draws;
    graphics::read_request_t drawn;
};

static bool _take(graphics::context_t gpu, graphics::read_request_t request, uint32_t expected, void **data)
{
    uint32_t size = 0;
    if (!graphics::read_wait(gpu, request) || !graphics::read_take(gpu, request, allocator_default(), data, &size))
    {
        log_error("occlusion selftest: %s", error());
        return false;
    }
    if (size != expected)
    {
        log_error("occlusion selftest: %u byte(s) read, %u asked", size, expected);
        free(allocator_default(), *data, size);
        *data = nullptr;
        return false;
    }
    return true;
}

static int32_t _selftest()
{
    graphics::context_t gpu = graphics::create({.debug = true}); // no window: a device is enough to cull, draw and read back
    culler_t culler = {};
    if (!graphics::is_valid(gpu) || !_culler_make(gpu, &culler))
    {
        log_error("occlusion selftest: %s", error());
        _culler_free(gpu, &culler);
        graphics::destroy(gpu);
        return 1;
    }
    // the witness: every instance's id, the nearest kept, at the culling view's own projection
    graphics::shader_t id_shader = graphics::make_shader(gpu, occlusion_ids_shader::description());
    graphics::pipeline_description_t ids = {};
    ids.shader = id_shader;
    ids.vertex_buffers[0].pitch = sizeof(vertex_t);
    ids.vertex_attributes[0] = {0, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, x)};
    ids.vertex_attributes[1] = {1, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, nx)};
    ids.cull = graphics::cull_t::back;
    ids.depth_test = true;
    ids.depth_write = true;
    ids.color_target_formats[0] = graphics::texture_format_t::r32u;
    ids.depth_format = graphics::texture_format_t::depth32f;
    ids.label = "witness";
    graphics::pipeline_t id_pipeline = graphics::make_pipeline(gpu, ids);
    graphics::texture_t id_target = graphics::make_texture(gpu, {.width = SELFTEST_SIZE, .height = SELFTEST_SIZE, .format = graphics::texture_format_t::r32u, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET, .label = "witness ids"});
    graphics::texture_t id_depth = graphics::make_texture(gpu, {.width = SELFTEST_SIZE, .height = SELFTEST_SIZE, .format = graphics::texture_format_t::depth32f, .usage = graphics::TEXTURE_USAGE_DEPTH_TARGET, .label = "witness depth"});
    // and the boxes drawn through the records, as the window draws them
    graphics::shader_t scene_shader = graphics::make_shader(gpu, occlusion_scene_shader::description());
    graphics::pipeline_description_t scene = ids;
    scene.shader = scene_shader;
    scene.color_target_formats[0] = graphics::texture_format_t::rgba8;
    scene.label = "scene";
    graphics::pipeline_t scene_pipeline = graphics::make_pipeline(gpu, scene);
    graphics::texture_t color_target = graphics::make_texture(gpu, {.width = SELFTEST_SIZE, .height = SELFTEST_SIZE, .usage = graphics::TEXTURE_USAGE_COLOR_TARGET, .label = "scene"});
    if (!handle_is_valid(id_pipeline.handle) || !handle_is_valid(scene_pipeline.handle) || !graphics::is_valid(gpu, id_target) || !graphics::is_valid(gpu, id_depth) || !graphics::is_valid(gpu, color_target))
    {
        log_error("occlusion selftest: %s", error());
        return 1;
    }
    const matrix4_t view_projection = _view_projection(SELFTEST_EYE, SELFTEST_TARGET, 1.0f);
    graphics::commands_t commands = graphics::begin_commands(gpu);
    // the witness
    graphics::pass_description_t witness = {};
    witness.color_targets[0].texture = id_target;
    witness.depth.texture = id_depth;
    witness.depth.discard = true;
    witness.label = "witness";
    graphics::begin_pass(commands, witness);
    graphics::apply_pipeline(commands, id_pipeline);
    graphics::apply_bindings(commands, _instance_bindings(culler));
    occlusion_ids_shader::witness witness_uniforms = {};
    witness_uniforms.view_projection = view_projection;
    graphics::apply_uniforms(commands, graphics::shader_stage_t::vertex, occlusion_ids_shader::witness_SLOT, &witness_uniforms, sizeof(witness_uniforms));
    graphics::draw_indexed(commands, 0, PYCO_COUNT_OF(BOX_INDICES), 0, INSTANCE_COUNT, 0);
    graphics::end_pass(commands);
    graphics::read_request_t id_read = graphics::request_read(commands, id_target);
    // three culls of the same view: with the walls, with the culling off, and with no walls
    selftest_reads_t reads[3] = {};
    const bool walls[3] = {true, true, false};
    const bool culling[3] = {true, false, true};
    for (uint32_t run = 0; run < 3; run++)
    {
        _culler_record(commands, culler, view_projection, walls[run], culling[run]);
        reads[run].draws = graphics::request_read(commands, culler.draws);
        reads[run].drawn = graphics::request_read(commands, culler.drawn);
    }
    // the first cull's records drawn as the window draws them: the indirect draw itself, with the walls
    _culler_record(commands, culler, view_projection, true, true);
    graphics::pass_description_t pass = {};
    pass.color_targets[0].texture = color_target;
    pass.depth.texture = id_depth;
    pass.depth.discard = true;
    pass.label = "scene";
    graphics::begin_pass(commands, pass);
    graphics::apply_pipeline(commands, scene_pipeline);
    graphics::apply_bindings(commands, _instance_bindings(culler));
    occlusion_scene_shader::scene scene_uniforms = {};
    scene_uniforms.view_projection = view_projection;
    scene_uniforms.light_direction = vector3_normalize({-0.4f, 0.8f, -0.6f});
    graphics::apply_uniforms(commands, graphics::shader_stage_t::vertex, occlusion_scene_shader::scene_SLOT, &scene_uniforms, sizeof(scene_uniforms));
    graphics::apply_uniforms(commands, graphics::shader_stage_t::fragment, occlusion_scene_shader::scene_SLOT, &scene_uniforms, sizeof(scene_uniforms));
    graphics::draw_indexed_indirect(commands, culler.draws, 0, BOX_COUNT);
    graphics::draw_indexed(commands, 0, PYCO_COUNT_OF(BOX_INDICES), 0, WALL_COUNT, BOX_COUNT);
    graphics::end_pass(commands);
    bool ok = graphics::submit(commands);

    void *id_data = nullptr;
    void *draws_data[3] = {};
    void *drawn_data[3] = {};
    ok = ok && _take(gpu, id_read, SELFTEST_SIZE * SELFTEST_SIZE * sizeof(uint32_t), &id_data);
    for (uint32_t run = 0; run < 3; run++)
    {
        ok = ok && _take(gpu, reads[run].draws, BOX_COUNT * RECORD_UINTS * sizeof(uint32_t), &draws_data[run]) && _take(gpu, reads[run].drawn, sizeof(uint32_t), &drawn_data[run]);
    }
    uint32_t failures = ok ? 0 : 1;
    if (ok)
    {
        uint32_t texels[INSTANCE_COUNT + 1] = {}; // the witness: each instance's visible texels, by id
        const uint32_t *id_texels = (const uint32_t *)id_data;
        for (uint32_t texel = 0; texel < SELFTEST_SIZE * SELFTEST_SIZE; texel++)
        {
            texels[id_texels[texel] <= INSTANCE_COUNT ? id_texels[texel] : 0]++;
        }
        instance_t instances[INSTANCE_COUNT] = {};
        _fill_instances(instances);
        const char *names[3] = {"with the walls", "with the culling off", "with no walls"};
        for (uint32_t run = 0; run < 3; run++)
        {
            const uint32_t *records = (const uint32_t *)draws_data[run];
            uint32_t drawn = 0, seen_cut = 0, sure_kept = 0, sure = 0, seen = 0, malformed = 0;
            for (uint32_t box = 0; box < BOX_COUNT; box++)
            {
                const uint32_t *record = records + box * RECORD_UINTS;
                bool draws_it = record[1] == 1;
                malformed += record[0] == PYCO_COUNT_OF(BOX_INDICES) && record[1] <= 1 && record[2] == 0 && record[3] == 0 && record[4] == box ? 0 : 1;
                drawn += draws_it ? 1 : 0;
                bool visible = texels[box + 1] > 0;
                seen += visible ? 1 : 0;
                if (visible && !draws_it && run == 0)
                {
                    log_error("occlusion selftest: box %u has %u visible texel(s) and was cut", box, texels[box + 1]);
                    seen_cut++;
                }
                bool hidden = run == 0 && _surely_hidden(view_projection, instances[box]);
                sure += hidden ? 1 : 0;
                if (hidden && draws_it)
                {
                    log_error("occlusion selftest: box %u is wholly behind the front wall and was drawn", box);
                    sure_kept++;
                }
            }
            uint32_t counted = *(const uint32_t *)drawn_data[run];
            bool law = malformed == 0 && counted == drawn && (run == 0 ? seen_cut == 0 && sure_kept == 0 && sure >= 10 && drawn < BOX_COUNT : drawn == BOX_COUNT);
            log_info("occlusion selftest: %s: %u of %u boxes drawn (the cull counted %u); %u with a visible texel; %u the front wall surely hides; %u record(s) malformed%s", names[run], drawn, BOX_COUNT, counted, seen, sure, malformed, law ? "" : "  <- FAIL");
            failures += law ? 0 : 1;
        }
    }
    if (id_data)
    {
        free(allocator_default(), id_data, SELFTEST_SIZE * SELFTEST_SIZE * sizeof(uint32_t));
    }
    for (uint32_t run = 0; run < 3; run++)
    {
        if (draws_data[run])
        {
            free(allocator_default(), draws_data[run], BOX_COUNT * RECORD_UINTS * sizeof(uint32_t));
        }
        if (drawn_data[run])
        {
            free(allocator_default(), drawn_data[run], sizeof(uint32_t));
        }
    }
    graphics::destroy(gpu, color_target);
    graphics::destroy(gpu, scene_pipeline);
    graphics::destroy(gpu, scene_shader);
    graphics::destroy(gpu, id_depth);
    graphics::destroy(gpu, id_target);
    graphics::destroy(gpu, id_pipeline);
    graphics::destroy(gpu, id_shader);
    _culler_free(gpu, &culler);
    graphics::destroy(gpu);
    log_info("occlusion selftest: %s", failures == 0 ? "pass" : "FAIL");
    return failures == 0 ? 0 : 1;
}

// ---- the window ----------------------------------------------------------------------------------------------------

int main(int argument_count, char **arguments)
{
    _build_box();
    bool selftest = false;
    for (int argument_index = 1; argument_index < argument_count; argument_index++)
    {
        selftest = selftest || strcmp(arguments[argument_index], "--selftest") == 0;
    }
    if (!application::init({.no_gamepads = selftest}))
    {
        log_error("%s", error());
        return 1;
    }
    if (selftest)
    {
        int32_t result = _selftest();
        application::shutdown();
        return result;
    }

    application::window_t window = application::make_window({.title = "pyco base - occlusion"});
    graphics::context_t gpu = graphics::create({.debug = true});
    if (!application::is_valid(window) || !graphics::is_valid(gpu) || !graphics::claim(gpu, window, {.depth_format = graphics::texture_format_t::depth32f}))
    {
        log_error("%s", error());
        return 1;
    }
    culler_t culler = {};
    graphics::shader_t scene_shader = graphics::make_shader(gpu, occlusion_scene_shader::description());
    graphics::pipeline_description_t scene = {};
    scene.shader = scene_shader;
    scene.vertex_buffers[0].pitch = sizeof(vertex_t);
    scene.vertex_attributes[0] = {0, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, x)};
    scene.vertex_attributes[1] = {1, 0, graphics::vertex_format_t::float3, offsetof(vertex_t, nx)};
    scene.cull = graphics::cull_t::back;
    scene.depth_test = true;
    scene.depth_write = true;
    scene.label = "scene"; // its formats unset: the window's pass decides them
    graphics::pipeline_t scene_pipeline = graphics::make_pipeline(gpu, scene);
    ui::context_t panel = ui::create({.graphics = gpu, .window = window, .no_inspector_shortcut = true});
    if (!_culler_make(gpu, &culler) || !handle_is_valid(scene_pipeline.handle) || !ui::is_valid(panel))
    {
        log_error("%s", error());
        return 1;
    }

    bool culling = true;
    bool frozen = false;
    matrix4_t culling_view = {}; // the view the walls' depth and the test use: the camera's, or the one frozen
    uint32_t drawn = 0;
    bool counted = false;
    graphics::read_request_t pending = {}; // one in flight at a time, taken when the GPU is done
    float32_t time = 0.0f;

    while (application::poll())
    {
        if (application::key_pressed(window, application::key_t::escape))
        {
            application::request_quit();
        }
        time += application::delta_time();

        ui::builder_t frame_panel = ui::begin(panel);
        ui::begin_box(frame_panel, {.id = "readout", .gap = ui::points(4.0f), .padding = ui::edges(12.0f, 10.0f), .position = ui::position_t::absolute});
        ui::text(frame_panel, counted ? ui::format(frame_panel, "%u of %u boxes drawn", drawn, BOX_COUNT) : "counting...");
        ui::checkbox(frame_panel, "culling", &culling);
        ui::checkbox(frame_panel, "freeze the culling view", &frozen);
        ui::text(frame_panel, "the occluders are the walls: a renderer would use the depth it drew last frame");
        ui::end_box(frame_panel);
        ui::end(frame_panel);

        graphics::commands_t frame = graphics::begin_frame(gpu);
        if (!handle_is_valid(frame.handle))
        {
            continue;
        }
        if (graphics::begin_window(frame, window))
        {
            int32_t width = 0, height = 0;
            application::pixel_size(window, &width, &height);
            float32_t angle = time * 0.2f;
            matrix4_t view_projection = _view_projection({sinf(angle) * 20.0f, 6.0f, -cosf(angle) * 20.0f}, {0.0f, 0.5f, 0.0f}, (float32_t)width / (float32_t)height);
            if (!frozen)
            {
                culling_view = view_projection;
            }
            _culler_record(frame, culler, culling_view, true, culling);
            if (!handle_is_valid(pending.handle))
            {
                pending = graphics::request_read(frame, culler.drawn);
            }

            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = color(0.05f, 0.06f, 0.08f);
            pass.depth.texture = graphics::swapchain_depth(frame);
            pass.label = "scene";
            graphics::begin_pass(frame, pass);
            graphics::apply_pipeline(frame, scene_pipeline);
            graphics::apply_bindings(frame, _instance_bindings(culler));
            occlusion_scene_shader::scene uniforms = {};
            uniforms.view_projection = view_projection;
            uniforms.light_direction = vector3_normalize({-0.4f, 0.8f, -0.6f});
            graphics::apply_uniforms(frame, graphics::shader_stage_t::vertex, occlusion_scene_shader::scene_SLOT, &uniforms, sizeof(uniforms));
            graphics::apply_uniforms(frame, graphics::shader_stage_t::fragment, occlusion_scene_shader::scene_SLOT, &uniforms, sizeof(uniforms));
            graphics::draw_indexed_indirect(frame, culler.draws, 0, BOX_COUNT);                     // every box, its instance count the cull's
            graphics::draw_indexed(frame, 0, PYCO_COUNT_OF(BOX_INDICES), 0, WALL_COUNT, BOX_COUNT); // the walls
            graphics::end_pass(frame);
            ui::render(panel, frame); // its own depth-less pass over the backbuffer
            graphics::end_window(frame);
        }
        graphics::end_frame(frame);

        if (handle_is_valid(pending.handle) && graphics::read_ready(gpu, pending))
        {
            void *data = nullptr;
            uint32_t size = 0;
            if (graphics::read_take(gpu, pending, allocator_default(), &data, &size) && size == sizeof(uint32_t))
            {
                drawn = *(const uint32_t *)data;
                counted = true;
            }
            if (data)
            {
                free(allocator_default(), data, size);
            }
            graphics::destroy(gpu, pending); // taken (a no-op), or a take refused: not asked again
            pending = {};
        }
    }

    graphics::destroy(gpu, pending);
    ui::destroy(panel);
    graphics::destroy(gpu, scene_pipeline);
    graphics::destroy(gpu, scene_shader);
    _culler_free(gpu, &culler);
    graphics::destroy(gpu);
    application::destroy(window);
    application::shutdown();
    return 0;
}
