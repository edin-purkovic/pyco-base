#pragma once
// pyco_base/src/graphics/internal.h - the module's private state, shared by the files in
// pyco_base/src/graphics/: graphics.cpp (the context and the registry, the device's
// capabilities, the SDL escape hatches), formats.cpp (every enum translated to SDL's and
// back), resources.cpp (buffers, textures, samplers, shaders, pipelines: make, reload,
// destroy), texture_files.cpp (KTX2 and load_texture), uploads.cpp (the per-thread staging
// ring, the copy pass, update), commands.cpp (command buffers, the render and compute
// passes, bindings and draws), transfers.cpp (copy, blit, mipmaps, readback), records.cpp
// (the per-draw record arena and its storage buffer) and swapchain.cpp (claimed windows,
// the frame, present mode and composition). Never public.
//
// What other modules reach for - _device, _close_copy_pass, _flush_thread_uploads,
// _claimed_by - stays in ../internal.h, since ui and jobs are the ones asking. This header
// is the half nothing outside graphics may see.
//
// Like ui, graphics is a context module: the state is per context in a registry pool that
// stays static in graphics.cpp, and every other file reaches it through the accessors below.

#include "../internal.h"

namespace pyco
{
    namespace graphics
    {

        struct buffer_slot_t
        {
            SDL_GPUBuffer *buffer;
            uint32_t size;
            uint32_t usage;
        };

        struct texture_slot_t
        {
            SDL_GPUTexture *texture;
            uint32_t width;
            uint32_t height;
            uint32_t layers; // array layers, cube faces or 3D depth
            texture_type_t type;
            texture_format_t format;
            uint32_t usage;
            uint32_t mipmap_levels;
            uint32_t sample_count;
            uint64_t bytes; // what statistics counts it as: levels x layers x samples (_texture_bytes)
        };

        struct sampler_slot_t
        {
            SDL_GPUSampler *sampler;
        };

        // What a stage declares it will read. Kept so apply_bindings can say which slot is
        // empty instead of leaving a short binding to the driver.
        struct stage_counts_t
        {
            uint32_t samplers;
            uint32_t storage_textures;
            uint32_t storage_buffers;
        };

        // **A shader's stages, counted**: held by the shader while its handle lives and by every
        // pipeline made from it, since a pipeline builds a new pass shape from them whenever it meets one. destroy(shader)
        // ends the handle and gives its count back; the last holder releases the SDL shaders. reload(shader) makes a new
        // record and moves the shader and its pipelines onto it.
        struct shader_stages_t
        {
            SDL_GPUShader *vertex;
            SDL_GPUShader *fragment;
            bool record_index; // the vertex stage reads @record_index (shader_stage_description_t::record_index)
            stage_counts_t vertex_counts;
            stage_counts_t fragment_counts;
            uint32_t holders; // under resource_mutex
        };

        struct shader_slot_t
        {
            shader_stages_t *stages;
        };

        // What a pipeline has to match in a pass: pass_info_t without its size. A color count of 0 is a
        // shape too, for a pass of depth alone.
        struct pass_shape_t
        {
            uint32_t color_count;
            texture_format_t color_formats[MAXIMUM_COLOR_TARGETS]; // none past color_count
            texture_format_t depth_format;                         // none: no depth target
            uint32_t sample_count;
        };

        struct pipeline_shape_t
        {
            pass_shape_t shape;
            SDL_GPUGraphicsPipeline *pipeline;
        };

        // **A pipeline is its description and the shapes it was built for**: apply_pipeline finds the
        // open pass's shape or builds it, on any thread. The table only grows between reloads: an entry is written,
        // then `shape_count` published, so a reader takes the count and reads the entries below it with no lock; a
        // build takes resource_mutex and looks again. reload replaces every entry, so it never runs while another
        // thread records with these pipelines.
        struct pipeline_slot_t
        {
            pipeline_description_t description;
            shader_stages_t *stages; // counted; null for a free slot
            pipeline_shape_t shapes[MAXIMUM_PIPELINE_SHAPES];
            atomic_int32_t shape_count;
            char label[64];
        };

        // **A read from the GPU, asked and collected**. The download is recorded into commands' copy pass
        // into a transfer buffer of the request's own; the submit of those commands gives every request on them one
        // fence, shared and counted (`read_fence_t`); the take maps the transfer buffer, copies out and frees it all. Its
        // state moves under resource_mutex; the SDL calls - query, wait, map - are the device's, safe on any thread.
        struct read_fence_t
        {
            SDL_GPUFence *fence;
            uint32_t holders; // the requests it answers; the last to go releases it (under resource_mutex)
        };

        enum class read_state_t : uint32_t
        {
            recorded = 0, // on commands not yet submitted
            submitted,    // its fence says when
            failed,       // the submit was refused, or the commands cancelled: it never will be ready
        };

        struct read_slot_t
        {
            SDL_GPUTransferBuffer *transfer; // the download's, the request's own; null for a free slot
            uint32_t size;                   // bytes in it
            commands_t commands;             // recorded on, until their submit
            read_fence_t *fence;             // from that submit
            read_state_t state;
            bool taking;  // a take in progress on some thread: one take a request
            bool texture; // a texture's region (else a buffer's range)
            texture_format_t format;
            uint32_t width; // the region, for the image overload's conversion
            uint32_t height;
        };

        // Per-draw records (records_t): a CPU arena appended between passes and the storage
        // buffer it is uploaded into before the frame's next pass, both growing together.
        struct records_slot_t
        {
            buffer_t buffer; // BUFFER_USAGE_STORAGE, recreated larger in place on growth (the handle stays)
            uint32_t stride;
            uint32_t capacity; // records
            uint8_t *data;     // capacity * stride
            uint32_t count;    // appended since the last end_frame
            uint32_t uploaded; // of those, already in the buffer
            bool cycle;        // the next upload cycles the buffer: the previous frame may still read it
            char label[64];
        };

        struct compute_pipeline_slot_t
        {
            SDL_GPUComputePipeline *pipeline;
        };

        // Per claimed window: its swapchain, the backbuffer frames render into (blitted at
        // end_window; swapchain textures are write-only) and the optional depth texture.
        struct window_state_t
        {
            application::window_t window;
            SDL_Window *sdl;
            SDL_GPUTextureFormat swapchain_format_sdl;
            texture_format_t swapchain_format;
            texture_format_t depth_format; // none -> no depth
            texture_t depth;
            uint32_t depth_width;
            uint32_t depth_height;
            texture_t backbuffer;
            uint32_t backbuffer_width;
            uint32_t backbuffer_height;
            uint32_t sample_count;       // > 1: backbuffer passes render into `multisample` and resolve into `backbuffer`
            texture_t multisample;       // same size and format as the backbuffer, sample_count samples
            present_mode_t present_mode; // in effect
            composition_t composition;   // in effect; decides swapchain_format
            // per frame, inside begin_window / end_window
            SDL_GPUTexture *swapchain_texture;
            uint32_t swapchain_width;
            uint32_t swapchain_height;
            bool screenshot_requested;
            char screenshot_path[1024];
        };

        // What recording counted: on the commands by the thread recording them, summed into the context's
        // under its lock at the submit, and moved to the frame's at end_frame. statistics_t says each.
        struct counts_t
        {
            uint32_t render_passes;
            uint32_t compute_passes;
            uint32_t copy_passes;
            uint32_t draws;
            uint64_t instances;
            uint32_t dispatches;
            uint32_t pipelines_applied;
            uint32_t pipeline_shapes_built;
            uint32_t bindings_applied;
            uint64_t bytes_uploaded;
            uint32_t reads_requested;
            uint32_t staging_cycles;
            uint32_t dedicated_transfers;
            uint32_t commands_submitted;
        };

        inline void _add_counts(counts_t *into, const counts_t &from)
        {
            into->render_passes += from.render_passes;
            into->compute_passes += from.compute_passes;
            into->copy_passes += from.copy_passes;
            into->draws += from.draws;
            into->instances += from.instances;
            into->dispatches += from.dispatches;
            into->pipelines_applied += from.pipelines_applied;
            into->pipeline_shapes_built += from.pipeline_shapes_built;
            into->bindings_applied += from.bindings_applied;
            into->bytes_uploaded += from.bytes_uploaded;
            into->reads_requested += from.reads_requested;
            into->staging_cycles += from.staging_cycles;
            into->dedicated_transfers += from.dedicated_transfers;
            into->commands_submitted += from.commands_submitted;
        }

        // One SDL command buffer: the frame's, one a job began, or a thread's implicit upload
        // commands. Recording calls take the handle; the slot remembers what is open on it.
        struct commands_slot_t
        {
            SDL_GPUCommandBuffer *command_buffer;
            uint64_t thread_id; // SDL: a command buffer is used and submitted on the thread that acquired it
            SDL_GPURenderPass *pass;
            SDL_GPUComputePass *compute_pass;
            SDL_GPUCopyPass *copy; // open copy pass collecting uploads and copies; closed before any other pass, a blit or the submit
            bool in_pass;
            bool in_compute_pass;
            bool frame;                 // begin_frame's commands: windows may be begun on them
            bool acquired;              // frame commands that took a swapchain texture: SDL cancels them never, they are submitted
            bool upload;                // a thread's implicit upload commands (update(gpu, ...) outside a frame), submitted by flush()
            int32_t current_window;     // frame commands: index into windows inside begin_window / end_window, else -1
            bool record_index_pipeline; // the applied pipeline reads @record_index: draws are checked against RECORD_INDEX_CAPACITY
            bool pass_debug_group;      // a labelled pass pushed a debug group that end_pass / end_compute_pass has to pop
            bool pipeline_applied;      // a pipeline is bound in this pass, the counts below its shader's: draws without one are refused
            bool scissor_empty;         // the last scissor, cut to the pass's target, held nothing: draws draw nothing until the next
            bool viewport_whole;        // the open pass's viewport is its whole target, one unit a pixel: as a pass begins, or set so
            stage_counts_t vertex_counts;
            stage_counts_t fragment_counts;
            pass_info_t pass_info; // the open render pass's targets (pass_info())
            counts_t counts;       // what was recorded on them, summed into the context's at the submit
            uint32_t reads;        // read requests recorded on them: their submit acquires a fence for them
        };

        // Per thread: the staging ring its uploads are copied through and its implicit upload
        // commands. Claimed by thread id on first use, kept until the context is destroyed.
        struct staging_t
        {
            atomic_int64_t thread_id; // 0 = free
            SDL_GPUTransferBuffer *buffer;
            uint32_t used;
            bool cycle_next;            // something was submitted since the last map: the next map cycles the backing
            commands_t upload_commands; // open implicit upload commands, or invalid
        };

        struct graphics_context_t
        {
            bool initialized;
            context_t self; // this context's handle, for internal calls into the public API
            uint32_t context_id;
            SDL_GPUDevice *device;
            allocator_t *allocator;
            mutex_t resource_mutex;  // pool_alloc / pool_release and staging claims happen on any thread
            uint32_t begun_commands; // of `commands`, the app's own (begin_commands, the frame) - MAXIMUM_COMMANDS at most; the rest of the pool is the implicit upload commands' (under resource_mutex)

            window_state_t windows[application::MAXIMUM_WINDOWS];

            pool_t<buffer_slot_t> buffers;
            pool_t<texture_slot_t> textures;
            pool_t<sampler_slot_t> samplers;
            pool_t<shader_slot_t> shaders;
            pool_t<pipeline_slot_t> pipelines;
            pool_t<compute_pipeline_slot_t> compute_pipelines;
            pool_t<commands_slot_t> commands;
            pool_t<records_slot_t> records;
            pool_t<read_slot_t> reads;
            staging_t stagings[MAXIMUM_UPLOAD_THREADS];

            uint32_t shader_formats;
            sampler_t default_sampler;
            buffer_t record_indices; // 0 .. RECORD_INDEX_CAPACITY - 1, the per-instance attribute behind @record_index; created with the first pipeline that reads it

            commands_t frame;            // the open frame commands, or invalid; touched only by the thread that began them
            atomic_int64_t frame_thread; // that thread's id, 0 when no frame is open (read from any thread)

            // statistics, every field under resource_mutex
            counts_t pending;       // the commands submitted since the last end_frame
            counts_t last;          // the last ended frame's
            uint64_t frames;        // end_frame calls
            uint64_t buffer_bytes;  // live buffers' sizes
            uint64_t texture_bytes; // live textures' bytes
            uint64_t staging_bytes; // the staging rings held

            // the device: SDL's words, copied at create into `allocator`, "" where it says nothing
            char *device_name;
            char *driver_version;
            char *driver_info;
        };

        // ---- the registry, graphics.cpp -------------------------------------------------

        graphics_context_t *_context_slot(context_t context); // null for an invalid handle
        graphics_context_t *_context_of(handle_t handle);     // the context a handle's context bits name
        uint32_t _context_capacity();                         // the registry's slots; 0 before the first create
        graphics_context_t *_context_at(uint32_t index);      // the initialized context in that slot, else null

        void _lock(graphics_context_t *state); // the resource mutex: pools and staging claims happen on any thread
        void _unlock(graphics_context_t *state);

        commands_slot_t *_commands_slot(commands_t commands, graphics_context_t **out_state, const char *function); // null + error() for an invalid handle
        commands_t _begin_commands(graphics_context_t *state, bool implicit);                                       // implicit: a thread's upload commands, in the room MAXIMUM_UPLOAD_THREADS keeps for them (commands.cpp)
        commands_slot_t *_frame_slot(graphics_context_t *state);                                                    // the open frame commands when this thread owns them
        window_state_t *_window_state(graphics_context_t *state, application::window_t window);
        window_state_t *_current_window(graphics_context_t *state, const commands_slot_t *slot);
        window_state_t *_format_window(graphics_context_t *state); // the format pipelines default to

        buffer_slot_t *_buffer_slot(graphics_context_t *state, buffer_t buffer);
        texture_slot_t *_texture_slot(graphics_context_t *state, texture_t texture);
        sampler_slot_t *_sampler_slot(graphics_context_t *state, sampler_t sampler);
        shader_slot_t *_shader_slot(graphics_context_t *state, shader_t shader);
        pipeline_slot_t *_pipeline_slot(graphics_context_t *state, pipeline_t pipeline);
        compute_pipeline_slot_t *_compute_pipeline_slot(graphics_context_t *state, compute_pipeline_t pipeline);
        records_slot_t *_records_slot(graphics_context_t *state, records_t records);

        // ---- the enum translation, formats.cpp ------------------------------------------

        texture_format_t _texture_format_from_sdl(SDL_GPUTextureFormat sdl_format);
        SDL_GPUVertexElementFormat _vertex_format_to_sdl(vertex_format_t format);
        SDL_GPUCompareOp _compare_to_sdl(compare_t compare, SDL_GPUCompareOp fallback);
        SDL_GPUBlendFactor _blend_factor_to_sdl(blend_factor_t factor, SDL_GPUBlendFactor fallback);
        SDL_GPUBlendOp _blend_op_to_sdl(blend_operation_t operation);
        SDL_GPUStencilOpState _stencil_face_to_sdl(const stencil_face_t &face);
        SDL_GPUFilter _filter_to_sdl(filter_t filter);
        SDL_GPUSamplerAddressMode _wrap_to_sdl(wrap_t wrap);
        SDL_GPUTextureType _texture_type_to_sdl(texture_type_t type);
        SDL_GPUSampleCount _sample_count_to_sdl(uint32_t count);
        SDL_GPUPrimitiveType _primitive_to_sdl(primitive_t primitive);
        SDL_GPULoadOp _load_action_to_sdl(load_action_t action);
        float32_t _half_to_float(uint16_t half); // readback of a half-float target
        uint8_t _unorm8(float32_t value);
        uint32_t _mipmap_extent(uint32_t extent, uint32_t level);

        // ---- the staging ring and the copy pass, uploads.cpp ----------------------------

        staging_t *_thread_staging(graphics_context_t *state, bool claim); // this thread's ring; claim = take a slot if it has none
        SDL_GPUCopyPass *_copy_pass(commands_slot_t *slot);                // the open copy pass, begun if there is none
        void _close_copy_pass(commands_slot_t *slot);
        commands_slot_t *_implicit_commands(graphics_context_t *state); // this thread's open frame, else its upload commands
        bool _complete_region(const texture_slot_t *slot, texture_region_t *region, const char *function);
        uint64_t _texture_bytes(texture_format_t format, uint32_t width, uint32_t height, uint32_t layers, texture_type_t type, uint32_t levels, uint32_t samples); // resources.cpp, statistics
        // A texture of one layer (one plane, for 3D) and one level: the only kind a write may cycle. SDL cycles the whole
        // texture, every layer and level (SDL_gpu.h "the entire texture will be cycled"), so a write to one part of a
        // larger texture that cycled it would leave every other part undefined.
        inline bool _single_subresource(const texture_slot_t *slot) { return slot->layers == 1 && slot->mipmap_levels == 1; }
        bool _upload_buffer(graphics_context_t *state, commands_slot_t *commands, SDL_GPUBuffer *destination, uint32_t offset, const void *data, uint32_t size, bool cycle);
        bool _upload_texture(graphics_context_t *state, commands_slot_t *commands, texture_slot_t *slot, const void *data, uint32_t size);

        // ---- across the remaining files -------------------------------------------------

        pass_shape_t _pass_shape(const pass_info_t &info);                                                                                                            // resources.cpp
        SDL_GPUGraphicsPipeline *_pipeline_for_shape(graphics_context_t *state, pipeline_slot_t *slot, const pass_shape_t &shape, const char *function, bool *built); // resources.cpp; found, or built under the lock; null + error()
        void _release_stages(graphics_context_t *state, shader_stages_t *stages);                                                                                     // resources.cpp; one holder gone, the last releases the SDL shaders
        bool _submit(graphics_context_t *state, commands_slot_t *slot, commands_t commands);                                                                          // commands.cpp; false + error() when SDL refused it, the handle dead either way
        bool _ensure_record_indices(graphics_context_t *state);                                                                                                       // records.cpp; the first @record_index pipeline creates the buffer
        void _flush_records(graphics_context_t *state, commands_slot_t *commands);
        void _reads_submitted(graphics_context_t *state, commands_t commands, SDL_GPUFence *fence); // transfers.cpp: the requests on these commands take the fence (null: the submit was refused, they fail)
        void _reads_free_all(graphics_context_t *state);                                            // transfers.cpp, at destroy: every request never taken freed, said once                                                                                    // records.cpp; what was appended before this pass

    } // namespace graphics
} // namespace pyco
