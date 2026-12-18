// records.cpp - per-draw records: a CPU arena appended between passes and the storage buffer
// it is uploaded into before the next pass, both growing together, plus the per-instance
// index buffer @record_index reads.

#include "internal.h"

namespace pyco
{
    namespace graphics
    {

        // 0 .. RECORD_INDEX_CAPACITY - 1 as a vertex buffer: the per-instance attribute behind @record_index.
        bool _ensure_record_indices(graphics_context_t *state)
        {
            if (is_valid(state->self, state->record_indices))
            {
                return true;
            }
            uint32_t *indices = allocate_array<uint32_t>(allocator_temporary(), RECORD_INDEX_CAPACITY);
            for (uint32_t index = 0; index < RECORD_INDEX_CAPACITY; index++)
            {
                indices[index] = index;
            }
            state->record_indices = make_buffer(state->self, {.usage = BUFFER_USAGE_VERTEX, .data = indices, .data_size = RECORD_INDEX_CAPACITY * sizeof(uint32_t), .label = "bk record indices"});
            return is_valid(state->self, state->record_indices);
        }

        records_t make_records(context_t context, const records_description_t &description)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("make_records: invalid graphics context");
                return {};
            }
            if (description.stride == 0 || description.stride % 4)
            {
                set_error("make_records(%s): the stride is the element's size, a positive multiple of 4, not %u", description.label ? description.label : "?", description.stride);
                return {};
            }
            uint32_t capacity = description.capacity ? description.capacity : 1024;
            uint64_t bytes = (uint64_t)capacity * description.stride; // 64-bit, as in _grow_records: the product leaves uint32
            if (bytes > 0xffffffffull)
            {
                set_error("make_records(%s): %u records of %u bytes is more than the 4 GB one buffer can hold", description.label ? description.label : "?", capacity, description.stride);
                return {};
            }
            buffer_t buffer = make_buffer(context, {.usage = BUFFER_USAGE_STORAGE, .size = (uint32_t)bytes, .label = description.label ? description.label : "bk records"});
            if (!is_valid(context, buffer))
            {
                return {};
            }
            _lock(state);
            handle_t handle = pool_alloc(&state->records);
            _unlock(state);
            if (!handle_is_valid(handle))
            {
                set_error("make_records: pool exhausted (POOL_RECORDS = %u)", POOL_RECORDS);
                destroy(context, buffer);
                return {};
            }
            records_slot_t *slot = pool_get(&state->records, handle);
            slot->buffer = buffer;
            slot->stride = description.stride;
            slot->capacity = capacity;
            slot->data = (uint8_t *)allocate(state->allocator, (size_t)capacity * description.stride);
            slot->count = 0;
            slot->uploaded = 0;
            slot->cycle = true;
            snprintf(slot->label, sizeof(slot->label), "%s", description.label ? description.label : "records");
            return {handle};
        }

        void destroy(context_t context, records_t records)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("destroy: invalid graphics context");
                return;
            }
            records_slot_t *slot = _records_slot(state, records);
            if (!slot)
            {
                return;
            }
            free(state->allocator, slot->data, (size_t)slot->capacity * slot->stride);
            destroy(context, slot->buffer);
            _lock(state);
            pool_release(&state->records, records.handle);
            _unlock(state);
        }

        bool is_valid(context_t context, records_t records)
        {
            graphics_context_t *state = _context_slot(context);
            return state && _records_slot(state, records) != nullptr;
        }

        // Doubles until `needed` records fit: a larger SDL buffer under the same handle (SDL keeps the
        // old one until in-flight work is done and a command buffer holds what it bound), then the arena.
        static bool _grow_records(graphics_context_t *state, records_slot_t *slot, uint64_t needed)
        {
            // 64-bit throughout. In 32 bits `capacity *= 2` never terminates - from a capacity of
            // 0 it stays 0, and past 2^31 it overflows to 0 - and the byte size wraps, which would
            // size the SDL buffer below the size_t maths the CPU array already uses correctly.
            uint64_t capacity = slot->capacity ? slot->capacity : 1;
            while (capacity < needed)
            {
                capacity *= 2;
            }
            uint64_t bytes = capacity * slot->stride;
            if (bytes > 0xffffffffull)
            {
                set_error("append(%s): %llu records of %u bytes is more than the 4 GB one buffer can hold", slot->label, (unsigned long long)capacity, slot->stride);
                return false;
            }
            buffer_slot_t *buffer = _buffer_slot(state, slot->buffer);
            SDL_GPUBufferCreateInfo info = {};
            info.size = (uint32_t)bytes;
            info.usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ;
            SDL_GPUBuffer *grown = SDL_CreateGPUBuffer(state->device, &info);
            if (!grown)
            {
                set_error("SDL_CreateGPUBuffer failed: %s", SDL_GetError());
                return false;
            }
            SDL_SetGPUBufferName(state->device, grown, slot->label);
            SDL_ReleaseGPUBuffer(state->device, buffer->buffer);
            buffer->buffer = grown;
            _lock(state);
            state->buffer_bytes += (uint64_t)info.size - buffer->size; // grown in place: statistics follows the handle's buffer
            _unlock(state);
            buffer->size = info.size;
            uint8_t *data = (uint8_t *)allocate(state->allocator, (size_t)bytes);
            memcpy(data, slot->data, (size_t)slot->count * slot->stride);
            free(state->allocator, slot->data, (size_t)slot->capacity * slot->stride); // the old capacity, before it is replaced
            slot->data = data;
            slot->capacity = (uint32_t)capacity; // fits: capacity * stride is within uint32 and stride >= 4
            slot->uploaded = 0;                  // the new buffer is empty: everything goes up again, no cycling needed
            slot->cycle = false;
            log_debug("graphics: records '%s' grown to %u", slot->label, slot->capacity);
            return true;
        }

        uint32_t append(context_t context, records_t records, const void *data, uint32_t size)
        {
            graphics_context_t *state = _context_slot(context);
            records_slot_t *slot = state ? _records_slot(state, records) : nullptr;
            if (!slot)
            {
                set_error("append: invalid records handle");
                return RECORD_NONE;
            }
            PYCO_ASSERT(is_main_thread() && "append() is main-thread only: records belong to the frame");
            commands_slot_t *frame = _frame_slot(state);
            if (frame && (frame->in_pass || frame->in_compute_pass))
            {
                set_error("append(%s): inside a pass; a pass sees the records appended before it", slot->label);
                return RECORD_NONE;
            }
            if (size == 0 || size % slot->stride)
            {
                set_error("append(%s): %u bytes is not a multiple of the %u-byte stride", slot->label, size, slot->stride);
                return RECORD_NONE;
            }
            uint32_t count = size / slot->stride;
            uint64_t needed = (uint64_t)slot->count + count; // 64-bit: the sum leaves uint32 before the capacity does
            if (needed > slot->capacity && !_grow_records(state, slot, needed))
            {
                return RECORD_NONE;
            }
            memcpy(slot->data + (size_t)slot->count * slot->stride, data, size);
            uint32_t first = slot->count;
            slot->count += count;
            return first;
        }

        buffer_t records_buffer(context_t context, records_t records)
        {
            graphics_context_t *state = _context_slot(context);
            records_slot_t *slot = state ? _records_slot(state, records) : nullptr;
            return slot ? slot->buffer : buffer_t{};
        }

        uint32_t records_count(context_t context, records_t records)
        {
            graphics_context_t *state = _context_slot(context);
            records_slot_t *slot = state ? _records_slot(state, records) : nullptr;
            return slot ? slot->count : 0;
        }

        // The not yet uploaded tail of every records set, into the frame commands' copy pass: the
        // first upload after a submit cycles the buffer (the submitted frame may still read the old
        // backing), later ones in the same frame append - GPU order is command order.
        void _flush_records(graphics_context_t *state, commands_slot_t *commands)
        {
            for (uint32_t slot_index = 0; slot_index < state->records.capacity; slot_index++)
            {
                records_slot_t *records = &state->records.items[slot_index];
                if (!records->data || records->uploaded == records->count)
                {
                    continue;
                }
                buffer_slot_t *buffer = _buffer_slot(state, records->buffer);
                uint32_t offset = records->uploaded * records->stride;
                uint32_t size = (records->count - records->uploaded) * records->stride;
                if (!_upload_buffer(state, commands, buffer->buffer, offset, records->data + offset, size, records->cycle && records->uploaded == 0))
                {
                    return; // error() says
                }
                records->uploaded = records->count;
                records->cycle = false;
            }
        }
    } // namespace graphics
} // namespace pyco
