// memory.cpp - the default allocator, arenas, the per-thread temporary, and the tracking allocator.

#include "internal.h"

namespace pyco
{
    // ============================================================================
    // allocators
    // ============================================================================

    static void *_default_allocate(void *user_data, size_t size, size_t alignment)
    {
        PYCO_UNUSED(user_data);
        if (size == 0)
        {
            size = 1;
        }
        if (alignment <= 16)
        {
            return malloc(size);
        }
        return aligned_alloc(alignment, align_up(size, alignment));
    }

    static void *_default_reallocate(void *user_data, void *pointer, size_t old_size, size_t new_size, size_t alignment)
    {
        if (alignment <= 16)
        {
            return realloc(pointer, new_size ? new_size : 1);
        }
        void *fresh = _default_allocate(user_data, new_size, alignment);
        if (fresh && pointer) // refused, null and the old block kept, as realloc's
        {
            memcpy(fresh, pointer, old_size < new_size ? old_size : new_size);
            ::free(pointer);
        }
        return fresh;
    }

    static void _default_free(void *user_data, void *pointer, size_t size)
    {
        PYCO_UNUSED(user_data);
        PYCO_UNUSED(size);
        ::free(pointer);
    }

    static allocator_t g_default_allocator = {_default_allocate, _default_reallocate, _default_free, nullptr};

    allocator_t *allocator_default()
    {
        return &g_default_allocator;
    }

    // ---- an allocator that notes a refusal ----

    static allocator_t *_noted_backing(noted_allocator_t *noted) { return noted->backing ? noted->backing : allocator_default(); }

    static void *_noted_allocate(void *user_data, size_t size, size_t alignment)
    {
        noted_allocator_t *noted = (noted_allocator_t *)user_data;
        void *pointer = allocate(_noted_backing(noted), size, alignment);
        noted->refused = noted->refused || !pointer;
        return pointer;
    }

    static void *_noted_reallocate(void *user_data, void *pointer, size_t old_size, size_t new_size, size_t alignment)
    {
        noted_allocator_t *noted = (noted_allocator_t *)user_data;
        void *fresh = reallocate(_noted_backing(noted), pointer, old_size, new_size, alignment);
        noted->refused = noted->refused || !fresh;
        return fresh;
    }

    static void _noted_free(void *user_data, void *pointer, size_t size) { free(_noted_backing((noted_allocator_t *)user_data), pointer, size); }

    allocator_t noted_allocator(noted_allocator_t *noted) { return {_noted_allocate, _noted_reallocate, _noted_free, noted}; }

    void *allocate_zeroed(allocator_t *allocator, size_t size, size_t alignment)
    {
        void *pointer = allocate(allocator, size, alignment);
        if (pointer)
        {
            memset(pointer, 0, size);
        }
        return pointer;
    }

    // ---- arena -------------------------------------------------------------------

    // **Every arena's rewind fills what it releases once a program asks** (`arena_fill_released`):
    // a rewind writes the bytes it releases, and a trim the whole block it frees, so a use after either reads this
    // and fails where it reads, not an old string that happened to stay - an arena that never gave a block back hid it.
    static constexpr uint8_t ARENA_FILL_REWOUND = 0xDD; // as the tracking allocator writes a freed block
    static atomic_int32_t g_arena_fill;                 // 1 once asked, before any thread pyco base makes; read by every rewind and trim, on any thread

    // **Under AddressSanitizer an arena tells it what it has handed out**: a block is one allocation of
    // its backing's, so without this every byte inside it would be addressable. So the room after `used`, a redzone
    // after each allocation, and what a rewind, a free, a shrink or a grow gave back are poisoned - a write past one
    // scratch allocation into the next, a use after any of those, is seen - and every block is unpoisoned before it goes
    // back to its backing, whose own writes (a tracking allocator's fill and canaries) would otherwise be reported. An
    // allocation starts on the sanitizer's 8-byte granule, so the poison is exact. Elsewhere none of it is compiled: no
    // redzone, no call.
    static constexpr size_t ARENA_REDZONE = _ARENA_REDZONE; // src/internal.h, where a case reads it too
#if defined(PYCO_ADDRESS_SANITIZED)
    static constexpr size_t ARENA_GRANULE = 8;
    static void _arena_poison(const void *at, size_t size) { ASAN_POISON_MEMORY_REGION(at, size); }
    static void _arena_unpoison(const void *at, size_t size) { ASAN_UNPOISON_MEMORY_REGION(at, size); }
#else
    static constexpr size_t ARENA_GRANULE = 1;
    static void _arena_poison(const void *at, size_t size)
    {
        PYCO_UNUSED(at);   // read under AddressSanitizer alone
        PYCO_UNUSED(size); // ...
    }
    static void _arena_unpoison(const void *at, size_t size)
    {
        PYCO_UNUSED(at);   // read under AddressSanitizer alone
        PYCO_UNUSED(size); // ...
    }
#endif

    // A block from the backing, or null where the backing refuses it (a trim makes block allocation happen
    // again, so a refusal is answered here, the arena left as it was).
    static arena_block_t *_arena_new_block(arena_t *arena, size_t minimum_size)
    {
        size_t size = arena->block_size > minimum_size ? arena->block_size : minimum_size;
        arena_block_t *block = (arena_block_t *)allocate(arena->backing, sizeof(arena_block_t) + size, DEFAULT_ALIGNMENT);
        if (!block)
        {
            return nullptr;
        }
        block->next = nullptr;
        block->size = size;
        block->used = 0;
        arena->total_allocated += size;
        _arena_poison(block + 1, size); // nothing handed out yet
        return block;
    }

    void arena_init(arena_t *arena, allocator_t *backing, size_t block_size)
    {
        *arena = {};
        arena->backing = backing ? backing : allocator_default();
        arena->block_size = block_size ? block_size : 64 * 1024;
    }

    void arena_free(arena_t *arena)
    {
        arena_block_t *block = arena->first;
        while (block)
        {
            arena_block_t *next = block->next;
            _arena_unpoison(block + 1, block->size); // the backing's again, whole
            free(arena->backing, block, sizeof(arena_block_t) + block->size);
            block = next;
        }
        allocator_t *backing = arena->backing;
        size_t block_size = arena->block_size;
        *arena = {};
        arena->backing = backing;
        arena->block_size = block_size;
    }

    // ---- what an arena keeps ----

    static void _arena_close_window(arena_t *arena)
    {
        arena->need_last_window = arena->need_this_window;
        arena->need_this_window = 0;
        arena->window_rewinds = 0;
    }

    // Blocks given back to the backing past what the last two windows needed, once a trim is due - the arena holds more
    // than ARENA_TRIM_FACTOR times that, and ARENA_TRIM_MINIMUM more - and then down to it: whole blocks, never resized
    // or moved, any block nothing was put in since the last rewind, the first block never - so an oversize block a
    // steady frame's large allocation takes every time is kept. One pass in chain order: which unwanted block goes
    // first cannot be seen in what a trim gives back, so no order is chosen.
    static void _arena_trim(arena_t *arena)
    {
        size_t keep = arena->need_this_window > arena->need_last_window ? arena->need_this_window : arena->need_last_window;
        if (!arena->first || arena->total_allocated <= (size_t)ARENA_TRIM_FACTOR * keep || arena->total_allocated - keep < ARENA_TRIM_MINIMUM)
        {
            return;
        }
        arena_block_t *before = arena->first;
        while (before->next)
        {
            arena_block_t *block = before->next;
            if (block->used != 0 || arena->total_allocated - block->size < keep)
            {
                before = block;
                continue;
            }
            before->next = block->next;
            if (arena->current == block)
            {
                arena->current = arena->first;
            }
            arena->total_allocated -= block->size;
            _arena_unpoison(block + 1, block->size); // the fill's and then the backing's, whole
            if (atomic_load(&g_arena_fill))
            {
                memset(block + 1, ARENA_FILL_REWOUND, block->size);
            }
            free(arena->backing, block, sizeof(arena_block_t) + block->size);
        }
    }

    void arena_reset(arena_t *arena)
    {
        size_t need = 0;
        for (arena_block_t *block = arena->first; block; block = block->next)
        {
            need += block->used ? block->size : 0;
        }
        arena->need_this_window = need > arena->need_this_window ? need : arena->need_this_window;
        arena->idle_closed = false;
        if (++arena->window_rewinds >= ARENA_TRIM_WINDOW)
        {
            _arena_close_window(arena);
        }
        _arena_trim(arena); // before the rewind: what this one touched is what it still wants
        for (arena_block_t *block = arena->first; block; block = block->next)
        {
            if (atomic_load(&g_arena_fill))
            {
                _arena_unpoison(block + 1, block->used); // its redzones and freed ranges filled too
                memset(block + 1, ARENA_FILL_REWOUND, block->used);
            }
            _arena_poison(block + 1, block->size); // released: a use after the rewind is seen
            block->used = 0;
        }
        arena->current = arena->first;
    }

    void *arena_allocate(arena_t *arena, size_t size, size_t alignment)
    {
        if (!arena->backing)
        {
            arena_init(arena, nullptr, 0);
        }
        if (alignment < ARENA_GRANULE)
        {
            alignment = ARENA_GRANULE; // 1 but under AddressSanitizer, whose shadow is 8-byte granular
        }

        for (;;)
        {
            arena_block_t *block = arena->current;
            if (block)
            {
                uint8_t *base = (uint8_t *)(block + 1);
                size_t start = align_up((size_t)(base + block->used), alignment) - (size_t)base;
                if (start + size + ARENA_REDZONE <= block->size)
                {
                    block->used = start + size + ARENA_REDZONE; // the redzone stays poisoned
                    _arena_unpoison(base + start, size);
                    return base + start;
                }
                if (block->next)
                {
                    arena->current = block->next;
                    continue;
                }
            }
            arena_block_t *fresh = _arena_new_block(arena, size + alignment + ARENA_REDZONE);
            if (!fresh)
            {
                return nullptr; // refused: the chain as it was, and the allocation null, as any refused one is
            }
            if (block)
            {
                block->next = fresh;
            }
            else
            {
                arena->first = fresh;
            }
            arena->current = fresh;
        }
    }

    static void *_arena_allocate_function(void *user_data, size_t size, size_t alignment)
    {
        return arena_allocate((arena_t *)user_data, size, alignment);
    }

    // The arena's last allocation cut to `new_size`, its tail given back to the arena: it is the last where it
    // ends at the current block's `used`, so moving `used` back is the whole of it, and the next allocation takes the
    // tail. Any other allocation's tail stays the arena's until the rewind, as every freed byte of an arena does. The
    // tail is filled as a rewind fills what it releases.
    static void _arena_shrink_last(arena_t *arena, uint8_t *pointer, size_t old_size, size_t new_size)
    {
        arena_block_t *block = arena->current;
        if (!block)
        {
            return;
        }
        uint8_t *base = (uint8_t *)(block + 1);
        if (pointer < base || pointer + old_size + ARENA_REDZONE != base + block->used)
        {
            _arena_poison(pointer + new_size, old_size - new_size); // not the last allocation: its tail stays the arena's until the rewind, unaddressable
            return;
        }
        if (atomic_load(&g_arena_fill))
        {
            memset(pointer + new_size, ARENA_FILL_REWOUND, old_size - new_size);
        }
        _arena_poison(pointer + new_size, old_size - new_size); // given back, and poisoned as the room not handed out is
        block->used = (size_t)(pointer - base) + new_size + ARENA_REDZONE;
    }

    static void *_arena_reallocate_function(void *user_data, void *pointer, size_t old_size, size_t new_size, size_t alignment)
    {
        // **A shrink is in place**: the same block, already aligned as asked, holds the smaller size - nothing
        // moved, nothing asked of the backing, nothing refused. A fresh copy would cost the new size again and give
        // nothing back.
        if (pointer && new_size <= old_size && ((uintptr_t)pointer & (alignment > 1 ? alignment - 1 : 0)) == 0)
        {
            _arena_shrink_last((arena_t *)user_data, (uint8_t *)pointer, old_size, new_size);
            return pointer;
        }
        void *fresh = arena_allocate((arena_t *)user_data, new_size, alignment);
        if (!fresh)
        {
            return nullptr; // refused: the old allocation as it was, as a refused reallocation leaves it
        }
        if (pointer && old_size)
        {
            memcpy(fresh, pointer, old_size < new_size ? old_size : new_size);
            _arena_poison(pointer, old_size); // moved: a pointer kept into the old range is seen
        }
        return fresh;
    }

    // Its bytes stay the arena's until the rewind; under AddressSanitizer they are unaddressable from the free on,
    // so a use after it is seen.
    static void _arena_free_function(void *user_data, void *pointer, size_t size)
    {
        PYCO_UNUSED(user_data);
        if (pointer && size)
        {
            _arena_poison(pointer, size);
        }
    }

    allocator_t arena_allocator(arena_t *arena)
    {
        return {_arena_allocate_function, _arena_reallocate_function, _arena_free_function, arena};
    }

    // ---- temporary -----------------------------------------------------------------
    // One arena per thread. The main thread's is rewound by application's iteration - or by a
    // host's own loop, through allocator_temporary_reset - a jobs worker's after every top-level
    // job, a thread_create() thread's never (it is freed when the thread returns). A thread pyco
    // base did not create has none.

    static thread_temporary_t g_main_temporary;
    static thread_local thread_temporary_t *g_thread_temporary;

    void _temporary_attach(thread_temporary_t *temporary, allocator_t *backing, size_t block_size)
    {
        arena_init(&temporary->arena, backing, block_size);
        temporary->allocator = arena_allocator(&temporary->arena);
        g_thread_temporary = temporary;
    }

    void _temporary_detach(thread_temporary_t *temporary)
    {
        if (g_thread_temporary == temporary)
        {
            g_thread_temporary = nullptr;
        }
        arena_free(&temporary->arena);
        *temporary = {};
    }

    allocator_t *allocator_temporary()
    {
        if (!g_thread_temporary)
        {
            if (!is_main_thread())
            {
                PYCO_ASSERT(!"allocator_temporary() on a thread pyco base did not create: use your own arena_t");
                return allocator_default();
            }
            if (!g_main_temporary.allocator.allocate)
            {
                _temporary_attach(&g_main_temporary, allocator_default(), TEMPORARY_ARENA_BLOCK_SIZE);
            }
            g_thread_temporary = &g_main_temporary;
        }
        return &g_thread_temporary->allocator;
    }

    void allocator_temporary_reset()
    {
        if (!g_thread_temporary)
        {
            return;
        }
        arena_reset(&g_thread_temporary->arena); // which fills what it releases, under arena_fill_released
    }

    // Only code turns it on (so that it is no attack vector): pyco base reads no environment
    // variable, argument, file or setting for it, it is asked once before any thread pyco base makes - a later call is the
    // caller's mistake, refused and said - and it writes a fixed byte inside bounds an arena has already released.
    bool arena_fill_released()
    {
        if (_thread_made())
        {
            set_error("arena_fill_released: refused, a thread pyco base made has already started - ask it first in main, before any thread");
            return false;
        }
        atomic_store(&g_arena_fill, 1);
        return true;
    }

    void _arena_fill_set(bool fill)
    {
        atomic_store(&g_arena_fill, fill ? 1 : 0);
    }

    // A thread's idle edge: application's wait with nothing owed, a jobs worker about to sleep on an empty
    // queue. A thread that waits does not rewind, so the window would stay open over the idle; this closes it, once - the
    // wait comes round in slices, and a second close in the same idle would empty both windows and trim a steady
    // loop's need - and asks the trim.
    void _temporary_idle()
    {
        if (!g_thread_temporary || g_thread_temporary->arena.idle_closed)
        {
            return;
        }
        _arena_close_window(&g_thread_temporary->arena);
        g_thread_temporary->arena.idle_closed = true;
        _arena_trim(&g_thread_temporary->arena);
    }

    const arena_t *_temporary_arena()
    {
        return g_thread_temporary ? &g_thread_temporary->arena : nullptr;
    }

    size_t _temporary_used()
    {
        size_t used = 0;
        for (arena_block_t *block = g_thread_temporary ? g_thread_temporary->arena.first : nullptr; block; block = block->next)
        {
            used += block->used;
        }
        return used;
    }

    // ============================================================================
    // threads
    // ============================================================================

    // ============================================================================
    // tracking allocator
    // ============================================================================

    // The caller is recorded as a stack, not as one return address. A single
    // __builtin_return_address(0) taken here names this function's caller, which is always
    // pyco base's `allocate` wrapper and never the code that wanted the memory - so every block
    // in a Debug report came back with the identical address. Walking up a fixed number of
    // frames instead only moves the problem: the wrapper is inlined away under optimisation
    // and kept at -O0, so the interesting frame is at a different depth in each build. A
    // captured chain is right in both, and the frames pyco base contributes are dropped at the
    // point where we know how many there are.
#if defined(_MSC_VER)
#include <intrin.h>
#include <windows.h>
#define TRACKING_HAVE_BACKTRACE 1
#elif defined(__APPLE__) || defined(__linux__)
#include <execinfo.h>
#define TRACKING_HAVE_BACKTRACE 1
#else
#define TRACKING_HAVE_BACKTRACE 0
#endif

    // Frames inside the allocator layer itself, dropped so the report starts at the caller.
    // Exactly two, and both are guaranteed to be on the stack rather than assumed to be:
    // _tracking_capture is pinned with noinline below, and its only caller is the allocator
    // callback, which is reached through allocator_t's function pointer and so is never
    // inlined into anything. `allocate` above them may or may not be a frame depending on the
    // optimisation level - it is left in, because a count that depends on the build is the
    // trap this whole change exists to remove. Read down to the first frame outside pyco base.
    static constexpr uint32_t TRACKING_SKIP_FRAMES = 2;

#if defined(_MSC_VER)
#define TRACKING_NOINLINE __declspec(noinline)
#else
#define TRACKING_NOINLINE __attribute__((noinline))
#endif

    TRACKING_NOINLINE static uint32_t _tracking_capture(void **frames, uint32_t maximum)
    {
#if TRACKING_HAVE_BACKTRACE
        void *raw[TRACKING_BACKTRACE_FRAMES + TRACKING_SKIP_FRAMES];
        uint32_t total = 0;
#if defined(_MSC_VER)
        total = (uint32_t)CaptureStackBackTrace(0, (ULONG)PYCO_COUNT_OF(raw), raw, nullptr);
#else
        int captured = backtrace(raw, (int)PYCO_COUNT_OF(raw));
        total = captured > 0 ? (uint32_t)captured : 0;
#endif
        if (total <= TRACKING_SKIP_FRAMES)
        {
            return 0;
        }
        uint32_t kept = total - TRACKING_SKIP_FRAMES;
        if (kept > maximum)
        {
            kept = maximum;
        }
        memcpy(frames, raw + TRACKING_SKIP_FRAMES, (size_t)kept * sizeof(void *));
        return kept;
#else
        PYCO_UNUSED(frames);
        PYCO_UNUSED(maximum);
        return 0;
#endif
    }

    // One "  at <symbol>" line per frame, into the log. Symbol text comes from the platform
    // and is freed with the platform's free, not an allocator_t.
    static void _tracking_log_frames(log_level_t level, const void *const *frames, uint32_t frame_count)
    {
        if (!frame_count)
        {
            return;
        }
#if TRACKING_HAVE_BACKTRACE && !defined(_MSC_VER)
        char **symbols = backtrace_symbols((void *const *)frames, (int)frame_count);
        if (symbols)
        {
            for (uint32_t frame_index = 0; frame_index < frame_count; frame_index++)
            {
                log(level, "tracking:      at %s", symbols[frame_index]);
            }
            ::free(symbols);
            return;
        }
#endif
        for (uint32_t frame_index = 0; frame_index < frame_count; frame_index++)
        {
            log(level, "tracking:      at %p", frames[frame_index]);
        }
    }

    static constexpr size_t TRACKING_CANARY_SIZE = 8;
    static constexpr uint8_t TRACKING_CANARY_BYTE = 0xAB;
    static constexpr uint8_t TRACKING_FILL_ALLOCATED = 0xCD;
    static constexpr uint8_t TRACKING_FILL_FREED = 0xDD;

    static void _tracking_lock(tracking_allocator_t *tracking)
    {
        if (tracking->mutex)
        {
            SDL_LockMutex((SDL_Mutex *)tracking->mutex);
        }
    }

    static void _tracking_unlock(tracking_allocator_t *tracking)
    {
        if (tracking->mutex)
        {
            SDL_UnlockMutex((SDL_Mutex *)tracking->mutex);
        }
    }

    bool tracking_init(tracking_allocator_t *tracking, const tracking_description_t &description)
    {
        *tracking = {};
        tracking->backing = description.backing ? description.backing : allocator_default();
        tracking->records = !description.no_records;
        tracking->backtrace = !description.no_backtrace;
        tracking->scribble = tracking->records && !description.no_scribble;
        if (!description.no_lock)
        {
            tracking->mutex = SDL_CreateMutex();
        }
        if (tracking->records)
        {
            map_init(&tracking->table, tracking->backing, TRACKING_TABLE_INITIAL_CAPACITY);
        }
        tracking->active = true;
        return true;
    }

    static bool _tracking_canaries_ok(const tracking_record_t *record)
    {
        const uint8_t *before = (const uint8_t *)record->pointer - TRACKING_CANARY_SIZE;
        const uint8_t *after = (const uint8_t *)record->pointer + record->size;
        for (size_t byte_index = 0; byte_index < TRACKING_CANARY_SIZE; byte_index++)
        {
            if (before[byte_index] != TRACKING_CANARY_BYTE || after[byte_index] != TRACKING_CANARY_BYTE)
            {
                return false;
            }
        }
        return true;
    }

    static void _tracking_account_allocate(tracking_allocator_t *tracking, size_t size)
    {
        tracking_stats_t *stats = &tracking->stats;
        stats->live_count++;
        stats->live_bytes += size;
        stats->total_count++;
        stats->total_bytes += size;
        stats->frame_count++;
        stats->frame_bytes += size;
        if (stats->live_bytes > stats->peak_bytes)
        {
            stats->peak_bytes = stats->live_bytes;
        }
        if (stats->live_count > stats->peak_count)
        {
            stats->peak_count = stats->live_count;
        }
    }

    static void _tracking_account_free(tracking_allocator_t *tracking, size_t size)
    {
        tracking_stats_t *stats = &tracking->stats;
        if (stats->live_count)
        {
            stats->live_count--;
        }
        stats->live_bytes = size <= stats->live_bytes ? stats->live_bytes - size : 0;
        stats->frame_frees++;
    }

    static void *_tracking_allocate_locked(tracking_allocator_t *tracking, size_t size, size_t alignment, const void *const *frames, uint32_t frame_count)
    {
        if (alignment < 1)
        {
            alignment = 1;
        }
        if (!tracking->records)
        {
            void *pointer = allocate(tracking->backing, size, alignment);
            if (pointer)
            {
                _tracking_account_allocate(tracking, size);
            }
            return pointer;
        }
        tracking_record_t record = {};
        record.size = size;
        record.alignment = alignment;
        record.scope = tracking->scope;
        record.frame_count = frame_count;
        if (frame_count)
        {
            memcpy(record.frames, frames, (size_t)frame_count * sizeof(void *));
        }
        record.sequence = ++tracking->sequence;
        if (tracking->scribble)
        {
            size_t front = alignment > TRACKING_CANARY_SIZE ? alignment : TRACKING_CANARY_SIZE;
            record.raw_size = size + front + TRACKING_CANARY_SIZE + alignment;
            record.raw = allocate(tracking->backing, record.raw_size, alignment);
            if (!record.raw)
            {
                return nullptr;
            }
            uint8_t *user_data = (uint8_t *)align_up((size_t)record.raw + TRACKING_CANARY_SIZE, alignment);
            record.pointer = user_data;
            memset(user_data - TRACKING_CANARY_SIZE, TRACKING_CANARY_BYTE, TRACKING_CANARY_SIZE);
            memset(user_data, TRACKING_FILL_ALLOCATED, size);
            memset(user_data + size, TRACKING_CANARY_BYTE, TRACKING_CANARY_SIZE);
        }
        else
        {
            record.raw_size = size;
            record.raw = allocate(tracking->backing, size, alignment);
            if (!record.raw)
            {
                return nullptr;
            }
            record.pointer = record.raw;
        }
        if (!map_set(&tracking->table, (uint64_t)(uintptr_t)record.pointer, record))
        {
            // A block it could not record would read as a stranger's at its free: the allocation is refused whole
            // instead.
            free(tracking->backing, record.raw, record.raw_size);
            return nullptr;
        }
        _tracking_account_allocate(tracking, size);
        return record.pointer;
    }

    static void _tracking_free_locked(tracking_allocator_t *tracking, void *pointer, size_t size)
    {
        if (!pointer)
        {
            return;
        }
        if (!tracking->records)
        {
            free(tracking->backing, pointer, size);
            _tracking_account_free(tracking, size);
            return;
        }
        tracking_record_t *record = map_get(&tracking->table, (uint64_t)(uintptr_t)pointer);
        if (!record)
        {
            tracking->stats.unknown_frees++; // a stranger's block, or one freed twice: never passed on, and counted for the runner
            log_error("tracking: free of unknown block %p (scope '%s')", pointer, tracking->scope ? tracking->scope : "");
            return;
        }
        tracking_record_t copy = *record;
        map_remove(&tracking->table, (uint64_t)(uintptr_t)pointer);
        if (tracking->scribble)
        {
            if (!_tracking_canaries_ok(&copy))
            {
                tracking->stats.canary_failures++;
                log_error("tracking: canary damaged around %p (%zu bytes, scope '%s')", copy.pointer, copy.size, copy.scope ? copy.scope : "");
                _tracking_log_frames(log_level_t::error, copy.frames, copy.frame_count);
            }
            memset(copy.pointer, TRACKING_FILL_FREED, copy.size);
        }
        free(tracking->backing, copy.raw, copy.raw_size);
        _tracking_account_free(tracking, copy.size);
    }

    static void *_tracking_allocate_function(void *user_data, size_t size, size_t alignment)
    {
        tracking_allocator_t *tracking = (tracking_allocator_t *)user_data;
        void *frames[TRACKING_BACKTRACE_FRAMES];
        uint32_t frame_count = tracking->backtrace ? _tracking_capture(frames, TRACKING_BACKTRACE_FRAMES) : 0;
        _tracking_lock(tracking);
        void *pointer = _tracking_allocate_locked(tracking, size, alignment, frames, frame_count);
        _tracking_unlock(tracking);
        return pointer;
    }

    static void *_tracking_reallocate_function(void *user_data, void *pointer, size_t old_size, size_t new_size, size_t alignment)
    {
        tracking_allocator_t *tracking = (tracking_allocator_t *)user_data;
        void *frames[TRACKING_BACKTRACE_FRAMES];
        uint32_t frame_count = tracking->backtrace ? _tracking_capture(frames, TRACKING_BACKTRACE_FRAMES) : 0;
        _tracking_lock(tracking);
        void *fresh = nullptr;
        if (!tracking->records)
        {
            fresh = reallocate(tracking->backing, pointer, old_size, new_size, alignment);
            if (fresh)
            {
                if (pointer)
                {
                    _tracking_account_free(tracking, old_size);
                }
                _tracking_account_allocate(tracking, new_size);
            }
        }
        else
        {
            fresh = _tracking_allocate_locked(tracking, new_size, alignment, frames, frame_count);
            if (fresh && pointer)
            {
                tracking_record_t *record = map_get(&tracking->table, (uint64_t)(uintptr_t)pointer);
                size_t copy_size = record ? record->size : old_size;
                if (copy_size > new_size)
                {
                    copy_size = new_size;
                }
                memcpy(fresh, pointer, copy_size);
                _tracking_free_locked(tracking, pointer, old_size);
            }
        }
        _tracking_unlock(tracking);
        return fresh;
    }

    static void _tracking_free_function(void *user_data, void *pointer, size_t size)
    {
        tracking_allocator_t *tracking = (tracking_allocator_t *)user_data;
        _tracking_lock(tracking);
        _tracking_free_locked(tracking, pointer, size);
        _tracking_unlock(tracking);
    }

    allocator_t tracking_allocator(tracking_allocator_t *tracking)
    {
        return {_tracking_allocate_function, _tracking_reallocate_function, _tracking_free_function, tracking};
    }

    tracking_stats_t tracking_stats(const tracking_allocator_t *tracking)
    {
        return tracking->stats;
    }

    void tracking_next_frame(tracking_allocator_t *tracking)
    {
        _tracking_lock(tracking);
        tracking->stats.frame_count = 0;
        tracking->stats.frame_bytes = 0;
        tracking->stats.frame_frees = 0;
        _tracking_unlock(tracking);
    }

    void tracking_set_scope(tracking_allocator_t *tracking, const char *scope)
    {
        tracking->scope = scope;
    }

    bool tracking_check(tracking_allocator_t *tracking)
    {
        if (!tracking->scribble)
        {
            return true;
        }
        bool ok = true;
        _tracking_lock(tracking);
        for (uint32_t slot = 0; map_next(&tracking->table, &slot); slot++)
        {
            const tracking_record_t *record = &tracking->table.values[slot];
            if (!_tracking_canaries_ok(record))
            {
                ok = false;
                tracking->stats.canary_failures++;
                log_error("tracking: canary damaged around %p (%zu bytes, scope '%s')", record->pointer, record->size, record->scope ? record->scope : "");
                _tracking_log_frames(log_level_t::error, record->frames, record->frame_count);
            }
        }
        _tracking_unlock(tracking);
        return ok;
    }

    static int _tracking_record_compare(const void *first, const void *second)
    {
        const tracking_record_t *a = (const tracking_record_t *)first;
        const tracking_record_t *b = (const tracking_record_t *)second;
        if (a->size != b->size)
        {
            return a->size > b->size ? -1 : 1;
        }
        return a->sequence < b->sequence ? -1 : (a->sequence > b->sequence ? 1 : 0);
    }

    void tracking_report(const tracking_allocator_t *tracking, log_level_t level, uint32_t maximum_entries)
    {
        const tracking_stats_t *stats = &tracking->stats;
        log(level, "tracking: %llu live block(s), %llu bytes; peak %llu block(s) / %llu bytes; %llu allocation(s) total; %llu canary failure(s)",
            (unsigned long long)stats->live_count, (unsigned long long)stats->live_bytes, (unsigned long long)stats->peak_count, (unsigned long long)stats->peak_bytes, (unsigned long long)stats->total_count, (unsigned long long)stats->canary_failures);
        if (!tracking->records || tracking->table.length == 0 || maximum_entries == 0)
        {
            return;
        }
        tracking_allocator_t *mutable_tracking = (tracking_allocator_t *)tracking;
        _tracking_lock(mutable_tracking);
        uint32_t count = tracking->table.length;
        tracking_record_t *sorted = allocate_array<tracking_record_t>(tracking->backing, count);
        if (!sorted)
        {
            _tracking_unlock(mutable_tracking);
            log(level, "tracking:   %u live block(s), not listed: the room to sort them was refused", count);
            return;
        }
        uint32_t sorted_count = 0;
        for (uint32_t slot = 0; map_next(&tracking->table, &slot) && sorted_count < count; slot++)
        {
            sorted[sorted_count++] = tracking->table.values[slot];
        }
        _tracking_unlock(mutable_tracking);
        qsort(sorted, sorted_count, sizeof(tracking_record_t), _tracking_record_compare);
        uint32_t shown = sorted_count < maximum_entries ? sorted_count : maximum_entries;
        for (uint32_t entry_index = 0; entry_index < shown; entry_index++)
        {
            const tracking_record_t *record = &sorted[entry_index];
            log(level, "tracking:   #%llu %zu bytes at %p, scope '%s'", (unsigned long long)record->sequence, record->size, record->pointer, record->scope ? record->scope : "");
            _tracking_log_frames(level, record->frames, record->frame_count);
        }
        if (shown < sorted_count)
        {
            log(level, "tracking:   ... %u more", sorted_count - shown);
        }
        free(tracking->backing, sorted, (size_t)count * sizeof(tracking_record_t));
    }

    void tracking_free(tracking_allocator_t *tracking)
    {
        if (!tracking->active)
        {
            return;
        }
        if (tracking->stats.live_count)
        {
            log_warn("tracking: %llu block(s) leaked", (unsigned long long)tracking->stats.live_count);
            tracking_report(tracking, log_level_t::warn);
        }
        if (tracking->records)
        {
            map_free(&tracking->table);
        }
        if (tracking->mutex)
        {
            SDL_DestroyMutex((SDL_Mutex *)tracking->mutex);
        }
        *tracking = {};
    }

    // ============================================================================
    // strings & hashing
    // ============================================================================

} // namespace pyco
