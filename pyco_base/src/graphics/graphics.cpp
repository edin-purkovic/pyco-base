// graphics.cpp - the graphics context: the registry every handle is resolved through, the
// device create and destroy, what the device supports, and the SDL escape hatches.

#include "internal.h"

namespace pyco
{
    namespace graphics
    {

        static pool_t<graphics_context_t> contexts; // the registry; a context's slot index + 1 is its context id

        static_assert(sizeof(indirect_draw_t) == sizeof(SDL_GPUIndirectDrawCommand) && sizeof(indirect_indexed_draw_t) == sizeof(SDL_GPUIndexedIndirectDrawCommand) && sizeof(indirect_dispatch_t) == sizeof(SDL_GPUIndirectDispatchCommand), "indirect records must match SDL's layout");
        graphics_context_t *_context_slot(context_t context)
        {
            if (!contexts.items)
            {
                return nullptr;
            }
            return pool_get(&contexts, context.handle);
        }

        // The context a handle belongs to, from the context bits every handle carries.
        graphics_context_t *_context_of(handle_t handle)
        {
            uint32_t context_id = handle_context(handle);
            if (!contexts.items || context_id == 0 || context_id > contexts.capacity)
            {
                return nullptr;
            }
            graphics_context_t *state = &contexts.items[context_id - 1];
            return state->initialized ? state : nullptr;
        }

        void _lock(graphics_context_t *state) { lock(state->resource_mutex); }
        void _unlock(graphics_context_t *state) { unlock(state->resource_mutex); }

        // The slot behind a commands handle, or null + error(). Asserts the calling thread owns it.
        commands_slot_t *_commands_slot(commands_t commands, graphics_context_t **out_state, const char *function)
        {
            graphics_context_t *state = _context_of(commands.handle);
            commands_slot_t *slot = state && handle_type(commands.handle) == handle_type_t::commands ? pool_get(&state->commands, commands.handle) : nullptr;
            if (!slot)
            {
                set_error("%s: invalid commands handle (submitted, or from another context)", function);
                return nullptr;
            }
            PYCO_ASSERT(slot->thread_id == thread_id() && "commands are recorded and submitted on the thread that began them");
            *out_state = state;
            return slot;
        }

        // The open frame commands when the calling thread owns them, else null.
        commands_slot_t *_frame_slot(graphics_context_t *state)
        {
            if (atomic_load(&state->frame_thread) != (int64_t)thread_id())
            {
                return nullptr;
            }
            return pool_get(&state->commands, state->frame.handle);
        }

        window_state_t *_window_state(graphics_context_t *state, application::window_t window)
        {
            for (uint32_t window_index = 0; window_index < application::MAXIMUM_WINDOWS; window_index++)
            {
                if (state->windows[window_index].sdl && handle_equals(state->windows[window_index].window.handle, window.handle))
                {
                    return &state->windows[window_index];
                }
            }
            return nullptr;
        }

        window_state_t *_current_window(graphics_context_t *state, const commands_slot_t *slot)
        {
            return slot && slot->current_window >= 0 ? &state->windows[slot->current_window] : nullptr;
        }

        // The format pipelines default to: the frame's current window's, else the first claimed window's.
        window_state_t *_format_window(graphics_context_t *state)
        {
            window_state_t *current = _current_window(state, _frame_slot(state));
            if (current)
            {
                return current;
            }
            for (uint32_t window_index = 0; window_index < application::MAXIMUM_WINDOWS; window_index++)
            {
                if (state->windows[window_index].sdl)
                {
                    return &state->windows[window_index];
                }
            }
            return nullptr;
        }

        // The registry by slot, for the two walks that have to visit every context: a thread's
        // implicit uploads go out on all of them, and so does the staging ring it hands back.
        uint32_t _context_capacity() { return contexts.items ? contexts.capacity : 0; }

        graphics_context_t *_context_at(uint32_t index)
        {
            if (!contexts.items || index >= contexts.capacity)
            {
                return nullptr;
            }
            graphics_context_t *state = &contexts.items[index];
            return state->initialized ? state : nullptr;
        }

        buffer_slot_t *_buffer_slot(graphics_context_t *state, buffer_t buffer) { return pool_get(&state->buffers, buffer.handle); }
        texture_slot_t *_texture_slot(graphics_context_t *state, texture_t texture) { return pool_get(&state->textures, texture.handle); }
        sampler_slot_t *_sampler_slot(graphics_context_t *state, sampler_t sampler) { return pool_get(&state->samplers, sampler.handle); }
        shader_slot_t *_shader_slot(graphics_context_t *state, shader_t shader) { return pool_get(&state->shaders, shader.handle); }
        pipeline_slot_t *_pipeline_slot(graphics_context_t *state, pipeline_t pipeline) { return pool_get(&state->pipelines, pipeline.handle); }
        compute_pipeline_slot_t *_compute_pipeline_slot(graphics_context_t *state, compute_pipeline_t pipeline) { return pool_get(&state->compute_pipelines, pipeline.handle); }
        records_slot_t *_records_slot(graphics_context_t *state, records_t records) { return pool_get(&state->records, records.handle); }

        // **The implicit upload commands' room**: the commands pool holds an app's own commands, at most
        // MAXIMUM_COMMANDS, and one implicit upload commands for each thread that can hold a staging ring - so an upload
        // on a worker is never refused for an app's open commands, nor an app's commands for the workers' uploads. And
        // every thread of one jobs context, the main thread with them, can hold a ring.
        static_assert(MAXIMUM_UPLOAD_THREADS >= jobs::MAXIMUM_WORKERS + 1, "every worker of one jobs context and the main thread upload, each through a staging ring of its own");

        context_t create(const description_t &description)
        {
            static_assert(MAXIMUM_CONTEXTS <= HANDLE_MAXIMUM_CONTEXTS, "graphics::MAXIMUM_CONTEXTS must fit HANDLE_CONTEXT_BITS");
            _sdl_assertions_install(); // before any SDL call: a device on an SDL brought up by the application itself, not by application::init (the shaders runner's shape), never shows SDL's box either
            allocator_t *allocator = description.allocator ? description.allocator : allocator_default();
            if (!contexts.items)
            {
                pool_init(&contexts, allocator_default(), handle_type_t::graphics_context, MAXIMUM_CONTEXTS);
            }
            handle_t handle = pool_alloc(&contexts);
            if (!handle_is_valid(handle))
            {
                set_error("graphics::create: too many contexts (MAXIMUM_CONTEXTS = %u)", MAXIMUM_CONTEXTS);
                return {};
            }
            graphics_context_t *state = pool_get(&contexts, handle);
            state->self = {handle};
            state->context_id = handle_index(handle) + 1;
            state->allocator = allocator;
            state->resource_mutex = mutex_create();

            // Made through its properties, what SDL_CreateGPUDevice fills and the two it cannot: the
            // low-power device asked for, and SDL's own lines about the device left out - the one below says it.
            SDL_PropertiesID properties = SDL_CreateProperties();
            SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true);
            SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_DXIL_BOOLEAN, true);
            SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_DXBC_BOOLEAN, true);
            SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_MSL_BOOLEAN, true);
            SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, description.debug);
            SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_PREFERLOWPOWER_BOOLEAN, description.low_power);
            SDL_SetBooleanProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_VERBOSE_BOOLEAN, false);
            if (description.driver)
            {
                SDL_SetStringProperty(properties, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, description.driver);
            }
            state->device = SDL_CreateGPUDeviceWithProperties(properties);
            SDL_DestroyProperties(properties);
            if (!state->device)
            {
                set_error("SDL_CreateGPUDevice failed: %s", SDL_GetError());
                pool_release(&contexts, handle);
                return {};
            }
            SDL_SetGPUAllowedFramesInFlight(state->device, description.frames_in_flight ? description.frames_in_flight : FRAMES_IN_FLIGHT);

            SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(state->device);
            if (supported & SDL_GPU_SHADERFORMAT_SPIRV)
            {
                state->shader_formats |= SHADER_FORMAT_SPIRV;
            }
            if (supported & SDL_GPU_SHADERFORMAT_DXIL)
            {
                state->shader_formats |= SHADER_FORMAT_DXIL;
            }
            if (supported & SDL_GPU_SHADERFORMAT_MSL)
            {
                state->shader_formats |= SHADER_FORMAT_MSL;
            }
#if defined(_WIN32)
            if (supported & SDL_GPU_SHADERFORMAT_DXBC)
            {
                state->shader_formats |= SHADER_FORMAT_DXBC;
            }
#endif

            uint32_t context_id = state->context_id;
            pool_init(&state->buffers, allocator, handle_type_t::buffer, POOL_BUFFERS, context_id);
            pool_init(&state->textures, allocator, handle_type_t::texture, POOL_TEXTURES, context_id);
            pool_init(&state->samplers, allocator, handle_type_t::sampler, POOL_SAMPLERS, context_id);
            pool_init(&state->shaders, allocator, handle_type_t::shader, POOL_SHADERS, context_id);
            pool_init(&state->pipelines, allocator, handle_type_t::pipeline, POOL_PIPELINES, context_id);
            pool_init(&state->compute_pipelines, allocator, handle_type_t::compute_pipeline, POOL_COMPUTE_PIPELINES, context_id);
            // An app's own, then one an upload thread, then one a read request at most: read_texture and read_buffer
            // begin commands of their own, each carrying a request, so the requests bound them.
            pool_init(&state->commands, allocator, handle_type_t::commands, MAXIMUM_COMMANDS + MAXIMUM_UPLOAD_THREADS + MAXIMUM_READ_REQUESTS, context_id);
            pool_init(&state->records, allocator, handle_type_t::records, POOL_RECORDS, context_id);
            pool_init(&state->reads, allocator, handle_type_t::read_request, MAXIMUM_READ_REQUESTS, context_id);
            state->initialized = true;

            sampler_description_t sampler = {};
            sampler.wrap_u = sampler.wrap_v = sampler.wrap_w = wrap_t::clamp;
            sampler.label = "bk default sampler";
            state->default_sampler = make_sampler(state->self, sampler);

            // What the device says of itself, kept for device_info: "" where the backend says nothing.
            SDL_PropertiesID device_properties = SDL_GetGPUDeviceProperties(state->device);
            state->device_name = string_duplicate(allocator, SDL_GetStringProperty(device_properties, SDL_PROP_GPU_DEVICE_NAME_STRING, ""));
            state->driver_version = string_duplicate(allocator, SDL_GetStringProperty(device_properties, SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING, ""));
            state->driver_info = string_duplicate(allocator, SDL_GetStringProperty(device_properties, SDL_PROP_GPU_DEVICE_DRIVER_INFO_STRING, ""));
            log_info("graphics: context %u, device '%s', driver '%s'%s%s, shader formats 0x%x%s%s", context_id, state->device_name ? state->device_name : "", SDL_GetGPUDeviceDriver(state->device), state->driver_version && state->driver_version[0] ? " " : "", state->driver_version ? state->driver_version : "", state->shader_formats, description.debug ? ", debug (validated)" : "", description.low_power ? ", low power asked" : "");
            return {handle};
        }

        void destroy(context_t context)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                return;
            }
            log_debug("graphics: destroy context %u begin (%u pipeline(s), %u compute pipeline(s), %u shader(s), %u sampler(s), %u texture(s), %u buffer(s))", state->context_id, state->pipelines.count, state->compute_pipelines.count, state->shaders.count, state->samplers.count, state->textures.count, state->buffers.count);
            flush(context); // this thread's implicit uploads
            // **A frame that acquired a swapchain texture is ended, never cancelled**: SDL refuses to
            // cancel commands that acquired one ("It is an error to call this function after a swapchain texture has
            // been acquired", an assertion with debug on, the commands left behind). This thread's frame is ended as
            // end_frame ends it - its pass closed, its window blitted, submitted and presented; one another thread holds
            // can be neither submitted nor cancelled here, since SDL submits commands on the thread that acquired them.
            commands_slot_t *frame = handle_is_valid(state->frame.handle) ? pool_get(&state->commands, state->frame.handle) : nullptr;
            if (frame && frame->acquired)
            {
                if (frame->thread_id == thread_id())
                {
                    log_warn("graphics: the frame is still open at destroy, with a swapchain texture acquired; ended and submitted");
                    if (frame->in_pass)
                    {
                        end_pass(state->frame);
                    }
                    if (frame->in_compute_pass)
                    {
                        end_compute_pass(state->frame);
                    }
                    end_frame(state->frame);
                }
                else
                {
                    log_error("graphics: destroy() while another thread holds a frame that acquired a swapchain texture; it can be neither submitted nor cancelled here - destroy the context on the frame's thread, after end_frame");
                    PYCO_ASSERT(false && "destroy() while another thread holds a frame that acquired a swapchain texture");
                }
            }
            for (uint32_t slot_index = 0; slot_index < state->commands.capacity; slot_index++)
            {
                commands_slot_t *slot = &state->commands.items[slot_index];
                if (!slot->command_buffer || slot->acquired)
                {
                    continue;
                }
                // still open: a frame without end_frame, a job's commands without submit, or another thread's uploads
                log_warn("graphics: commands %u still open at destroy (%s); cancelled", slot_index, slot->frame ? "the frame" : slot->upload ? "implicit uploads"
                                                                                                                                             : "begin_commands");
                if (slot->in_pass)
                {
                    SDL_EndGPURenderPass(slot->pass);
                }
                if (slot->in_compute_pass)
                {
                    SDL_EndGPUComputePass(slot->compute_pass);
                }
                _close_copy_pass(slot);
                SDL_CancelGPUCommandBuffer(slot->command_buffer);
                *slot = {};
            }
            state->frame = {};
            state->begun_commands = 0;
            atomic_store(&state->frame_thread, 0);
            log_debug("graphics: destroy SDL_WaitForGPUIdle");
            SDL_WaitForGPUIdle(state->device);
            _reads_free_all(state); // after the wait: every fence is signalled, every transfer buffer free to go
            for (uint32_t window_index = 0; window_index < application::MAXIMUM_WINDOWS; window_index++)
            {
                if (state->windows[window_index].sdl)
                {
                    log_debug("graphics: destroy release window %u", window_index);
                    release(context, state->windows[window_index].window);
                }
            }
            for (uint32_t staging_index = 0; staging_index < MAXIMUM_UPLOAD_THREADS; staging_index++)
            {
                if (state->stagings[staging_index].buffer)
                {
                    log_debug("graphics: destroy staging ring %u", staging_index);
                    SDL_ReleaseGPUTransferBuffer(state->device, state->stagings[staging_index].buffer);
                }
                state->stagings[staging_index] = {};
            }

            for (uint32_t slot_index = 0; slot_index < state->pipelines.capacity; slot_index++)
            {
                pipeline_slot_t *pipeline = &state->pipelines.items[slot_index];
                if (!pipeline->stages)
                {
                    continue;
                }
                log_debug("graphics: destroy pipeline %u", slot_index);
                int32_t count = atomic_load(&pipeline->shape_count);
                for (int32_t shape_index = 0; shape_index < count; shape_index++)
                {
                    SDL_ReleaseGPUGraphicsPipeline(state->device, pipeline->shapes[shape_index].pipeline);
                }
                _release_stages(state, pipeline->stages); // the stages go with their last holder, a pipeline or a shader below
            }
            for (uint32_t slot_index = 0; slot_index < state->compute_pipelines.capacity; slot_index++)
            {
                if (state->compute_pipelines.items[slot_index].pipeline)
                {
                    log_debug("graphics: destroy compute pipeline %u", slot_index);
                    SDL_ReleaseGPUComputePipeline(state->device, state->compute_pipelines.items[slot_index].pipeline);
                }
            }
            for (uint32_t slot_index = 0; slot_index < state->shaders.capacity; slot_index++)
            {
                if (state->shaders.items[slot_index].stages)
                {
                    log_debug("graphics: destroy shader %u", slot_index);
                    _release_stages(state, state->shaders.items[slot_index].stages);
                }
            }
            for (uint32_t slot_index = 0; slot_index < state->samplers.capacity; slot_index++)
            {
                if (state->samplers.items[slot_index].sampler)
                {
                    log_debug("graphics: destroy sampler %u", slot_index);
                    SDL_ReleaseGPUSampler(state->device, state->samplers.items[slot_index].sampler);
                }
            }
            for (uint32_t slot_index = 0; slot_index < state->textures.capacity; slot_index++)
            {
                if (state->textures.items[slot_index].texture)
                {
                    log_debug("graphics: destroy texture %u", slot_index);
                    SDL_ReleaseGPUTexture(state->device, state->textures.items[slot_index].texture);
                }
            }
            for (uint32_t slot_index = 0; slot_index < state->buffers.capacity; slot_index++)
            {
                if (state->buffers.items[slot_index].buffer)
                {
                    log_debug("graphics: destroy buffer %u", slot_index);
                    SDL_ReleaseGPUBuffer(state->device, state->buffers.items[slot_index].buffer);
                }
            }
            for (uint32_t slot_index = 0; slot_index < state->records.capacity; slot_index++)
            {
                records_slot_t *records = &state->records.items[slot_index];
                if (records->data)
                {
                    log_debug("graphics: destroy records %u", slot_index);
                    free(state->allocator, records->data, (size_t)records->capacity * records->stride); // the buffer went with the buffers
                }
            }

            pool_free(&state->records);
            pool_free(&state->reads);
            pool_free(&state->pipelines);
            pool_free(&state->compute_pipelines);
            pool_free(&state->shaders);
            pool_free(&state->samplers);
            pool_free(&state->textures);
            pool_free(&state->buffers);
            pool_free(&state->commands);
            destroy(state->resource_mutex);
            char *said[3] = {state->device_name, state->driver_version, state->driver_info};
            for (uint32_t said_index = 0; said_index < PYCO_COUNT_OF(said); said_index++)
            {
                if (said[said_index])
                {
                    free(state->allocator, said[said_index], strlen(said[said_index]) + 1);
                }
            }

            log_debug("graphics: destroy SDL_DestroyGPUDevice");
            SDL_DestroyGPUDevice(state->device);
            pool_release(&contexts, context.handle);
            log_debug("graphics: destroy done");
        }

        bool is_valid(context_t context) { return _context_slot(context) != nullptr; }

        device_info_t device_info(context_t context)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                return {"", "", "", ""};
            }
            return {state->device_name ? state->device_name : "", SDL_GetGPUDeviceDriver(state->device), state->driver_version ? state->driver_version : "", state->driver_info ? state->driver_info : ""};
        }

        statistics_t statistics(context_t context)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                return {};
            }
            statistics_t said = {};
            _lock(state);
            const counts_t &last = state->last;
            said.frame = state->frames;
            said.render_passes = last.render_passes;
            said.compute_passes = last.compute_passes;
            said.copy_passes = last.copy_passes;
            said.draws = last.draws;
            said.instances = last.instances;
            said.dispatches = last.dispatches;
            said.pipelines_applied = last.pipelines_applied;
            said.pipeline_shapes_built = last.pipeline_shapes_built;
            said.bindings_applied = last.bindings_applied;
            said.bytes_uploaded = last.bytes_uploaded;
            said.reads_requested = last.reads_requested;
            said.staging_cycles = last.staging_cycles;
            said.dedicated_transfers = last.dedicated_transfers;
            said.commands_submitted = last.commands_submitted;
            said.buffers = {state->buffers.count, state->buffers.capacity};
            said.textures = {state->textures.count, state->textures.capacity};
            said.samplers = {state->samplers.count, state->samplers.capacity};
            said.shaders = {state->shaders.count, state->shaders.capacity};
            said.pipelines = {state->pipelines.count, state->pipelines.capacity};
            said.compute_pipelines = {state->compute_pipelines.count, state->compute_pipelines.capacity};
            said.commands = {state->commands.count, state->commands.capacity};
            said.records = {state->records.count, state->records.capacity};
            said.reads = {state->reads.count, state->reads.capacity};
            said.buffer_bytes = state->buffer_bytes;
            said.texture_bytes = state->texture_bytes;
            said.staging_bytes = state->staging_bytes;
            _unlock(state);
            return said;
        }
        uint32_t shader_formats(context_t context)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("shader_formats: invalid graphics context");
                return 0;
            }
            return state->shader_formats;
        }

        bool sample_count_supported(context_t context, texture_format_t format, uint32_t sample_count)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                return false;
            }
            return SDL_GPUTextureSupportsSampleCount(state->device, _texture_format_to_sdl(format), _sample_count_to_sdl(sample_count));
        }

        bool texture_format_supported(context_t context, texture_format_t format, uint32_t usage)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("texture_format_supported: invalid graphics context");
                return false;
            }
            if (format == texture_format_t::none || format >= texture_format_t::count)
            {
                return false;
            }
            SDL_GPUTextureUsageFlags flags = 0;
            if (usage & TEXTURE_USAGE_SAMPLED)
            {
                flags |= SDL_GPU_TEXTUREUSAGE_SAMPLER;
            }
            if (usage & TEXTURE_USAGE_COLOR_TARGET)
            {
                flags |= SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
            }
            if (usage & TEXTURE_USAGE_DEPTH_TARGET)
            {
                flags |= SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
            }
            if (usage & TEXTURE_USAGE_STORAGE_READ)
            {
                flags |= SDL_GPU_TEXTUREUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ;
            }
            if (usage & TEXTURE_USAGE_STORAGE_WRITE)
            {
                flags |= SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
            }
            return SDL_GPUTextureSupportsFormat(state->device, _texture_format_to_sdl(format), SDL_GPU_TEXTURETYPE_2D, flags);
        }

        SDL_GPUDevice *_device(context_t context)
        {
            graphics_context_t *state = _context_slot(context);
            return state ? state->device : nullptr;
        }
        SDL_GPUCommandBuffer *_command_buffer(commands_t commands)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "sdl_command_buffer");
            return slot ? slot->command_buffer : nullptr;
        }
        SDL_GPURenderPass *_render_pass(commands_t commands)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "sdl_render_pass");
            return slot ? slot->pass : nullptr;
        }
        SDL_GPUTextureFormat _swapchain_format_sdl(context_t context, application::window_t window_handle)
        {
            graphics_context_t *state = _context_slot(context);
            window_state_t *window = state ? _window_state(state, window_handle) : nullptr;
            return window ? window->swapchain_format_sdl : SDL_GPU_TEXTUREFORMAT_INVALID;
        }

        context_t _claimed_by(application::window_t window)
        {
            if (!contexts.items)
            {
                return {};
            }
            for (uint32_t context_index = 0; context_index < contexts.capacity; context_index++)
            {
                graphics_context_t *state = &contexts.items[context_index];
                if (state->initialized && _window_state(state, window))
                {
                    return state->self;
                }
            }
            return {};
        }

        SDL_GPUDevice *sdl_device(context_t context) { return _device(context); }
        SDL_GPUCommandBuffer *sdl_command_buffer(commands_t commands) { return _command_buffer(commands); }
        SDL_GPURenderPass *sdl_render_pass(commands_t commands) { return _render_pass(commands); }
        SDL_GPUComputePass *sdl_compute_pass(commands_t commands)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "sdl_compute_pass");
            return slot ? slot->compute_pass : nullptr;
        }
        SDL_GPUTexture *sdl_texture(context_t context, texture_t texture)
        {
            graphics_context_t *state = _context_slot(context);
            texture_slot_t *slot = state ? _texture_slot(state, texture) : nullptr;
            return slot ? slot->texture : nullptr;
        }
        SDL_GPUBuffer *sdl_buffer(context_t context, buffer_t buffer)
        {
            graphics_context_t *state = _context_slot(context);
            buffer_slot_t *slot = state ? _buffer_slot(state, buffer) : nullptr;
            return slot ? slot->buffer : nullptr;
        }
        SDL_GPUTextureFormat sdl_texture_format(texture_format_t format) { return _texture_format_to_sdl(format); }

    } // namespace graphics
} // namespace pyco
