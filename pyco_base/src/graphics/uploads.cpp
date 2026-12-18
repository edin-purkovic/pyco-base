// uploads.cpp - how data gets to the GPU: the per-thread staging ring, the copy pass it is
// collected into (closed before any other pass, a blit or a submit), the buffer and texture
// uploads on top, and the public update() family.

#include "internal.h"

namespace pyco
{
    namespace graphics
    {

        // ---- uploads ---------------------------------------------------------------
        // Every upload: memcpy into the calling thread's staging ring (map, copy, unmap -
        // SDL wants the buffer unmapped before the upload is encoded), then one
        // SDL_UploadToGPU* in the commands' copy pass. The copy pass stays open until the
        // commands need another pass, a blit or the submit, so consecutive uploads share it.
        // The ring cycles (fresh backing while the GPU keeps reading the old one) only when
        // it wraps or after a submit referenced it - not at every pass boundary.

        constexpr uint32_t STAGING_ALIGNMENT = 512; // D3D12's texture placement alignment; harmless elsewhere

        static void _release_thread_staging(void *user_data); // defined below, with the ring it hands back

        static uint32_t _align_up(uint32_t value, uint32_t alignment) { return (value + alignment - 1) / alignment * alignment; }

        // The calling thread's staging slot; claimed on first use when `claim`.
        staging_t *_thread_staging(graphics_context_t *state, bool claim)
        {
            int64_t id = (int64_t)thread_id();
            for (uint32_t staging_index = 0; staging_index < MAXIMUM_UPLOAD_THREADS; staging_index++)
            {
                if (atomic_load(&state->stagings[staging_index].thread_id) == id)
                {
                    return &state->stagings[staging_index];
                }
            }
            if (!claim)
            {
                return nullptr;
            }
            staging_t *staging = nullptr;
            _lock(state);
            for (uint32_t staging_index = 0; staging_index < MAXIMUM_UPLOAD_THREADS && !staging; staging_index++)
            {
                if (atomic_load(&state->stagings[staging_index].thread_id) == 0)
                {
                    staging = &state->stagings[staging_index];
                    staging->buffer = nullptr;
                    staging->used = 0;
                    staging->cycle_next = false;
                    staging->upload_commands = {};
                    atomic_store(&staging->thread_id, id);
                }
            }
            _unlock(state);
            if (!staging)
            {
                set_error("graphics: more than MAXIMUM_UPLOAD_THREADS (%u) threads upload to this context", MAXIMUM_UPLOAD_THREADS);
                return nullptr;
            }
            // Hand the slot back when this thread exits, once per thread and for every context
            // (the callback walks them all). Without this a slot is spent per thread for the
            // process lifetime and the 33rd uploading thread fails.
            static thread_local bool release_registered = false;
            if (!release_registered)
            {
                release_registered = true;
                _on_thread_exit(_release_thread_staging, nullptr);
            }
            return staging;
        }

        void _close_copy_pass(commands_slot_t *slot)
        {
            if (slot->copy)
            {
                SDL_EndGPUCopyPass(slot->copy);
                slot->copy = nullptr;
            }
        }

        // SDL allows one copy pass at a time on a command buffer, and a render pass, a blit or a
        // submit may not follow an open one, so everything that starts one closes ours first
        // through this - the ui core's upload among them.
        void _close_copy_pass(commands_t commands)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "_close_copy_pass");
            if (slot)
            {
                _close_copy_pass(slot);
            }
        }

        // The commands' copy pass, opened on demand.
        SDL_GPUCopyPass *_copy_pass(commands_slot_t *slot)
        {
            PYCO_ASSERT(!slot->in_pass && !slot->in_compute_pass && "uploads and copies are not allowed inside a pass");
            if (!slot->copy)
            {
                slot->copy = SDL_BeginGPUCopyPass(slot->command_buffer);
                slot->counts.copy_passes++;
            }
            return slot->copy;
        }

        struct staged_t
        {
            SDL_GPUTransferBuffer *buffer;
            uint32_t offset;
            bool dedicated; // larger than the ring: its own transfer buffer, released after recording (SDL defers the free)
            bool cycled;    // the ring asked for a fresh backing: it wrapped, or a submit had read it
        };

        // What an upload staged, counted on the commands that record it.
        static void _count_upload(commands_slot_t *commands, const staged_t &staged, uint32_t size)
        {
            commands->counts.bytes_uploaded += size;
            commands->counts.staging_cycles += staged.cycled ? 1 : 0;
            commands->counts.dedicated_transfers += staged.dedicated ? 1 : 0;
        }

        // Copies `data` into the calling thread's staging ring (or a dedicated transfer buffer).
        static bool _stage(graphics_context_t *state, const void *data, uint32_t size, staged_t *staged)
        {
            *staged = {};
            if (size > STAGING_BUFFER_SIZE)
            {
                SDL_GPUTransferBufferCreateInfo info = {};
                info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
                info.size = size;
                staged->buffer = SDL_CreateGPUTransferBuffer(state->device, &info);
                staged->dedicated = true;
                if (!staged->buffer)
                {
                    set_error("SDL_CreateGPUTransferBuffer failed: %s", SDL_GetError());
                    return false;
                }
                void *mapped = SDL_MapGPUTransferBuffer(state->device, staged->buffer, false);
                if (!mapped)
                {
                    set_error("SDL_MapGPUTransferBuffer failed: %s", SDL_GetError());
                    SDL_ReleaseGPUTransferBuffer(state->device, staged->buffer);
                    *staged = {};
                    return false;
                }
                memcpy(mapped, data, size);
                SDL_UnmapGPUTransferBuffer(state->device, staged->buffer);
                return true;
            }
            staging_t *staging = _thread_staging(state, true);
            if (!staging)
            {
                return false;
            }
            if (!staging->buffer)
            {
                SDL_GPUTransferBufferCreateInfo info = {};
                info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
                info.size = STAGING_BUFFER_SIZE;
                staging->buffer = SDL_CreateGPUTransferBuffer(state->device, &info);
                if (!staging->buffer)
                {
                    set_error("SDL_CreateGPUTransferBuffer(staging) failed: %s", SDL_GetError());
                    return false;
                }
                _lock(state);
                state->staging_bytes += STAGING_BUFFER_SIZE;
                _unlock(state);
            }
            uint32_t offset = _align_up(staging->used, STAGING_ALIGNMENT);
            bool cycle = staging->cycle_next || offset + size > STAGING_BUFFER_SIZE;
            if (cycle)
            {
                offset = 0; // SDL swaps in fresh storage only if the GPU still references the old one; recorded uploads keep it
            }
            uint8_t *mapped = (uint8_t *)SDL_MapGPUTransferBuffer(state->device, staging->buffer, cycle);
            if (!mapped)
            {
                set_error("SDL_MapGPUTransferBuffer failed: %s", SDL_GetError());
                return false;
            }
            memcpy(mapped + offset, data, size);
            SDL_UnmapGPUTransferBuffer(state->device, staging->buffer);
            staging->used = offset + size;
            staging->cycle_next = false;
            staged->buffer = staging->buffer;
            staged->offset = offset;
            staged->cycled = cycle;
            return true;
        }

        static void _release_staged(graphics_context_t *state, staged_t *staged)
        {
            if (staged->dedicated)
            {
                SDL_ReleaseGPUTransferBuffer(state->device, staged->buffer);
            }
            *staged = {};
        }

        bool _upload_buffer(graphics_context_t *state, commands_slot_t *commands, SDL_GPUBuffer *destination, uint32_t offset, const void *data, uint32_t size, bool cycle)
        {
            staged_t staged = {};
            if (!_stage(state, data, size, &staged))
            {
                return false;
            }
            SDL_GPUTransferBufferLocation source = {staged.buffer, staged.offset};
            SDL_GPUBufferRegion region = {destination, offset, size};
            SDL_UploadToGPUBuffer(_copy_pass(commands), &source, &region, cycle);
            _count_upload(commands, staged, size);
            _release_staged(state, &staged);
            return true;
        }

        // Fills the zero fields of a region with "the rest of that level" and checks it against the texture.
        bool _complete_region(const texture_slot_t *slot, texture_region_t *region, const char *function)
        {
            uint32_t level_width = _mipmap_extent(slot->width, region->mipmap_level);
            uint32_t level_height = _mipmap_extent(slot->height, region->mipmap_level);
            bool volume = slot->type == texture_type_t::three_d;
            uint32_t level_depth = volume ? _mipmap_extent(slot->layers, region->mipmap_level) : 1;
            if (!region->width)
            {
                region->width = region->x < level_width ? level_width - region->x : 0;
            }
            if (!region->height)
            {
                region->height = region->y < level_height ? level_height - region->y : 0;
            }
            if (!region->depth)
            {
                region->depth = region->z < level_depth ? level_depth - region->z : 0;
            }
            if (region->mipmap_level >= slot->mipmap_levels || (!volume && region->layer >= slot->layers) || (volume && region->layer))
            {
                set_error("%s: level %u / layer %u is outside the texture (%u level(s), %u layer(s))", function, region->mipmap_level, region->layer, slot->mipmap_levels, slot->layers);
                return false;
            }
            if (!region->width || !region->height || !region->depth || region->x + region->width > level_width || region->y + region->height > level_height || region->z + region->depth > level_depth)
            {
                set_error("%s: region %u,%u,%u + %ux%ux%u is outside level %u (%ux%ux%u)", function, region->x, region->y, region->z, region->width, region->height, region->depth, region->mipmap_level, level_width, level_height, level_depth);
                return false;
            }
            texture_block_t block = texture_format_block(slot->format);
            if (block.width > 1 || block.height > 1)
            {
                // compressed data comes in whole blocks: the region starts on a block and ends on one or at the level's edge
                bool aligned = region->x % block.width == 0 && region->y % block.height == 0 && (region->width % block.width == 0 || region->x + region->width == level_width) && (region->height % block.height == 0 || region->y + region->height == level_height);
                if (!aligned)
                {
                    set_error("%s: region %u,%u + %ux%u is not aligned to the %ux%u blocks of the compressed format", function, region->x, region->y, region->width, region->height, block.width, block.height);
                    return false;
                }
            }
            return true;
        }

        static bool _upload_texture_region(graphics_context_t *state, commands_slot_t *commands, texture_slot_t *slot, const void *data, uint32_t size, texture_region_t region)
        {
            if (!_complete_region(slot, &region, "update"))
            {
                return false;
            }
            uint32_t expected = texture_format_level_size(slot->format, region.width, region.height) * region.depth;
            if (expected && size < expected)
            {
                set_error("update: %u bytes given, %u expected for %ux%ux%u", size, expected, region.width, region.height, region.depth);
                return false;
            }
            staged_t staged = {};
            if (!_stage(state, data, size, &staged))
            {
                return false;
            }
            SDL_GPUTextureTransferInfo source = {};
            source.transfer_buffer = staged.buffer;
            source.offset = staged.offset;
            source.pixels_per_row = region.width;
            source.rows_per_layer = region.height;
            SDL_GPUTextureRegion sdl_region = {};
            sdl_region.texture = slot->texture;
            sdl_region.mip_level = region.mipmap_level;
            sdl_region.layer = region.layer;
            sdl_region.x = region.x;
            sdl_region.y = region.y;
            sdl_region.z = region.z;
            sdl_region.w = region.width;
            sdl_region.h = region.height;
            sdl_region.d = region.depth;
            // Cycling swaps in fresh storage (no stall when the GPU still reads the old one) but
            // drops everything else in the texture, so only a whole-texture upload may cycle.
            bool whole = region.mipmap_level == 0 && region.x == 0 && region.y == 0 && region.z == 0 && region.width == slot->width && region.height == slot->height &&
                         (slot->type == texture_type_t::three_d ? slot->mipmap_levels == 1 && region.depth == slot->layers : _single_subresource(slot));
            SDL_UploadToGPUTexture(_copy_pass(commands), &source, &sdl_region, whole);
            _count_upload(commands, staged, size);
            _release_staged(state, &staged);
            return true;
        }

        // Level 0: one layer, or every layer when the data covers them all.
        bool _upload_texture(graphics_context_t *state, commands_slot_t *commands, texture_slot_t *slot, const void *data, uint32_t size)
        {
            uint32_t layer_bytes = texture_format_level_size(slot->format, slot->width, slot->height);
            bool all_layers = slot->layers > 1 && layer_bytes && size >= layer_bytes * slot->layers;
            if (!all_layers)
            {
                return _upload_texture_region(state, commands, slot, data, size, {});
            }
            if (slot->type == texture_type_t::three_d)
            {
                return _upload_texture_region(state, commands, slot, data, size, {.depth = slot->layers});
            }
            for (uint32_t layer = 0; layer < slot->layers; layer++)
            {
                if (!_upload_texture_region(state, commands, slot, (const uint8_t *)data + (size_t)layer * layer_bytes, layer_bytes, {.layer = layer}))
                {
                    return false;
                }
            }
            return true;
        }

        // Where update(gpu, ...), make_* with data and the context overloads of the texture
        // operations record: the calling thread's open frame commands (ordered before the
        // frame's later passes), else its implicit upload commands, begun on demand and
        // submitted by flush() / the main thread's begin_frame.
        commands_slot_t *_implicit_commands(graphics_context_t *state)
        {
            commands_slot_t *frame = _frame_slot(state);
            if (frame)
            {
                return frame;
            }
            staging_t *staging = _thread_staging(state, true);
            if (!staging)
            {
                return nullptr;
            }
            if (handle_is_valid(staging->upload_commands.handle))
            {
                commands_slot_t *open = pool_get(&state->commands, staging->upload_commands.handle);
                if (open)
                {
                    return open;
                }
                staging->upload_commands = {}; // submitted or released elsewhere: begin fresh ones, as flush() does
            }
            commands_t commands = _begin_commands(state, true);
            if (!handle_is_valid(commands.handle))
            {
                return nullptr;
            }
            commands_slot_t *slot = pool_get(&state->commands, commands.handle);
            staging->upload_commands = commands;
            return slot;
        }

        void _flush_thread_uploads()
        {
            for (uint32_t context_index = 0; context_index < _context_capacity(); context_index++)
            {
                graphics_context_t *state = _context_at(context_index);
                if (state)
                {
                    flush(state->self);
                }
            }
        }

        // _on_thread_exit, registered on the thread's first staging claim: submits what the
        // thread left unflushed, then hands its staging ring back on every context. Slots are
        // a fixed array (MAXIMUM_UPLOAD_THREADS), so without this every thread that ever
        // uploaded holds one until the context dies.
        static void _release_thread_staging(void *user_data)
        {
            PYCO_UNUSED(user_data);
            _flush_thread_uploads(); // while the ring is still this thread's: submit, then free
            int64_t id = (int64_t)thread_id();
            for (uint32_t context_index = 0; context_index < _context_capacity(); context_index++)
            {
                graphics_context_t *state = _context_at(context_index);
                if (!state)
                {
                    continue;
                }
                _lock(state); // against another thread claiming a slot in _thread_staging
                for (uint32_t staging_index = 0; staging_index < MAXIMUM_UPLOAD_THREADS; staging_index++)
                {
                    staging_t *staging = &state->stagings[staging_index];
                    if (atomic_load(&staging->thread_id) != id)
                    {
                        continue;
                    }
                    if (staging->buffer)
                    {
                        SDL_ReleaseGPUTransferBuffer(state->device, staging->buffer);
                        state->staging_bytes -= STAGING_BUFFER_SIZE;
                    }
                    staging->buffer = nullptr;
                    staging->used = 0;
                    staging->cycle_next = false;
                    staging->upload_commands = {};
                    atomic_store(&staging->thread_id, 0); // last: clearing the id is what frees the slot
                }
                _unlock(state);
            }
        }

        static bool _update_buffer(graphics_context_t *state, commands_slot_t *commands, buffer_t buffer, const void *data, uint32_t size, uint32_t offset)
        {
            buffer_slot_t *slot = _buffer_slot(state, buffer);
            if (!slot)
            {
                set_error("update: invalid buffer handle");
                return false;
            }
            if (offset + size > slot->size)
            {
                set_error("update: range %u..%u exceeds buffer size %u", offset, offset + size, slot->size);
                return false;
            }
            bool whole = offset == 0 && size == slot->size; // cycling avoids stalls when the GPU still reads the old contents
            return _upload_buffer(state, commands, slot->buffer, offset, data, size, whole);
        }

        bool _update_contents(commands_t commands, buffer_t buffer, const void *data, uint32_t size)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "_update_contents");
            if (!slot)
            {
                return false;
            }
            buffer_slot_t *buffer_slot = _buffer_slot(state, buffer);
            if (!buffer_slot)
            {
                set_error("_update_contents: invalid buffer handle");
                return false;
            }
            if (size > buffer_slot->size)
            {
                set_error("_update_contents: %u byte(s) exceed buffer size %u", size, buffer_slot->size);
                return false;
            }
            if (size == 0)
            {
                return true; // nothing to write, and the buffer is as it was
            }
            // Cycled as a whole update is: the buffer's contents are replaced from its start, so what a frame
            // still in flight reads is never written under it - and what lies past `size` in the cycled buffer is undefined.
            return _upload_buffer(state, slot, buffer_slot->buffer, 0, data, size, true);
        }

        static bool _update_texture(graphics_context_t *state, commands_slot_t *commands, texture_t texture, const void *data, uint32_t size, const texture_region_t &region)
        {
            texture_slot_t *slot = _texture_slot(state, texture);
            if (!slot)
            {
                set_error("update: invalid texture handle");
                return false;
            }
            return _upload_texture_region(state, commands, slot, data, size, region);
        }

        bool update(commands_t commands, buffer_t buffer, const void *data, uint32_t size, uint32_t offset)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "update");
            return slot && _update_buffer(state, slot, buffer, data, size, offset);
        }

        bool update(commands_t commands, texture_t texture, const void *data, uint32_t size)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "update");
            return slot && _update_texture(state, slot, texture, data, size, {});
        }

        bool update(commands_t commands, texture_t texture, const void *data, uint32_t size, const texture_region_t &region)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(commands, &state, "update");
            return slot && _update_texture(state, slot, texture, data, size, region);
        }

        bool update(context_t context, buffer_t buffer, const void *data, uint32_t size, uint32_t offset)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("update: invalid graphics context");
                return false;
            }
            commands_slot_t *commands = _implicit_commands(state);
            return commands && _update_buffer(state, commands, buffer, data, size, offset);
        }

        bool update(context_t context, texture_t texture, const void *data, uint32_t size)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("update: invalid graphics context");
                return false;
            }
            commands_slot_t *commands = _implicit_commands(state);
            return commands && _update_texture(state, commands, texture, data, size, {});
        }

        bool update(context_t context, texture_t texture, const void *data, uint32_t size, const texture_region_t &region)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("update: invalid graphics context");
                return false;
            }
            commands_slot_t *commands = _implicit_commands(state);
            return commands && _update_texture(state, commands, texture, data, size, region);
        }
    } // namespace graphics
} // namespace pyco
