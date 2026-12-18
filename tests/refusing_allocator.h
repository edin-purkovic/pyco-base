#pragma once
// tests/refusing_allocator.h - an allocator that refuses when it is told to, and counts what it handed out.
// The library's rule is that an allocation can be refused and a refusal is answered, never a crash; this is how a case
// asks that of an operation:
//
//   refusing_allocator_t refusing = {};
//   allocator_t allocator = refusing_allocator(&refusing);
//   for (uint64_t call = 1;; call++) // the N-sweep: each call the operation makes refused in turn, until it succeeds
//   {
//       refusing.refuse_call = refusing.calls + call;
//       if (operation(&allocator)) { break; }
//       // ... the answer said so, the state is as it was and usable, refusing.bytes is back where it was
//   }
//
// Five ways to refuse, any of them at once:
// - `refuse_call`: the one call (allocate or reallocate, counted from 1 since the allocator began) refused, and none
//   other - so a sweep reaches every allocation an operation makes, the last one too;
// - `refuse_from`: that call and every one after it - so a sweep asks that every path ends said with nothing given
//   after its first refusal;
// - `refusing`: every call while it is set;
// - `byte_cap`: any one request past that many bytes (a size asked of the whole, refused before it is had);
// - `byte_total`: any request that would take the bytes outstanding past that many - the standing cap a case puts under
//   work whose total a file's bytes choose.
// What it hands out it counts: `blocks` and `bytes` outstanding - an operation that failed whole leaves them as they
// were - and the calls granted and the frees, for a case that asks how often a backing was used.
//
// **Safe on any thread**: every count and every refusal's decision is made under `lock`, a word an
// atomic exchange takes (zero is free, so `= {}` is ready), so a jobs pool's workers and a watcher's queue share one
// refusing allocator, and `refuse_call` refuses exactly one call however many threads ask. The fields stay plain: a case
// sets them before the threads it sweeps begin and reads them after those threads are joined - a walk's close, a
// watcher's destroy - the join ordering the reads, as it orders any other result a case reads. One that must stop
// refusing while they run asks `refusing_allocator_stop`.
//
// Shared by every runner that asks an operation's refusal: one allocator, not a copy each.

#include "pyco_base.h"

struct refusing_allocator_t
{
    pyco::atomic_int64_t lock;  // held while a count or a refusal is made: 0 free, 1 held
    pyco::allocator_t *backing; // what it passes the rest to; null = the default
    uint64_t refuse_call;       // the call refused, 1-based in `calls`; 0 = none
    uint64_t refuse_from;       // that call and every one after it refused, 1-based in `calls`; 0 = none
    bool refusing;              // every call refused while set
    uint64_t byte_cap;          // any one request past this refused; 0 = none
    uint64_t byte_total;        // any request taking `bytes` past this refused; 0 = none
    uint64_t calls;             // allocate and reallocate calls asked
    uint64_t refused;           // ... of which refused
    uint64_t allocations;       // allocate calls granted
    uint64_t reallocations;     // reallocate calls granted
    uint64_t frees;             // blocks freed
    int64_t blocks;             // outstanding: allocated (and reallocated from null) less freed
    int64_t bytes;              // outstanding bytes, by the sizes the caller gave
};

static inline void _refusing_lock(refusing_allocator_t *refusing)
{
    while (!pyco::atomic_compare_exchange(&refusing->lock, 0, 1))
    {
    }
}

static inline void _refusing_unlock(refusing_allocator_t *refusing) { pyco::atomic_store(&refusing->lock, 0); }

// `growth`: what the request adds to the bytes outstanding - its size, or a reallocation's new size less its old.
static inline bool _refusing_refuses(refusing_allocator_t *refusing, size_t size, int64_t growth)
{
    _refusing_lock(refusing);
    refusing->calls++;
    bool refuse = refusing->refusing || (refusing->refuse_call && refusing->calls == refusing->refuse_call) || (refusing->refuse_from && refusing->calls >= refusing->refuse_from) ||
                  (refusing->byte_cap && size > refusing->byte_cap) || (refusing->byte_total && growth > 0 && refusing->bytes + growth > (int64_t)refusing->byte_total);
    refusing->refused += refuse ? 1 : 0;
    _refusing_unlock(refusing);
    return refuse;
}

static inline pyco::allocator_t *_refusing_backing(refusing_allocator_t *refusing) { return refusing->backing ? refusing->backing : pyco::allocator_default(); }

static inline void *_refusing_allocate(void *user_data, size_t size, size_t alignment)
{
    refusing_allocator_t *refusing = (refusing_allocator_t *)user_data;
    if (_refusing_refuses(refusing, size, (int64_t)size))
    {
        return nullptr;
    }
    void *pointer = pyco::allocate(_refusing_backing(refusing), size, alignment);
    if (pointer)
    {
        _refusing_lock(refusing);
        refusing->allocations++;
        refusing->blocks++;
        refusing->bytes += (int64_t)size;
        _refusing_unlock(refusing);
    }
    return pointer;
}

static inline void *_refusing_reallocate(void *user_data, void *pointer, size_t old_size, size_t new_size, size_t alignment)
{
    refusing_allocator_t *refusing = (refusing_allocator_t *)user_data;
    if (_refusing_refuses(refusing, new_size, (int64_t)new_size - (int64_t)(pointer ? old_size : 0)))
    {
        return nullptr; // the old block as it was: a refused reallocate keeps it
    }
    void *fresh = pyco::reallocate(_refusing_backing(refusing), pointer, old_size, new_size, alignment);
    if (fresh)
    {
        _refusing_lock(refusing);
        refusing->reallocations++;
        refusing->blocks += pointer ? 0 : 1;
        refusing->bytes += (int64_t)new_size - (int64_t)(pointer ? old_size : 0);
        _refusing_unlock(refusing);
    }
    return fresh;
}

static inline void _refusing_free(void *user_data, void *pointer, size_t size)
{
    refusing_allocator_t *refusing = (refusing_allocator_t *)user_data;
    if (!pointer)
    {
        return;
    }
    _refusing_lock(refusing);
    refusing->frees++;
    refusing->blocks--;
    refusing->bytes -= (int64_t)size;
    _refusing_unlock(refusing);
    pyco::free(_refusing_backing(refusing), pointer, size);
}

static inline pyco::allocator_t refusing_allocator(refusing_allocator_t *refusing) { return {_refusing_allocate, _refusing_reallocate, _refusing_free, refusing}; }

// Refusing stopped while other threads may still count (a watcher's queue) - under the lock, so the
// call it named is refused or not, never half seen - and the calls counted so far answered.
static inline uint64_t refusing_allocator_stop(refusing_allocator_t *refusing)
{
    _refusing_lock(refusing);
    refusing->refuse_call = 0;
    refusing->refusing = false;
    uint64_t calls = refusing->calls;
    _refusing_unlock(refusing);
    return calls;
}

// **Each request's size, in order**: a refusing allocator that keeps the size of every call it is asked,
// so a case finds one room by its place - one unrefused run gives the sequence, the room is the request of its known size
// at its known place - and refuses that call alone (`refusing.refuse_call`), where a sweep of a whole frame would reach
// rooms another step is about. The sizes are the case's array; past its capacity they are counted, not kept. Named apart
// from any suite's own: an app's tests include this header (one has a `_sized_refusals_t` of its own).
struct refusing_sizes_t
{
    refusing_allocator_t refusing; // the counts and the refusals, as ever: call n is `sizes[n - 1]`
    size_t *sizes;                 // each call's size, in order; null keeps none
    uint32_t capacity;
    uint64_t count; // calls asked
};

static inline void _refusing_sizes_note(refusing_sizes_t *sized, size_t size)
{
    _refusing_lock(&sized->refusing);
    if (sized->sizes && sized->count < sized->capacity)
    {
        sized->sizes[sized->count] = size;
    }
    sized->count++;
    _refusing_unlock(&sized->refusing);
}

static inline void *_refusing_sizes_allocate(void *user_data, size_t size, size_t alignment)
{
    refusing_sizes_t *sized = (refusing_sizes_t *)user_data;
    _refusing_sizes_note(sized, size);
    return _refusing_allocate(&sized->refusing, size, alignment);
}

static inline void *_refusing_sizes_reallocate(void *user_data, void *pointer, size_t old_size, size_t new_size, size_t alignment)
{
    refusing_sizes_t *sized = (refusing_sizes_t *)user_data;
    _refusing_sizes_note(sized, new_size);
    return _refusing_reallocate(&sized->refusing, pointer, old_size, new_size, alignment);
}

static inline void _refusing_sizes_free(void *user_data, void *pointer, size_t size) { _refusing_free(&((refusing_sizes_t *)user_data)->refusing, pointer, size); }

static inline pyco::allocator_t refusing_sizes_allocator(refusing_sizes_t *sized) { return {_refusing_sizes_allocate, _refusing_sizes_reallocate, _refusing_sizes_free, sized}; }

// The call number (from 1, as `refuse_call` counts) of the `nth` request whose size is in [low, high] - an exact size, or
// one an arena's block puts its header and alignment around - and 0 when there is none among the kept sizes.
static inline uint64_t refusing_sizes_find(const refusing_sizes_t &sized, size_t low, size_t high, uint32_t nth = 1)
{
    uint64_t kept = sized.count < sized.capacity ? sized.count : sized.capacity;
    for (uint64_t call = 0; sized.sizes && call < kept; call++)
    {
        if (sized.sizes[call] >= low && sized.sizes[call] <= high && --nth == 0)
        {
            return call + 1;
        }
    }
    return 0;
}
