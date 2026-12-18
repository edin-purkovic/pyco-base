// transfers.cpp - moving pixels that are already on the GPU (copy, blit, mipmap generation)
// and reading them back to the CPU (read_buffer, read_texture).

#include "internal.h"

namespace pyco
{
    namespace graphics
    {

        // ---- texture operations ------------------------------------------------------
        // copy_texture joins the commands' copy pass; blit_texture and generate_mipmaps are
        // passes of their own. The context overloads record into the implicit commands.

        static bool _copy_texture(graphics_context_t *state, commands_slot_t *commands, texture_t source, texture_t destination, const texture_copy_t &copy)
        {
            texture_slot_t *from = _texture_slot(state, source);
            texture_slot_t *to = _texture_slot(state, destination);
            if (!from || !to)
            {
                set_error("copy_texture: invalid texture handle");
                return false;
            }
            if (from->format != to->format)
            {
                set_error("copy_texture: formats differ (%u -> %u); use blit_texture to convert", (uint32_t)from->format, (uint32_t)to->format);
                return false;
            }
            SDL_GPUTextureLocation source_location = {};
            source_location.texture = from->texture;
            source_location.mip_level = copy.source_mipmap_level;
            source_location.layer = copy.source_layer;
            source_location.x = copy.source_x;
            source_location.y = copy.source_y;
            SDL_GPUTextureLocation destination_location = {};
            destination_location.texture = to->texture;
            destination_location.mip_level = copy.destination_mipmap_level;
            destination_location.layer = copy.destination_layer;
            destination_location.x = copy.destination_x;
            destination_location.y = copy.destination_y;
            uint32_t width = copy.width ? copy.width : _mipmap_extent(from->width, copy.source_mipmap_level);
            uint32_t height = copy.height ? copy.height : _mipmap_extent(from->height, copy.source_mipmap_level);
            SDL_CopyGPUTextureToTexture(_copy_pass(commands), &source_location, &destination_location, width, height, 1, false);
            return true;
        }

        static bool _blit_texture(graphics_context_t *state, commands_slot_t *commands, texture_t source, texture_t destination, const texture_blit_t &blit)
        {
            texture_slot_t *from = _texture_slot(state, source);
            texture_slot_t *to = _texture_slot(state, destination);
            if (!from || !to)
            {
                set_error("blit_texture: invalid texture handle");
                return false;
            }
            if (!(from->usage & TEXTURE_USAGE_SAMPLED) || !(to->usage & TEXTURE_USAGE_COLOR_TARGET))
            {
                set_error("blit_texture: the source needs TEXTURE_USAGE_SAMPLED and the destination TEXTURE_USAGE_COLOR_TARGET");
                return false;
            }
            PYCO_ASSERT(!commands->in_pass && !commands->in_compute_pass && "blit_texture inside a pass");
            _close_copy_pass(commands);
            SDL_GPUBlitInfo info = {};
            info.source.texture = from->texture;
            info.source.mip_level = blit.source_mipmap_level;
            info.source.layer_or_depth_plane = blit.source_layer;
            info.source.x = blit.source_x;
            info.source.y = blit.source_y;
            info.source.w = blit.source_width ? blit.source_width : _mipmap_extent(from->width, blit.source_mipmap_level);
            info.source.h = blit.source_height ? blit.source_height : _mipmap_extent(from->height, blit.source_mipmap_level);
            info.destination.texture = to->texture;
            info.destination.mip_level = blit.destination_mipmap_level;
            info.destination.layer_or_depth_plane = blit.destination_layer;
            info.destination.x = blit.destination_x;
            info.destination.y = blit.destination_y;
            info.destination.w = blit.destination_width ? blit.destination_width : _mipmap_extent(to->width, blit.destination_mipmap_level);
            info.destination.h = blit.destination_height ? blit.destination_height : _mipmap_extent(to->height, blit.destination_mipmap_level);
            info.load_op = SDL_GPU_LOADOP_LOAD;
            info.filter = _filter_to_sdl(blit.filter);
            SDL_BlitGPUTexture(commands->command_buffer, &info);
            return true;
        }

        static bool _generate_mipmaps(graphics_context_t *state, commands_slot_t *commands, texture_t texture)
        {
            texture_slot_t *slot = _texture_slot(state, texture);
            if (!slot)
            {
                set_error("generate_mipmaps: invalid texture handle");
                return false;
            }
            if (slot->mipmap_levels < 2)
            {
                return true; // nothing to fill
            }
            if ((slot->usage & (TEXTURE_USAGE_SAMPLED | TEXTURE_USAGE_COLOR_TARGET)) != (TEXTURE_USAGE_SAMPLED | TEXTURE_USAGE_COLOR_TARGET))
            {
                set_error("generate_mipmaps: the texture needs TEXTURE_USAGE_SAMPLED | TEXTURE_USAGE_COLOR_TARGET");
                return false;
            }
            if (texture_format_is_integer(slot->format))
            {
                set_error("generate_mipmaps: integer formats cannot be filtered (fill every level yourself)");
                return false;
            }
            PYCO_ASSERT(!commands->in_pass && !commands->in_compute_pass && "generate_mipmaps inside a pass");
            _close_copy_pass(commands);
            SDL_GenerateMipmapsForGPUTexture(commands->command_buffer, slot->texture);
            return true;
        }

        bool copy_texture(commands_t commands, texture_t source, texture_t destination, const texture_copy_t &copy)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "copy_texture");
            return slot && _copy_texture(state, slot, source, destination, copy);
        }

        bool blit_texture(commands_t commands, texture_t source, texture_t destination, const texture_blit_t &blit)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "blit_texture");
            return slot && _blit_texture(state, slot, source, destination, blit);
        }

        bool generate_mipmaps(commands_t commands, texture_t texture)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "generate_mipmaps");
            return slot && _generate_mipmaps(state, slot, texture);
        }

        bool copy_texture(context_t context, texture_t source, texture_t destination, const texture_copy_t &copy)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("copy_texture: invalid graphics context");
                return false;
            }
            commands_slot_t *commands = _implicit_commands(state);
            return commands && _copy_texture(state, commands, source, destination, copy);
        }

        bool blit_texture(context_t context, texture_t source, texture_t destination, const texture_blit_t &blit)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("blit_texture: invalid graphics context");
                return false;
            }
            commands_slot_t *commands = _implicit_commands(state);
            return commands && _blit_texture(state, commands, source, destination, blit);
        }

        bool generate_mipmaps(context_t context, texture_t texture)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("generate_mipmaps: invalid graphics context");
                return false;
            }
            commands_slot_t *commands = _implicit_commands(state);
            return commands && _generate_mipmaps(state, commands, texture);
        }

        // ---- readback --------------------------------------------------------
        // A read is a request: its download recorded into commands' copy pass, into a transfer buffer of its own; the
        // submit of those commands gives it a fence; the take maps the transfer buffer and copies out. read_texture and
        // read_buffer are a request on commands of their own, submitted, waited for and taken: the one road.

        static read_slot_t *_read_slot(graphics_context_t *state, read_request_t request) { return pool_get(&state->reads, request.handle); }

        // The request's transfer buffer, its pool slot, and its holding of a fence, given back. Under no lock.
        static void _read_free(graphics_context_t *state, read_request_t request, read_slot_t *slot)
        {
            SDL_GPUTransferBuffer *transfer = slot->transfer;
            read_fence_t *fence = slot->fence;
            _lock(state);
            bool last = fence && --fence->holders == 0;
            pool_release(&state->reads, request.handle);
            _unlock(state);
            SDL_ReleaseGPUTransferBuffer(state->device, transfer); // SDL defers it while unsubmitted commands reference it
            if (last)
            {
                SDL_ReleaseGPUFence(state->device, fence->fence);
                free(state->allocator, fence, sizeof(*fence));
            }
        }

        // The download recorded and the request made; invalid + error() when refused. `bytes` is what the transfer buffer
        // holds; `record` records the copy into the commands' copy pass and the transfer buffer.
        static read_request_t _read_request(graphics_context_t *state, commands_slot_t *commands, commands_t handle, uint32_t bytes, const char *function)
        {
            PYCO_ASSERT(!commands->in_pass && !commands->in_compute_pass && "request_read is not allowed inside a pass");
            SDL_GPUTransferBufferCreateInfo info = {};
            info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
            info.size = bytes;
            SDL_GPUTransferBuffer *transfer = SDL_CreateGPUTransferBuffer(state->device, &info);
            if (!transfer)
            {
                set_error("%s: SDL_CreateGPUTransferBuffer failed: %s", function, SDL_GetError());
                return {};
            }
            _lock(state);
            handle_t request = pool_alloc(&state->reads);
            _unlock(state);
            if (!handle_is_valid(request))
            {
                set_error("%s: %u reads are asked and not taken already (MAXIMUM_READ_REQUESTS): take or destroy one first", function, MAXIMUM_READ_REQUESTS);
                SDL_ReleaseGPUTransferBuffer(state->device, transfer);
                return {};
            }
            read_slot_t *slot = pool_get(&state->reads, request);
            slot->transfer = transfer;
            slot->size = bytes;
            slot->commands = handle;
            slot->state = read_state_t::recorded;
            commands->reads++;
            commands->counts.reads_requested++;
            return {request};
        }

        static read_request_t _request_texture(graphics_context_t *state, commands_slot_t *commands, commands_t handle, texture_t texture, const texture_region_t &requested, const char *function)
        {
            texture_slot_t *slot = _texture_slot(state, texture);
            if (!slot)
            {
                set_error("%s: invalid texture handle", function);
                return {};
            }
            if (texture_format_is_depth(slot->format))
            {
                set_error("%s: depth formats cannot be read back", function);
                return {};
            }
            texture_region_t region = requested;
            if (!_complete_region(slot, &region, function))
            {
                return {};
            }
            uint64_t bytes = (uint64_t)texture_format_level_size(slot->format, region.width, region.height) * region.depth;
            if (!bytes || bytes > UINT32_MAX)
            {
                set_error("%s: a region of %llu bytes cannot be read in one transfer", function, (unsigned long long)bytes);
                return {};
            }
            read_request_t request = _read_request(state, commands, handle, (uint32_t)bytes, function);
            read_slot_t *read = _read_slot(state, request);
            if (!read)
            {
                return {};
            }
            read->texture = true;
            read->format = slot->format;
            read->width = region.width;
            read->height = region.height;
            SDL_GPUTextureRegion source = {};
            source.texture = slot->texture;
            source.mip_level = region.mipmap_level;
            source.layer = region.layer;
            source.x = region.x;
            source.y = region.y;
            source.z = region.z;
            source.w = region.width;
            source.h = region.height;
            source.d = region.depth;
            SDL_GPUTextureTransferInfo destination = {};
            destination.transfer_buffer = read->transfer;
            destination.pixels_per_row = region.width;
            destination.rows_per_layer = region.height;
            SDL_DownloadFromGPUTexture(_copy_pass(commands), &source, &destination);
            return request;
        }

        static read_request_t _request_buffer(graphics_context_t *state, commands_slot_t *commands, commands_t handle, buffer_t buffer, uint32_t offset, uint32_t length, const char *function)
        {
            buffer_slot_t *slot = _buffer_slot(state, buffer);
            if (!slot)
            {
                set_error("%s: invalid buffer handle", function);
                return {};
            }
            if (offset > slot->size || (length && length > slot->size - offset)) // not offset + length, which wraps
            {
                set_error("%s: range %u + %u exceeds the buffer size %u", function, offset, length, slot->size);
                return {};
            }
            uint32_t range = length ? length : slot->size - offset;
            if (!range)
            {
                set_error("%s: an empty range (offset %u of %u bytes)", function, offset, slot->size);
                return {};
            }
            read_request_t request = _read_request(state, commands, handle, range, function);
            read_slot_t *read = _read_slot(state, request);
            if (!read)
            {
                return {};
            }
            SDL_GPUBufferRegion source = {slot->buffer, offset, range};
            SDL_GPUTransferBufferLocation destination = {read->transfer, 0};
            SDL_DownloadFromGPUBuffer(_copy_pass(commands), &source, &destination);
            return request;
        }

        read_request_t request_read(commands_t commands, texture_t texture, const texture_region_t &region)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "request_read");
            return slot ? _request_texture(state, slot, commands, texture, region, "request_read") : read_request_t{};
        }

        read_request_t request_read(commands_t commands, buffer_t buffer, uint32_t offset, uint32_t length)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "request_read");
            return slot ? _request_buffer(state, slot, commands, buffer, offset, length, "request_read") : read_request_t{};
        }

        // The implicit commands' handle: the frame's, or this thread's upload commands.
        static commands_t _implicit_handle(graphics_context_t *state, commands_slot_t *slot)
        {
            commands_slot_t *frame = _frame_slot(state);
            if (frame == slot)
            {
                return state->frame;
            }
            staging_t *staging = _thread_staging(state, false);
            return staging ? staging->upload_commands : commands_t{};
        }

        read_request_t request_read(context_t context, texture_t texture, const texture_region_t &region)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("request_read: invalid graphics context");
                return {};
            }
            commands_slot_t *commands = _implicit_commands(state);
            return commands ? _request_texture(state, commands, _implicit_handle(state, commands), texture, region, "request_read") : read_request_t{};
        }

        read_request_t request_read(context_t context, buffer_t buffer, uint32_t offset, uint32_t length)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("request_read: invalid graphics context");
                return {};
            }
            commands_slot_t *commands = _implicit_commands(state);
            return commands ? _request_buffer(state, commands, _implicit_handle(state, commands), buffer, offset, length, "request_read") : read_request_t{};
        }

        void _reads_submitted(graphics_context_t *state, commands_t commands, SDL_GPUFence *fence)
        {
            read_fence_t *shared = fence ? allocate_struct<read_fence_t>(state->allocator) : nullptr;
            bool waited = false;
            if (fence && !shared)
            {
                // No room to share the fence: waited for here instead, the requests ready at once - the same answer, sooner
                // asked of this thread.
                SDL_WaitForGPUFences(state->device, true, &fence, 1);
                SDL_ReleaseGPUFence(state->device, fence);
                waited = true;
            }
            if (shared)
            {
                *shared = {fence, 0};
            }
            _lock(state);
            for (uint32_t slot_index = 0; slot_index < state->reads.capacity; slot_index++)
            {
                read_slot_t *slot = &state->reads.items[slot_index];
                if (!slot->transfer || slot->state != read_state_t::recorded || !handle_equals(slot->commands.handle, commands.handle))
                {
                    continue;
                }
                slot->commands = {};
                if (shared)
                {
                    slot->state = read_state_t::submitted;
                    slot->fence = shared;
                    shared->holders++;
                }
                else
                {
                    slot->state = waited ? read_state_t::submitted : read_state_t::failed; // waited above, or the submit refused
                }
            }
            bool unheld = shared && shared->holders == 0;
            _unlock(state);
            if (unheld)
            {
                // every request on these commands was destroyed before their submit
                SDL_ReleaseGPUFence(state->device, shared->fence);
                free(state->allocator, shared, sizeof(*shared));
            }
        }

        void _reads_free_all(graphics_context_t *state)
        {
            uint32_t untaken = 0;
            for (uint32_t slot_index = 0; slot_index < state->reads.capacity; slot_index++)
            {
                read_slot_t *slot = &state->reads.items[slot_index];
                if (!slot->transfer)
                {
                    continue;
                }
                untaken++;
                handle_t handle = handle_make(slot_index, handle_type_t::read_request, (uint32_t)atomic_load(&state->reads.generations[slot_index]));
                _read_free(state, {handle}, slot);
            }
            if (untaken)
            {
                log_warn("graphics: %u read request(s) never taken, freed at destroy", untaken);
            }
        }

        bool is_valid(context_t context, read_request_t request)
        {
            graphics_context_t *state = _context_slot(context);
            return state && _read_slot(state, request) != nullptr;
        }

        void destroy(context_t context, read_request_t request)
        {
            graphics_context_t *state = _context_slot(context);
            read_slot_t *slot = state ? _read_slot(state, request) : nullptr;
            if (!slot || slot->taking)
            {
                return;
            }
            _read_free(state, request, slot);
        }

        // Ready, asked of the fence without waiting; `said` sets error() for a request that never will be.
        static bool _read_is_ready(graphics_context_t *state, read_slot_t *slot, const char *function)
        {
            _lock(state); // the submitting thread writes these
            read_state_t read_state = slot->state;
            SDL_GPUFence *fence = slot->fence ? slot->fence->fence : nullptr;
            _unlock(state);
            if (read_state == read_state_t::failed)
            {
                set_error("%s: the request never will be ready: the commands carrying it were not submitted (SDL refused them, or they were cancelled)", function);
                return false;
            }
            if (read_state == read_state_t::recorded)
            {
                return false;
            }
            return !fence || SDL_QueryGPUFence(state->device, fence);
        }

        bool read_ready(context_t context, read_request_t request)
        {
            graphics_context_t *state = _context_slot(context);
            read_slot_t *slot = state ? _read_slot(state, request) : nullptr;
            if (!slot)
            {
                set_error("read_ready: invalid read request");
                return false;
            }
            return _read_is_ready(state, slot, "read_ready");
        }

        bool read_wait(context_t context, read_request_t request)
        {
            graphics_context_t *state = _context_slot(context);
            read_slot_t *slot = state ? _read_slot(state, request) : nullptr;
            if (!slot)
            {
                set_error("read_wait: invalid read request");
                return false;
            }
            _lock(state);
            read_state_t read_state = slot->state;
            commands_t carrying = slot->commands;
            _unlock(state);
            if (read_state == read_state_t::recorded)
            {
                // On this thread's implicit upload commands: submitted here, as flush() would. On any other commands not
                // yet submitted - the open frame, commands an app began - a wait would never end.
                staging_t *staging = _thread_staging(state, false);
                if (!staging || !handle_is_valid(staging->upload_commands.handle) || !handle_equals(staging->upload_commands.handle, carrying.handle))
                {
                    set_error("read_wait: the commands carrying the request are not submitted yet: submit them (or end the frame) first");
                    return false;
                }
                flush(context);
            }
            _lock(state);
            read_state = slot->state;
            SDL_GPUFence *fence = slot->fence ? slot->fence->fence : nullptr;
            _unlock(state);
            if (read_state != read_state_t::submitted)
            {
                return _read_is_ready(state, slot, "read_wait"); // failed: said
            }
            if (fence)
            {
                SDL_WaitForGPUFences(state->device, true, &fence, 1);
            }
            return true;
        }

        // A take begun: the request is ready, and this thread now holds it; false + error() otherwise.
        static read_slot_t *_take_begin(graphics_context_t *state, read_request_t request, const char *function)
        {
            read_slot_t *slot = _read_slot(state, request);
            if (!slot)
            {
                set_error("%s: invalid read request", function);
                return nullptr;
            }
            if (!_read_is_ready(state, slot, function))
            {
                if (slot->state != read_state_t::failed)
                {
                    set_error("%s: the request is not ready (read_ready asks, read_wait waits)", function);
                }
                return nullptr;
            }
            _lock(state);
            bool mine = !slot->taking;
            slot->taking = true;
            _unlock(state);
            if (!mine)
            {
                set_error("%s: another thread is taking the request", function);
                return nullptr;
            }
            return slot;
        }

        static void _take_refused(graphics_context_t *state, read_slot_t *slot)
        {
            _lock(state);
            slot->taking = false; // kept: a room refused, the request may be taken again
            _unlock(state);
        }

        bool read_take(context_t context, read_request_t request, allocator_t *allocator, void **data, uint32_t *size)
        {
            *data = nullptr;
            *size = 0;
            graphics_context_t *state = _context_slot(context);
            read_slot_t *slot = state ? _take_begin(state, request, "read_take") : nullptr;
            if (!slot)
            {
                if (!state)
                {
                    set_error("read_take: invalid graphics context");
                }
                return false;
            }
            const void *mapped = SDL_MapGPUTransferBuffer(state->device, slot->transfer, false);
            void *bytes = mapped ? allocate(allocator, slot->size) : nullptr;
            if (!bytes)
            {
                set_error(mapped ? "read_take: the room for %u byte(s) was refused" : "read_take: SDL_MapGPUTransferBuffer failed (%u bytes)", slot->size);
                if (mapped)
                {
                    SDL_UnmapGPUTransferBuffer(state->device, slot->transfer);
                }
                _take_refused(state, slot);
                return false;
            }
            memcpy(bytes, mapped, slot->size);
            SDL_UnmapGPUTransferBuffer(state->device, slot->transfer);
            *data = bytes;
            *size = slot->size;
            _read_free(state, request, slot);
            return true;
        }

        // A texture's bytes as RGBA8, as read_texture always converted them: 8-bit RGBA / BGRA as they are, rgba16f /
        // rgba32f clamped to 0..1, rgb10a2 rescaled.
        static bool _convertible(texture_format_t format)
        {
            return format == texture_format_t::rgba8 || format == texture_format_t::rgba8_srgb || format == texture_format_t::bgra8 || format == texture_format_t::bgra8_srgb || format == texture_format_t::rgba16f || format == texture_format_t::rgba32f || format == texture_format_t::rgb10a2;
        }

        static void _convert_rgba8(texture_format_t format, const uint8_t *mapped, uint32_t pixel_count, uint8_t *pixels)
        {
            if (format == texture_format_t::rgba8 || format == texture_format_t::rgba8_srgb)
            {
                memcpy(pixels, mapped, (size_t)pixel_count * 4);
            }
            else if (format == texture_format_t::bgra8 || format == texture_format_t::bgra8_srgb)
            {
                for (uint32_t pixel_index = 0; pixel_index < pixel_count; pixel_index++)
                {
                    pixels[pixel_index * 4 + 0] = mapped[pixel_index * 4 + 2];
                    pixels[pixel_index * 4 + 1] = mapped[pixel_index * 4 + 1];
                    pixels[pixel_index * 4 + 2] = mapped[pixel_index * 4 + 0];
                    pixels[pixel_index * 4 + 3] = mapped[pixel_index * 4 + 3];
                }
            }
            else if (format == texture_format_t::rgba16f || format == texture_format_t::rgba32f)
            {
                // plain values clamped to 0..1, no transfer function: an HDR backbuffer reads back as its SDR range
                for (uint32_t pixel_index = 0; pixel_index < pixel_count; pixel_index++)
                {
                    for (uint32_t channel = 0; channel < 4; channel++)
                    {
                        float32_t value = 0.0f;
                        if (format == texture_format_t::rgba16f)
                        {
                            uint16_t half = 0;
                            memcpy(&half, mapped + ((size_t)pixel_index * 4 + channel) * 2, 2);
                            value = _half_to_float(half);
                        }
                        else
                        {
                            memcpy(&value, mapped + ((size_t)pixel_index * 4 + channel) * 4, 4);
                        }
                        pixels[pixel_index * 4 + channel] = _unorm8(value);
                    }
                }
            }
            else
            {
                // rgb10a2: red in the low bits
                for (uint32_t pixel_index = 0; pixel_index < pixel_count; pixel_index++)
                {
                    uint32_t packed = 0;
                    memcpy(&packed, mapped + (size_t)pixel_index * 4, 4);
                    pixels[pixel_index * 4 + 0] = (uint8_t)(((packed & 1023) * 255 + 511) / 1023);
                    pixels[pixel_index * 4 + 1] = (uint8_t)((((packed >> 10) & 1023) * 255 + 511) / 1023);
                    pixels[pixel_index * 4 + 2] = (uint8_t)((((packed >> 20) & 1023) * 255 + 511) / 1023);
                    pixels[pixel_index * 4 + 3] = (uint8_t)((packed >> 30) * 85);
                }
            }
        }

        bool read_take(context_t context, read_request_t request, allocator_t *allocator, image_t *out_image)
        {
            *out_image = {};
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("read_take: invalid graphics context");
                return false;
            }
            read_slot_t *peek = _read_slot(state, request);
            if (peek && (!peek->texture || !_convertible(peek->format)))
            {
                set_error("read_take: %s cannot be taken as an RGBA8 image (8-bit RGBA / BGRA, rgba16f, rgba32f and rgb10a2 can); take its bytes", peek->texture ? "a texture of this format" : "a buffer's range");
                return false;
            }
            read_slot_t *slot = _take_begin(state, request, "read_take");
            if (!slot)
            {
                return false;
            }
            uint32_t pixel_count = slot->width * slot->height; // one plane: an image is 2D
            const uint8_t *mapped = (const uint8_t *)SDL_MapGPUTransferBuffer(state->device, slot->transfer, false);
            uint8_t *pixels = mapped ? (uint8_t *)allocate(allocator, (size_t)pixel_count * 4) : nullptr;
            if (!pixels)
            {
                set_error(mapped ? "read_take: the room for %u x %u RGBA8 pixel(s) was refused" : "read_take: SDL_MapGPUTransferBuffer failed (%u x %u)", slot->width, slot->height);
                if (mapped)
                {
                    SDL_UnmapGPUTransferBuffer(state->device, slot->transfer);
                }
                _take_refused(state, slot);
                return false;
            }
            _convert_rgba8(slot->format, mapped, pixel_count, pixels);
            SDL_UnmapGPUTransferBuffer(state->device, slot->transfer);
            out_image->width = slot->width;
            out_image->height = slot->height;
            out_image->allocator = allocator;
            out_image->pixels = pixels;
            _read_free(state, request, slot);
            return true;
        }

        // ---- the waiting reads: a request on commands of their own, submitted, waited for, taken ----

        // Commands of the read's own, after this thread's pending uploads: they take the implicit commands' room, which
        // the read requests bound (graphics.cpp).
        static commands_t _read_commands(graphics_context_t *state, context_t context)
        {
            flush(context); // this thread's pending uploads are submitted first, so the read sees them
            return _begin_commands(state, true);
        }

        // Submitted, waited for and taken: the request answered whole, or false + error() and nothing left behind.
        static bool _read_through(graphics_context_t *state, context_t context, commands_t commands, read_request_t request, allocator_t *allocator, void **data, uint32_t *size, image_t *image)
        {
            commands_slot_t *slot = pool_get(&state->commands, commands.handle);
            if (!handle_is_valid(request.handle))
            {
                _submit(state, slot, commands); // nothing recorded but a refusal: given back
                return false;
            }
            bool taken = _submit(state, slot, commands) && read_wait(context, request) && (image ? read_take(context, request, allocator, image) : read_take(context, request, allocator, data, size));
            if (!taken && is_valid(context, request))
            {
                const char *said = string_duplicate(allocator_temporary(), error());
                destroy(context, request); // a refused room is not kept here: this read is a call, not a request
                set_error("%s", said);
            }
            return taken;
        }

        bool read_buffer(context_t context, buffer_t buffer, allocator_t *allocator, void **data, uint32_t *size, uint32_t offset, uint32_t length)
        {
            *data = nullptr;
            *size = 0;
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("read_buffer: invalid graphics context");
                return false;
            }
            buffer_slot_t *slot = _buffer_slot(state, buffer);
            if (slot && offset <= slot->size && !length && offset == slot->size)
            {
                return true; // an empty range: nothing to read, as before
            }
            commands_t commands = _read_commands(state, context);
            commands_slot_t *commands_slot = pool_get(&state->commands, commands.handle);
            if (!commands_slot)
            {
                return false;
            }
            read_request_t request = _request_buffer(state, commands_slot, commands, buffer, offset, length, "read_buffer");
            if (!_read_through(state, context, commands, request, allocator, data, size, nullptr))
            {
                if (strstr(error(), "refused") && !strstr(error(), "read_buffer"))
                {
                    set_error("read_buffer: %s", string_duplicate(allocator_temporary(), error()));
                }
                return false;
            }
            return true;
        }

        bool read_texture(context_t context, texture_t texture, allocator_t *allocator, image_t *out_image, const texture_region_t &requested)
        {
            *out_image = {};
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("read_texture: invalid graphics context");
                return false;
            }
            texture_slot_t *slot = _texture_slot(state, texture);
            if (!slot)
            {
                set_error("read_texture: invalid texture handle");
                return false;
            }
            if (!_convertible(slot->format))
            {
                set_error("read_texture: format %u cannot be read as RGBA8 (8-bit RGBA / BGRA, rgba16f, rgba32f and rgb10a2 can)", (uint32_t)slot->format);
                return false;
            }
            texture_region_t region = requested;
            region.depth = 1; // an image is one 2D plane; z picks the plane of a 3D texture
            commands_t commands = _read_commands(state, context);
            commands_slot_t *commands_slot = pool_get(&state->commands, commands.handle);
            if (!commands_slot)
            {
                return false;
            }
            read_request_t request = _request_texture(state, commands_slot, commands, texture, region, "read_texture");
            if (!_read_through(state, context, commands, request, allocator, nullptr, nullptr, out_image))
            {
                if (strstr(error(), "refused") && !strstr(error(), "read_texture"))
                {
                    set_error("read_texture: %s", string_duplicate(allocator_temporary(), error()));
                }
                return false;
            }
            return true;
        }

        bool read_texture(context_t context, texture_t texture, allocator_t *allocator, void **data, uint32_t *size, const texture_region_t &requested)
        {
            *data = nullptr;
            *size = 0;
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("read_texture: invalid graphics context");
                return false;
            }
            commands_t commands = _read_commands(state, context);
            commands_slot_t *commands_slot = pool_get(&state->commands, commands.handle);
            if (!commands_slot)
            {
                return false;
            }
            read_request_t request = _request_texture(state, commands_slot, commands, texture, requested, "read_texture");
            if (!_read_through(state, context, commands, request, allocator, data, size, nullptr))
            {
                if (strstr(error(), "refused") && !strstr(error(), "read_texture"))
                {
                    set_error("read_texture: %s", string_duplicate(allocator_temporary(), error()));
                }
                return false;
            }
            return true;
        }
    } // namespace graphics
} // namespace pyco
