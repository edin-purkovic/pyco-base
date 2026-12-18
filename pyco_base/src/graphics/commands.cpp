// commands.cpp - command buffers and what is recorded into them: begin / submit / flush, the
// compute passes and their dispatches, the render passes, the debug groups, the bindings and
// the draws.

#include "internal.h"

namespace pyco
{
    namespace graphics
    {

        // The room is taken before SDL is asked, so a refusal costs no command buffer: an app's own commands count
        // against MAXIMUM_COMMANDS, a thread's implicit ones take the room the pool keeps past it.
        commands_t _begin_commands(graphics_context_t *state, bool implicit)
        {
            _lock(state);
            bool room = implicit || state->begun_commands < MAXIMUM_COMMANDS;
            handle_t handle = room ? pool_alloc(&state->commands) : handle_t{};
            if (handle_is_valid(handle) && !implicit)
            {
                state->begun_commands++;
            }
            _unlock(state);
            if (!handle_is_valid(handle))
            {
                set_error(implicit ? "graphics: no room for a thread's upload commands (MAXIMUM_UPLOAD_THREADS = %u)" : "begin_commands: too many open commands (MAXIMUM_COMMANDS = %u, the frame among them)", implicit ? MAXIMUM_UPLOAD_THREADS : MAXIMUM_COMMANDS);
                return {};
            }
            SDL_GPUCommandBuffer *command_buffer = SDL_AcquireGPUCommandBuffer(state->device);
            if (!command_buffer)
            {
                set_error("SDL_AcquireGPUCommandBuffer failed: %s", SDL_GetError());
                _lock(state);
                state->begun_commands -= implicit ? 0 : 1;
                pool_release(&state->commands, handle);
                _unlock(state);
                return {};
            }
            commands_slot_t *slot = pool_get(&state->commands, handle);
            slot->command_buffer = command_buffer;
            slot->thread_id = thread_id();
            slot->current_window = -1;
            slot->upload = implicit;
            return {handle};
        }

        commands_t begin_commands(context_t context)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("begin_commands: invalid graphics context");
                return {};
            }
            return _begin_commands(state, false);
        }

        // The commands go to the GPU, or say why not; either way they are gone and the handle is dead -
        // SDL leaves nothing of a command buffer it refused to submit for anyone to submit again.
        bool _submit(graphics_context_t *state, commands_slot_t *slot, commands_t commands)
        {
            PYCO_ASSERT(!slot->in_pass && !slot->in_compute_pass && "submit() with a pass still open");
            _close_copy_pass(slot);
            // Commands that carry read requests are submitted for a fence, which every request on them shares;
            // a refused submit fails them.
            bool submitted = false;
            if (slot->reads)
            {
                SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(slot->command_buffer);
                submitted = fence != nullptr;
                _reads_submitted(state, commands, fence);
            }
            else
            {
                submitted = SDL_SubmitGPUCommandBuffer(slot->command_buffer);
            }
            if (!submitted)
            {
                set_error("SDL_SubmitGPUCommandBuffer failed (%s): %s", slot->frame ? "the frame" : slot->upload ? "implicit commands"
                                                                                                                 : "begin_commands",
                          SDL_GetError());
            }
            staging_t *staging = _thread_staging(state, false);
            if (staging)
            {
                staging->cycle_next = true; // the submitted commands may read the ring: the next upload cycles it
                if (handle_equals(staging->upload_commands.handle, commands.handle))
                {
                    staging->upload_commands = {};
                }
            }
            _lock(state);
            state->begun_commands -= slot->upload ? 0 : 1;
            if (submitted)
            {
                slot->counts.commands_submitted++;
                _add_counts(&state->pending, slot->counts); // what reached the GPU: the frame that ends next says it
            }
            pool_release(&state->commands, commands.handle);
            _unlock(state);
            return submitted;
        }

        bool submit(commands_t commands)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "submit");
            if (!slot)
            {
                return false;
            }
            if (slot->frame)
            {
                return end_frame(commands);
            }
            if (slot->upload)
            {
                return _submit(state, slot, commands); // the thread's upload commands themselves: what flush() submits
            }
            // **Commands of one's own are submitted after the thread's uploads**: GPU order is submit order,
            // and what make_* with data and the context overloads recorded outside an open frame waits in this thread's
            // upload commands - so they go first, as begin_frame sends them before a frame. An upload made inside this
            // thread's open frame is the frame's and goes with it at end_frame: commands submitted before then run
            // before it, and record their own update() when they need it. Refused uploads are said; the commands are
            // submitted regardless (SDL's are submitted or cancelled, never left), and the answer is false.
            bool uploads = flush(state->self);
            char refused[LOG_BUFFER_SIZE] = {};
            if (!uploads)
            {
                snprintf(refused, sizeof(refused), "%s", error());
            }
            bool submitted = _submit(state, slot, commands);
            if (!uploads && submitted)
            {
                set_error("submit: this thread's pending uploads were refused, the commands submitted after them: %s", refused);
            }
            return uploads && submitted;
        }

        bool is_valid(commands_t commands)
        {
            graphics_context_t *state = _context_of(commands.handle);
            return state && handle_type(commands.handle) == handle_type_t::commands && pool_get(&state->commands, commands.handle) != nullptr;
        }

        bool flush(context_t context)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("flush: invalid graphics context");
                return false;
            }
            staging_t *staging = _thread_staging(state, false);
            if (!staging || !handle_is_valid(staging->upload_commands.handle))
            {
                return true;
            }
            commands_t commands = staging->upload_commands;
            commands_slot_t *slot = pool_get(&state->commands, commands.handle);
            if (!slot)
            {
                staging->upload_commands = {};
                return true;
            }
            return _submit(state, slot, commands);
        }

        // jobs: a worker's implicit uploads go out when its top-level job ends (every context).
        bool in_pass(commands_t commands)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "in_pass");
            return slot && slot->in_pass;
        }

        bool in_compute_pass(commands_t commands)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "in_compute_pass");
            return slot && slot->in_compute_pass;
        }

        // ---- compute ------------------------------------------------------------------

        void begin_compute_pass(commands_t commands, const compute_pass_description_t &description)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "begin_compute_pass");
            if (!slot)
            {
                return;
            }
            PYCO_ASSERT(!slot->in_pass && !slot->in_compute_pass && "begin_compute_pass() inside a pass");
            if (slot->frame)
            {
                _flush_records(state, slot);
            }
            _close_copy_pass(slot); // uploads recorded so far are ordered before this pass
            SDL_GPUStorageTextureReadWriteBinding textures[MAXIMUM_STORAGE_TEXTURES] = {};
            uint32_t texture_count = 0;
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_STORAGE_TEXTURES; slot_index++)
            {
                texture_slot_t *texture_slot = _texture_slot(state, description.readwrite_textures[slot_index].texture);
                if (!texture_slot)
                {
                    break;
                }
                textures[texture_count].texture = texture_slot->texture;
                textures[texture_count].mip_level = description.readwrite_textures[slot_index].mipmap_level;
                textures[texture_count].layer = description.readwrite_textures[slot_index].layer;
                textures[texture_count].cycle = description.readwrite_textures[slot_index].cycle;
                texture_count++;
            }
            SDL_GPUStorageBufferReadWriteBinding buffers[MAXIMUM_STORAGE_BUFFERS] = {};
            uint32_t buffer_count = 0;
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_STORAGE_BUFFERS; slot_index++)
            {
                buffer_slot_t *buffer_slot = _buffer_slot(state, description.readwrite_buffers[slot_index].buffer);
                if (!buffer_slot)
                {
                    break;
                }
                buffers[buffer_count].buffer = buffer_slot->buffer;
                buffers[buffer_count].cycle = description.readwrite_buffers[slot_index].cycle;
                buffer_count++;
            }
            if (description.label)
            {
                SDL_PushGPUDebugGroup(slot->command_buffer, description.label); // brackets the pass, as in begin_pass
                slot->pass_debug_group = true;
            }
            slot->compute_pass = SDL_BeginGPUComputePass(slot->command_buffer, textures, texture_count, buffers, buffer_count);
            if (!slot->compute_pass)
            {
                set_error("SDL_BeginGPUComputePass(%s) failed: %s", description.label ? description.label : "?", SDL_GetError());
                if (slot->pass_debug_group)
                {
                    SDL_PopGPUDebugGroup(slot->command_buffer);
                    slot->pass_debug_group = false;
                }
                return;
            }
            slot->in_compute_pass = true;
            slot->counts.compute_passes++;
        }

        void end_compute_pass(commands_t commands)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "end_compute_pass");
            if (!slot || !slot->in_compute_pass)
            {
                return;
            }
            SDL_EndGPUComputePass(slot->compute_pass);
            slot->compute_pass = nullptr;
            slot->in_compute_pass = false;
            if (slot->pass_debug_group)
            {
                SDL_PopGPUDebugGroup(slot->command_buffer);
                slot->pass_debug_group = false;
            }
        }

        void apply_compute_pipeline(commands_t commands, compute_pipeline_t pipeline)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "apply_compute_pipeline");
            if (!slot)
            {
                return;
            }
            PYCO_ASSERT(slot->in_compute_pass);
            compute_pipeline_slot_t *pipeline_slot = _compute_pipeline_slot(state, pipeline);
            if (!pipeline_slot)
            {
                set_error("apply_compute_pipeline: invalid pipeline handle");
                return;
            }
            SDL_BindGPUComputePipeline(slot->compute_pass, pipeline_slot->pipeline);
            slot->counts.pipelines_applied++;
        }

        // A multisample texture is drawn into and resolved, never sampled: SDL asserts at the binding (SDL_gpu.c,
        // "Multisample textures cannot be bound as samplers!") and no shader of ours reads one.
        static bool _check_sampled(const texture_slot_t *texture, uint32_t slot_index, const char *stage, const char *function)
        {
            if (texture->sample_count <= 1)
            {
                return true;
            }
            set_error("%s: the %s texture in sampler slot %u is multisample (%u samples), which no sampler reads; resolve it into a single-sample texture and bind that", function, stage, slot_index, texture->sample_count);
            return false;
        }

        void apply_compute_bindings(commands_t commands, const stage_bindings_t &bindings)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "apply_compute_bindings");
            if (!slot)
            {
                return;
            }
            PYCO_ASSERT(slot->in_compute_pass);
            SDL_GPUTextureSamplerBinding samplers[MAXIMUM_SAMPLERS];
            uint32_t sampler_count = 0;
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_SAMPLERS; slot_index++)
            {
                texture_slot_t *texture_slot = _texture_slot(state, bindings.textures[slot_index]);
                if (!texture_slot)
                {
                    break;
                }
                if (!_check_sampled(texture_slot, slot_index, "compute", "apply_compute_bindings"))
                {
                    return;
                }
                sampler_slot_t *sampler_slot = _sampler_slot(state, bindings.samplers[slot_index]);
                if (!sampler_slot)
                {
                    sampler_slot = _sampler_slot(state, state->default_sampler);
                }
                samplers[sampler_count].texture = texture_slot->texture;
                samplers[sampler_count].sampler = sampler_slot->sampler;
                sampler_count++;
            }
            if (sampler_count)
            {
                SDL_BindGPUComputeSamplers(slot->compute_pass, 0, samplers, sampler_count);
            }
            SDL_GPUTexture *storage_textures[MAXIMUM_STORAGE_TEXTURES];
            uint32_t storage_texture_count = 0;
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_STORAGE_TEXTURES; slot_index++)
            {
                texture_slot_t *texture_slot = _texture_slot(state, bindings.storage_textures[slot_index]);
                if (!texture_slot)
                {
                    break;
                }
                storage_textures[storage_texture_count++] = texture_slot->texture;
            }
            if (storage_texture_count)
            {
                SDL_BindGPUComputeStorageTextures(slot->compute_pass, 0, storage_textures, storage_texture_count);
            }
            SDL_GPUBuffer *storage_buffers[MAXIMUM_STORAGE_BUFFERS];
            uint32_t storage_buffer_count = 0;
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_STORAGE_BUFFERS; slot_index++)
            {
                buffer_slot_t *buffer_slot = _buffer_slot(state, bindings.storage_buffers[slot_index]);
                if (!buffer_slot)
                {
                    break;
                }
                storage_buffers[storage_buffer_count++] = buffer_slot->buffer;
            }
            if (storage_buffer_count)
            {
                SDL_BindGPUComputeStorageBuffers(slot->compute_pass, 0, storage_buffers, storage_buffer_count);
            }
            slot->counts.bindings_applied++;
        }

        static buffer_slot_t *_indirect_buffer(graphics_context_t *state, buffer_t buffer, const char *function)
        {
            buffer_slot_t *slot = _buffer_slot(state, buffer);
            if (!slot || !(slot->usage & BUFFER_USAGE_INDIRECT))
            {
                set_error("%s: %s", function, slot ? "buffer was not created with BUFFER_USAGE_INDIRECT" : "invalid buffer handle");
                return nullptr;
            }
            return slot;
        }

        // **An indirect call's records lie inside its buffer, from an offset that is a multiple of four**.
        // The GPU reads `count` records of `record_size` bytes from `offset`, written there by the CPU or by a compute
        // pass, and SDL passes both through unchecked (SDL_gpu.c's SDL_DrawGPUPrimitivesIndirect and its two siblings
        // check the pass and the bindings only): a read past the buffer is left to a driver that promises nothing. The
        // four is the backends' own rule - Vulkan's vkCmdDrawIndirect and vkCmdDispatchIndirect ("offset must be a
        // multiple of 4"), Metal's indirectBufferOffset (a multiple of 4 bytes), D3D12's ExecuteIndirect argument offset
        // (4-byte aligned) - from their documentation, not read here.
        static bool _indirect_records_fit(const buffer_slot_t *buffer, uint32_t offset, uint32_t count, uint32_t record_size, const char *function)
        {
            if (offset % 4 != 0)
            {
                set_error("%s: offset %u is not a multiple of 4", function, offset);
                return false;
            }
            uint64_t end = (uint64_t)offset + (uint64_t)count * record_size;
            if (end > buffer->size)
            {
                set_error("%s: %u record(s) of %u bytes from offset %u end at byte %llu, past the buffer's %u", function, count, record_size, offset, (unsigned long long)end, buffer->size);
                return false;
            }
            return true;
        }

        void dispatch_indirect(commands_t commands, buffer_t buffer, uint32_t offset)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "dispatch_indirect");
            if (!slot)
            {
                return;
            }
            buffer_slot_t *buffer_slot = _indirect_buffer(state, buffer, "dispatch_indirect");
            if (!buffer_slot || !_indirect_records_fit(buffer_slot, offset, 1, sizeof(indirect_dispatch_t), "dispatch_indirect"))
            {
                return;
            }
            PYCO_ASSERT(slot->in_compute_pass);
            SDL_DispatchGPUComputeIndirect(slot->compute_pass, buffer_slot->buffer, offset);
            slot->counts.dispatches++;
        }

        void dispatch(commands_t commands, uint32_t groups_x, uint32_t groups_y, uint32_t groups_z)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "dispatch");
            if (!slot)
            {
                return;
            }
            PYCO_ASSERT(slot->in_compute_pass);
            SDL_DispatchGPUCompute(slot->compute_pass, groups_x, groups_y, groups_z);
            slot->counts.dispatches++;
        }

        // ---- render passes ------------------------------------------------------------

        void begin_pass(commands_t commands, const pass_description_t &description)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "begin_pass");
            if (!slot)
            {
                return;
            }
            PYCO_ASSERT(!slot->in_compute_pass && "begin_pass() inside a compute pass");
            PYCO_ASSERT(!slot->in_pass && "nested render passes are not allowed");
            if (slot->frame)
            {
                _flush_records(state, slot); // what was appended before this pass, into the copy pass closed next
            }
            _close_copy_pass(slot); // uploads recorded so far are ordered before this pass
            slot->record_index_pipeline = false;
            slot->pipeline_applied = false; // a new pass has no pipeline yet, so nothing to check bindings against
            slot->scissor_empty = false;    // a pass begins with the whole target its scissor
            pass_info_t targets = {};
            targets.sample_count = 1;
            if (description.depth_only)
            {
                // No color target at all, the backbuffer's default included.
                for (uint32_t slot_index = 0; slot_index < MAXIMUM_COLOR_TARGETS; slot_index++)
                {
                    if (handle_is_valid(description.color_targets[slot_index].texture.handle) || handle_is_valid(description.color_targets[slot_index].resolve.handle))
                    {
                        set_error("begin_pass(%s): depth_only, but color target %u is set: a pass of depth alone has none", description.label ? description.label : "?", slot_index);
                        return;
                    }
                }
                if (!handle_is_valid(description.depth.texture.handle))
                {
                    set_error("begin_pass(%s): depth_only needs a depth target", description.label ? description.label : "?");
                    return;
                }
            }

            SDL_GPUColorTargetInfo color_target_infos[MAXIMUM_COLOR_TARGETS];
            uint32_t color_target_info_count = 0;
            for (uint32_t slot_index = 0; slot_index < (description.depth_only ? 0 : MAXIMUM_COLOR_TARGETS); slot_index++)
            {
                const pass_color_target_t &target = description.color_targets[slot_index];
                SDL_GPUTexture *texture = nullptr;
                const texture_slot_t *written = nullptr; // what this target writes: whether it may cycle
                if (handle_is_valid(target.texture.handle))
                {
                    texture_slot_t *texture_slot = _texture_slot(state, target.texture);
                    if (!texture_slot)
                    {
                        set_error("begin_pass: color target %u has a stale texture handle", slot_index);
                        return; // never begin the pass with fewer targets than asked for
                    }
                    texture = texture_slot->texture;
                    written = texture_slot;
                    targets.color_formats[slot_index] = texture_slot->format;
                    targets.color_count = slot_index + 1;
                    if (slot_index == 0)
                    {
                        targets.sample_count = texture_slot->sample_count > 1 ? texture_slot->sample_count : 1;
                        targets.width = maximum(texture_slot->width >> target.mipmap_level, 1u);
                        targets.height = maximum(texture_slot->height >> target.mipmap_level, 1u);
                    }
                }
                SDL_GPUTexture *resolve = nullptr;
                if (handle_is_valid(target.resolve.handle))
                {
                    texture_slot_t *resolve_slot = _texture_slot(state, target.resolve);
                    if (!resolve_slot)
                    {
                        set_error("begin_pass: color target %u has a stale resolve texture handle", slot_index);
                        return; // the pass would silently not resolve
                    }
                    resolve = resolve_slot->texture;
                }
                if (!texture && slot_index == 0)
                {
                    window_state_t *window = _current_window(state, slot);
                    if (!window)
                    {
                        set_error("begin_pass: color target 0 is the backbuffer, but these commands have no current window (the frame's commands, inside begin_window / end_window)");
                        return;
                    }
                    if (window->sample_count > 1)
                    {
                        written = _texture_slot(state, window->multisample); // resolved into the backbuffer below
                        resolve = _texture_slot(state, window->backbuffer)->texture;
                    }
                    else
                    {
                        written = _texture_slot(state, window->backbuffer);
                    }
                    texture = written->texture;
                    targets.color_formats[0] = window->swapchain_format;
                    targets.color_count = 1;
                    targets.sample_count = window->sample_count > 1 ? window->sample_count : 1;
                    targets.width = window->backbuffer_width;
                    targets.height = window->backbuffer_height;
                }
                else if (!texture)
                {
                    break;
                }
                SDL_GPUColorTargetInfo &info = color_target_infos[color_target_info_count++];
                info = {};
                info.texture = texture;
                info.mip_level = target.mipmap_level;
                info.layer_or_depth_plane = target.layer;
                info.load_op = _load_action_to_sdl(target.load);
                info.store_op = resolve ? (target.discard ? SDL_GPU_STOREOP_RESOLVE : SDL_GPU_STOREOP_RESOLVE_AND_STORE) : (target.discard ? SDL_GPU_STOREOP_DONT_CARE : SDL_GPU_STOREOP_STORE);
                info.resolve_texture = resolve;
                info.resolve_mip_level = target.resolve_mipmap_level;
                info.resolve_layer = target.resolve_layer;
                info.clear_color = {target.clear.r, target.clear.g, target.clear.b, target.clear.a};
                info.cycle = info.load_op != SDL_GPU_LOADOP_LOAD && _single_subresource(written); // a layer or level of a larger texture never cycles: the rest would be lost
                info.cycle_resolve_texture = false;                                               // the resolve target may be read later in the frame (the backbuffer is)
            }

            SDL_GPUDepthStencilTargetInfo depth = {};
            bool has_depth = false;
            if (handle_is_valid(description.depth.texture.handle))
            {
                texture_slot_t *depth_slot = _texture_slot(state, description.depth.texture);
                if (depth_slot)
                {
                    has_depth = true;
                    targets.depth_format = depth_slot->format;
                    if (description.depth_only)
                    {
                        // the pass's size and samples are its depth target's: what viewport and scissor judge by
                        targets.sample_count = depth_slot->sample_count > 1 ? depth_slot->sample_count : 1;
                        targets.width = maximum(depth_slot->width >> description.depth.mipmap_level, 1u);
                        targets.height = maximum(depth_slot->height >> description.depth.mipmap_level, 1u);
                    }
                    depth.texture = depth_slot->texture;
                    depth.load_op = _load_action_to_sdl(description.depth.load);
                    depth.stencil_load_op = depth.load_op;
                    depth.store_op = description.depth.discard ? SDL_GPU_STOREOP_DONT_CARE : SDL_GPU_STOREOP_STORE;
                    depth.stencil_store_op = depth.store_op;
                    depth.clear_depth = description.depth.load == load_action_t::clear ? 1.0f : description.depth.clear_depth;
                    depth.clear_stencil = description.depth.load == load_action_t::clear ? 0 : description.depth.clear_stencil;
                    depth.mip_level = (Uint8)description.depth.mipmap_level;
                    depth.layer = (Uint8)description.depth.layer;
                    depth.cycle = depth.load_op != SDL_GPU_LOADOP_LOAD && _single_subresource(depth_slot);
                }
                else
                {
                    set_error("begin_pass: stale depth texture handle");
                    return; // a pass asked for depth must not begin without it: everything would fail the depth test
                }
            }

            // Brackets the pass rather than sitting inside it: a debug group is command-buffer
            // state, and pushing one while a pass is open is the kind of thing a backend
            // validates against. Popped by end_pass, or right here if the pass never begins.
            if (description.label)
            {
                SDL_PushGPUDebugGroup(slot->command_buffer, description.label);
                slot->pass_debug_group = true;
            }
            slot->pass = SDL_BeginGPURenderPass(slot->command_buffer, color_target_infos, color_target_info_count, has_depth ? &depth : nullptr);
            if (!slot->pass)
            {
                set_error("SDL_BeginGPURenderPass failed: %s", SDL_GetError());
                if (slot->pass_debug_group)
                {
                    SDL_PopGPUDebugGroup(slot->command_buffer);
                    slot->pass_debug_group = false;
                }
                return;
            }
            slot->in_pass = true;
            slot->counts.render_passes++;
            slot->pass_info = targets;
            slot->viewport_whole = true; // a pass begins with the viewport over its whole target
        }

        bool pass_info(commands_t commands, pass_info_t *info)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "pass_info");
            if (!slot || !slot->in_pass)
            {
                return false;
            }
            *info = slot->pass_info;
            return true;
        }

        void end_pass(commands_t commands)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "end_pass");
            if (!slot || !slot->in_pass)
            {
                return;
            }
            SDL_EndGPURenderPass(slot->pass);
            slot->pass = nullptr;
            slot->in_pass = false;
            slot->pass_info = {};
            slot->viewport_whole = false;
            if (slot->pass_debug_group)
            {
                SDL_PopGPUDebugGroup(slot->command_buffer);
                slot->pass_debug_group = false;
            }
        }

        // ---- debug groups ----------------------------------------------------------
        // What a frame capture shows as a tree. A labelled pass brackets itself; these are
        // for everything coarser (a whole shadow cascade, one object's draws) or finer.

        void push_debug_group(commands_t commands, const char *name)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "push_debug_group");
            if (slot && name)
            {
                SDL_PushGPUDebugGroup(slot->command_buffer, name);
            }
        }

        void pop_debug_group(commands_t commands)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "pop_debug_group");
            if (slot)
            {
                SDL_PopGPUDebugGroup(slot->command_buffer);
            }
        }

        void insert_debug_label(commands_t commands, const char *text)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "insert_debug_label");
            if (slot && text)
            {
                SDL_InsertGPUDebugLabel(slot->command_buffer, text);
            }
        }

        void apply_pipeline(commands_t commands, pipeline_t pipeline)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "apply_pipeline");
            if (!slot)
            {
                return;
            }
            PYCO_ASSERT(slot->in_pass);
            // A refused apply leaves no pipeline bound in this pass: the draws after it are refused until one is applied,
            // never drawn with the pipeline before it.
            slot->pipeline_applied = false;
            pipeline_slot_t *pipeline_slot = _pipeline_slot(state, pipeline);
            if (!pipeline_slot)
            {
                set_error("apply_pipeline: invalid pipeline handle");
                return;
            }
            // The open pass's shape, found or built: what the description sets must agree with the pass,
            // what it leaves unset follows it.
            bool built = false;
            SDL_GPUGraphicsPipeline *shaped = _pipeline_for_shape(state, pipeline_slot, _pass_shape(slot->pass_info), "apply_pipeline", &built);
            if (!shaped)
            {
                return;
            }
            SDL_BindGPUGraphicsPipeline(slot->pass, shaped);
            slot->counts.pipelines_applied++;
            slot->counts.pipeline_shapes_built += built ? 1 : 0;
            // The stages the pipeline holds, whose counts a reload moves with them.
            const shader_stages_t *stages = pipeline_slot->stages;
            slot->pipeline_applied = true;
            slot->record_index_pipeline = stages->record_index;
            slot->vertex_counts = stages->vertex_counts;
            slot->fragment_counts = stages->fragment_counts;
            if (stages->record_index)
            {
                // the per-instance record index attribute, above the slots bindings_t reaches
                buffer_slot_t *indices = _buffer_slot(state, state->record_indices);
                PYCO_ASSERT(indices && "the record index buffer is created with the first pipeline that reads @record_index");
                SDL_GPUBufferBinding binding = {indices->buffer, 0};
                SDL_BindGPUVertexBuffers(slot->pass, RECORD_INDEX_VERTEX_BUFFER, &binding, 1);
            }
        }

        // A stage reads a fixed number of slots, consecutively from 0. Binding fewer than the
        // shader declares leaves the rest reading whatever was there - a driver error at best,
        // silently wrong pixels at worst - so say which slot is empty and refuse the bindings.
        static bool _check_stage_count(uint32_t bound, uint32_t expected, const char *stage, const char *what)
        {
            if (bound >= expected)
            {
                return true;
            }
            set_error("apply_bindings: the %s shader reads %u %s but %u %s bound; slot %u is empty", stage, expected, what, bound, bound == 1 ? "is" : "are", bound);
            return false;
        }

        static bool _apply_stage_bindings(graphics_context_t *state, SDL_GPURenderPass *pass, const stage_bindings_t &stage, bool vertex, const stage_counts_t &expected, bool check)
        {
            SDL_GPUTextureSamplerBinding samplers[MAXIMUM_SAMPLERS];
            uint32_t sampler_count = 0;
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_SAMPLERS; slot_index++)
            {
                texture_slot_t *texture_slot = _texture_slot(state, stage.textures[slot_index]);
                if (!texture_slot)
                {
                    break;
                }
                if (!_check_sampled(texture_slot, slot_index, vertex ? "vertex" : "fragment", "apply_bindings"))
                {
                    return false;
                }
                sampler_slot_t *sampler_slot = _sampler_slot(state, stage.samplers[slot_index]);
                if (!sampler_slot)
                {
                    sampler_slot = _sampler_slot(state, state->default_sampler);
                }
                samplers[sampler_count].texture = texture_slot->texture;
                samplers[sampler_count].sampler = sampler_slot->sampler;
                sampler_count++;
            }
            SDL_GPUTexture *storage_textures[MAXIMUM_STORAGE_TEXTURES];
            uint32_t storage_texture_count = 0;
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_STORAGE_TEXTURES; slot_index++)
            {
                texture_slot_t *texture_slot = _texture_slot(state, stage.storage_textures[slot_index]);
                if (!texture_slot)
                {
                    break;
                }
                storage_textures[storage_texture_count++] = texture_slot->texture;
            }
            SDL_GPUBuffer *storage_buffers[MAXIMUM_STORAGE_BUFFERS];
            uint32_t storage_buffer_count = 0;
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_STORAGE_BUFFERS; slot_index++)
            {
                buffer_slot_t *buffer_slot = _buffer_slot(state, stage.storage_buffers[slot_index]);
                if (!buffer_slot)
                {
                    break;
                }
                storage_buffers[storage_buffer_count++] = buffer_slot->buffer;
            }
            if (check)
            {
                const char *name = vertex ? "vertex" : "fragment";
                if (!_check_stage_count(sampler_count, expected.samplers, name, "texture+sampler slots") || !_check_stage_count(storage_texture_count, expected.storage_textures, name, "storage textures") || !_check_stage_count(storage_buffer_count, expected.storage_buffers, name, "storage buffers"))
                {
                    return false;
                }
            }
            if (vertex)
            {
                if (sampler_count)
                {
                    SDL_BindGPUVertexSamplers(pass, 0, samplers, sampler_count);
                }
                if (storage_texture_count)
                {
                    SDL_BindGPUVertexStorageTextures(pass, 0, storage_textures, storage_texture_count);
                }
                if (storage_buffer_count)
                {
                    SDL_BindGPUVertexStorageBuffers(pass, 0, storage_buffers, storage_buffer_count);
                }
            }
            else
            {
                if (sampler_count)
                {
                    SDL_BindGPUFragmentSamplers(pass, 0, samplers, sampler_count);
                }
                if (storage_texture_count)
                {
                    SDL_BindGPUFragmentStorageTextures(pass, 0, storage_textures, storage_texture_count);
                }
                if (storage_buffer_count)
                {
                    SDL_BindGPUFragmentStorageBuffers(pass, 0, storage_buffers, storage_buffer_count);
                }
            }
            return true;
        }

        void apply_bindings(commands_t commands, const bindings_t &bindings)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "apply_bindings");
            if (!slot)
            {
                return;
            }
            PYCO_ASSERT(slot->in_pass);
            // Each buffer at its own slot, as a layout declares it (a pitch of 0 passes a slot over): every run of
            // consecutive bound slots in one call, starting at its first.
            SDL_GPUBufferBinding vertex_buffer_bindings[MAXIMUM_VERTEX_BUFFERS];
            uint32_t run_first = 0;
            uint32_t run_count = 0;
            for (uint32_t slot_index = 0; slot_index <= MAXIMUM_VERTEX_BUFFERS; slot_index++)
            {
                buffer_slot_t *buffer_slot = slot_index < MAXIMUM_VERTEX_BUFFERS ? _buffer_slot(state, bindings.vertex_buffers[slot_index]) : nullptr;
                if (buffer_slot)
                {
                    if (!run_count)
                    {
                        run_first = slot_index;
                    }
                    vertex_buffer_bindings[run_count].buffer = buffer_slot->buffer;
                    vertex_buffer_bindings[run_count].offset = bindings.vertex_buffer_offsets[slot_index];
                    run_count++;
                    continue;
                }
                if (run_count)
                {
                    SDL_BindGPUVertexBuffers(slot->pass, run_first, vertex_buffer_bindings, run_count);
                    run_count = 0;
                }
            }

            buffer_slot_t *index_buffer_slot = _buffer_slot(state, bindings.index_buffer);
            if (index_buffer_slot)
            {
                SDL_GPUBufferBinding binding = {index_buffer_slot->buffer, bindings.index_buffer_offset};
                SDL_BindGPUIndexBuffer(slot->pass, &binding, bindings.index_type == index_type_t::uint32 ? SDL_GPU_INDEXELEMENTSIZE_32BIT : SDL_GPU_INDEXELEMENTSIZE_16BIT);
            }
            // Checked only when a pipeline has been applied: that is where the shader's counts
            // come from, and without one there is nothing to check against.
            _apply_stage_bindings(state, slot->pass, bindings.vertex, true, slot->vertex_counts, slot->pipeline_applied);
            _apply_stage_bindings(state, slot->pass, bindings.fragment, false, slot->fragment_counts, slot->pipeline_applied);
            slot->counts.bindings_applied++;
        }

        void apply_uniforms(commands_t commands, shader_stage_t stage, uint32_t uniform_slot, const void *data, uint32_t size)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "apply_uniforms");
            if (!slot)
            {
                return;
            }
            PYCO_ASSERT(uniform_slot < MAXIMUM_UNIFORM_SLOTS);
            if (stage == shader_stage_t::vertex)
            {
                SDL_PushGPUVertexUniformData(slot->command_buffer, uniform_slot, data, size);
            }
            else if (stage == shader_stage_t::fragment)
            {
                SDL_PushGPUFragmentUniformData(slot->command_buffer, uniform_slot, data, size);
            }
            else
            {
                SDL_PushGPUComputeUniformData(slot->command_buffer, uniform_slot, data, size);
            }
        }

        void viewport(commands_t commands, float32_t x, float32_t y, float32_t width, float32_t height, float32_t minimum_depth, float32_t maximum_depth)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "viewport");
            if (!slot)
            {
                return;
            }
            PYCO_ASSERT(slot->in_pass);
            // **Judged by the pass's own target, debug on or off**: SDL judges a viewport only with debug
            // on, against a limit it keeps on the device - level 0's size of whichever pass any thread began last
            // (SDL_gpu.c:1810-1816, :1954). A viewport reaching past the level drawn into is refused here, said.
            if (x + width > (float32_t)slot->pass_info.width || y + height > (float32_t)slot->pass_info.height)
            {
                set_error("viewport: (%g, %g) %g x %g reaches past the pass's target, %u x %u (the level drawn into)", (float64_t)x, (float64_t)y, (float64_t)width, (float64_t)height, slot->pass_info.width, slot->pass_info.height);
                return;
            }
            SDL_GPUViewport sdl_viewport = {x, y, width, height, minimum_depth, maximum_depth};
            SDL_SetGPUViewport(slot->pass, &sdl_viewport);
            // By its values, not by the call: a viewport set to the whole target again is the whole target.
            slot->viewport_whole = x == 0.0f && y == 0.0f && width == (float32_t)slot->pass_info.width && height == (float32_t)slot->pass_info.height;
        }

        bool _viewport_whole(commands_t commands)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "_viewport_whole");
            return slot && slot->in_pass && slot->viewport_whole;
        }

        void scissor(commands_t commands, int32_t x, int32_t y, int32_t width, int32_t height)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "scissor");
            if (!slot)
            {
                return;
            }
            PYCO_ASSERT(slot->in_pass);
            // **Cut to the pass's target**: what a scissor lets through outside the target is nothing, so
            // the pixels drawn are the same - but SDL judges one past it only with debug on (SDL_gpu.c:1982), and Metal
            // takes its origin unsigned, a negative one wrapping far past the target (METAL_SetScissor). A cut that holds
            // nothing is not handed to any backend (what each takes for an empty rectangle differs): the draws after it
            // draw nothing, until the next scissor or pass.
            int64_t left = maximum((int64_t)x, (int64_t)0);
            int64_t top = maximum((int64_t)y, (int64_t)0);
            int64_t right = minimum((int64_t)x + width, (int64_t)slot->pass_info.width);
            int64_t bottom = minimum((int64_t)y + height, (int64_t)slot->pass_info.height);
            slot->scissor_empty = right <= left || bottom <= top;
            if (slot->scissor_empty)
            {
                return;
            }
            SDL_Rect rect = {(int)left, (int)top, (int)(right - left), (int)(bottom - top)};
            SDL_SetGPUScissor(slot->pass, &rect);
        }

        void apply_stencil_reference(commands_t commands, uint8_t reference)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "apply_stencil_reference");
            if (!slot)
            {
                return;
            }
            PYCO_ASSERT(slot->in_pass);
            SDL_SetGPUStencilReference(slot->pass, reference);
        }

        // Whether a draw reaches SDL: a pipeline bound in this pass (else refused, said - SDL would assert, and the
        // pipeline before a refused apply_pipeline is not the one meant), and a scissor that holds something (else
        // nothing to draw, nothing said).
        static bool _drawable(const commands_slot_t *slot, const char *function)
        {
            if (!slot->pipeline_applied)
            {
                set_error("%s: no pipeline is applied in this pass - none was, or the last apply_pipeline was refused", function);
                return false;
            }
            return !slot->scissor_empty;
        }

        void draw_indirect(commands_t commands, buffer_t buffer, uint32_t offset, uint32_t draw_count)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "draw_indirect");
            if (!slot)
            {
                return;
            }
            buffer_slot_t *buffer_slot = _indirect_buffer(state, buffer, "draw_indirect");
            if (!buffer_slot || !_indirect_records_fit(buffer_slot, offset, draw_count, sizeof(indirect_draw_t), "draw_indirect"))
            {
                return;
            }
            PYCO_ASSERT(slot->in_pass);
            if (!_drawable(slot, "draw_indirect"))
            {
                return;
            }
            SDL_DrawGPUPrimitivesIndirect(slot->pass, buffer_slot->buffer, offset, draw_count);
            slot->counts.draws += draw_count;
        }

        void draw_indexed_indirect(commands_t commands, buffer_t buffer, uint32_t offset, uint32_t draw_count)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "draw_indexed_indirect");
            if (!slot)
            {
                return;
            }
            buffer_slot_t *buffer_slot = _indirect_buffer(state, buffer, "draw_indexed_indirect");
            if (!buffer_slot || !_indirect_records_fit(buffer_slot, offset, draw_count, sizeof(indirect_indexed_draw_t), "draw_indexed_indirect"))
            {
                return;
            }
            PYCO_ASSERT(slot->in_pass);
            if (!_drawable(slot, "draw_indexed_indirect"))
            {
                return;
            }
            SDL_DrawGPUIndexedPrimitivesIndirect(slot->pass, buffer_slot->buffer, offset, draw_count);
            slot->counts.draws += draw_count;
        }

        // A pipeline reading @record_index fetches the index attribute per instance: the instances must lie inside the index buffer.
        static bool _check_record_range(const commands_slot_t *slot, uint32_t first_instance, uint32_t instance_count, const char *function)
        {
            if (slot->record_index_pipeline && (first_instance >= RECORD_INDEX_CAPACITY || instance_count > RECORD_INDEX_CAPACITY - first_instance))
            {
                set_error("%s: first_instance %u + %u instance(s) is beyond RECORD_INDEX_CAPACITY (%u)", function, first_instance, instance_count, RECORD_INDEX_CAPACITY);
                return false;
            }
            return true;
        }

        void draw(commands_t commands, uint32_t first_vertex, uint32_t vertex_count, uint32_t instance_count, uint32_t first_instance)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "draw");
            if (!slot)
            {
                return;
            }
            PYCO_ASSERT(slot->in_pass);
            if (!_drawable(slot, "draw") || !_check_record_range(slot, first_instance, instance_count, "draw"))
            {
                return; // no pipeline, out of the records' range (both said), or an empty scissor: nothing to draw
            }
            SDL_DrawGPUPrimitives(slot->pass, vertex_count, instance_count, first_vertex, first_instance);
            slot->counts.draws++;
            slot->counts.instances += instance_count;
        }

        void draw_indexed(commands_t commands, uint32_t first_index, uint32_t index_count, int32_t vertex_offset, uint32_t instance_count, uint32_t first_instance)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "draw_indexed");
            if (!slot)
            {
                return;
            }
            PYCO_ASSERT(slot->in_pass);
            if (!_drawable(slot, "draw_indexed") || !_check_record_range(slot, first_instance, instance_count, "draw_indexed"))
            {
                return; // no pipeline, out of the records' range (both said), or an empty scissor: nothing to draw
            }
            SDL_DrawGPUIndexedPrimitives(slot->pass, index_count, instance_count, first_index, vertex_offset, first_instance);
            slot->counts.draws++;
            slot->counts.instances += instance_count;
        }
    } // namespace graphics
} // namespace pyco
