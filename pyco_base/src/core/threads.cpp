// threads.cpp - thread identity and exit, threads and the sync primitives, the atomics, the clock.

#include "internal.h"

namespace pyco
{
    // ---- thread identity ------------------------------------------------------------
    // Not SDL's id. SDL_GetCurrentThreadID() is pthread_self(), and every pthread
    // implementation that pools thread control blocks - macOS, glibc, musl - hands the same
    // value to a thread created after an earlier one was joined. Anything keyed on it (the
    // graphics staging rings, the "submitted on the thread that recorded it" check) then lets
    // a fresh thread silently inherit a dead thread's slot, and an identity check written to
    // catch exactly that cannot fire, because the two ids compare equal.
    //
    // So identity is pyco base's own: a token from a counter, handed out on first use, stable
    // for the thread's lifetime, never recycled while the process lives. Never 0 - callers
    // rely on zero-init meaning "unset" / "free".

    static atomic_int64_t g_thread_counter;
    static thread_local uint64_t g_thread_token;

    uint64_t thread_id()
    {
        if (!g_thread_token)
        {
            g_thread_token = (uint64_t)atomic_add(&g_thread_counter, 1) + 1; // fetch-add: 1, 2, 3, ...
        }
        return g_thread_token;
    }

    static atomic_int64_t g_main_thread;

    void _set_main_thread()
    {
        atomic_store(&g_main_thread, (int64_t)thread_id());
    }

    bool is_main_thread()
    {
        uint64_t self = thread_id();
        int64_t main_thread = atomic_load(&g_main_thread);
        if (!main_thread)
        {
            // No application::init in this process: the first thread to ask claims the role.
            // Claimed once, by compare-exchange, so two threads asking at once cannot both win
            // and a later _set_main_thread() still overrides the guess.
            atomic_compare_exchange(&g_main_thread, 0, (int64_t)self);
            main_thread = atomic_load(&g_main_thread);
        }
        return (uint64_t)main_thread == self;
    }

    // ---- thread exit ----------------------------------------------------------------
    // A per-thread callback list on SDL's TLS destructor, which SDL runs at the end of every
    // thread it created (SDL_thread.c: SDL_CleanupTLS after the thread function returns), so
    // it covers thread_create() threads and jobs workers alike. A thread_local with a
    // destructor would be the obvious C++ answer and is not available here - no destructors.

    struct _thread_exit_t
    {
        void (*callback)(void *user_data);
        void *user_data;
        _thread_exit_t *next;
    };

    static SDL_TLSID g_thread_exit_tls;

    static void SDLCALL _thread_exit_run(void *value)
    {
        _thread_exit_t *entry = (_thread_exit_t *)value;
        while (entry)
        {
            _thread_exit_t *next = entry->next;
            entry->callback(entry->user_data);
            free(allocator_default(), entry, sizeof(*entry));
            entry = next;
        }
    }

    void _on_thread_exit(void (*callback)(void *user_data), void *user_data)
    {
        if (!callback)
        {
            return;
        }
        _thread_exit_t *entry = allocate_struct<_thread_exit_t>(allocator_default());
        if (!entry)
        {
            set_error("_on_thread_exit: the record was refused, so the callback will not run at this thread's exit");
            return;
        }
        entry->callback = callback;
        entry->user_data = user_data;
        entry->next = (_thread_exit_t *)SDL_GetTLS(&g_thread_exit_tls); // most recent runs first
        if (!SDL_SetTLS(&g_thread_exit_tls, entry, _thread_exit_run))
        {
            set_error("_on_thread_exit: SDL_SetTLS failed: %s", SDL_GetError());
            free(allocator_default(), entry, sizeof(*entry));
        }
    }

    static atomic_int64_t g_now_start;

    float64_t now()
    {
        uint64_t ticks = SDL_GetPerformanceCounter();
        int64_t start = atomic_load(&g_now_start);
        if (!start)
        {
            atomic_compare_exchange(&g_now_start, 0, (int64_t)ticks); // one epoch, whoever asks first
            start = atomic_load(&g_now_start);
        }
        return (float64_t)(ticks - (uint64_t)start) / (float64_t)SDL_GetPerformanceFrequency();
    }

    uint32_t processor_count()
    {
        int count = SDL_GetNumLogicalCPUCores();
        return count > 0 ? (uint32_t)count : 1;
    }

    void thread_sleep(uint32_t milliseconds)
    {
        SDL_Delay(milliseconds);
    }

    void thread_yield()
    {
#if defined(_WIN32)
        SDL_Delay(0);
#else
        sched_yield();
#endif
    }

    void thread_pause()
    {
        SDL_CPUPauseInstruction();
    }

    // **Every thread pyco base makes starts here**: thread_create() and the jobs workers, so "a thread was
    // made" is known in one place - arena_fill_released() is refused past it. Never cleared. Each is given
    // THREAD_STACK_BYTES, the stack the depths a file drives are bounded against, never the platform's
    // default: SDL_CreateThread passes none.
    static atomic_int32_t g_thread_made;

    SDL_Thread *_thread_start(SDL_ThreadFunction function, const char *name, void *user_data)
    {
        atomic_store(&g_thread_made, 1);
        SDL_PropertiesID properties = SDL_CreateProperties();
        if (!properties)
        {
            return nullptr;
        }
        SDL_SetPointerProperty(properties, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, (void *)function);
        SDL_SetStringProperty(properties, SDL_PROP_THREAD_CREATE_NAME_STRING, name);
        SDL_SetPointerProperty(properties, SDL_PROP_THREAD_CREATE_USERDATA_POINTER, user_data);
        SDL_SetNumberProperty(properties, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, (Sint64)THREAD_STACK_BYTES);
        SDL_Thread *thread = SDL_CreateThreadWithProperties(properties);
        SDL_DestroyProperties(properties);
        return thread;
    }

    bool _thread_made()
    {
        return atomic_load(&g_thread_made) != 0;
    }

    struct _thread_start_t
    {
        thread_function_t function;
        void *user_data;
        thread_temporary_t temporary;
    };

    static int SDLCALL _thread_main(void *user_data)
    {
        _thread_start_t *start = (_thread_start_t *)user_data;
        _temporary_attach(&start->temporary, allocator_default(), TEMPORARY_ARENA_BLOCK_SIZE);
        int32_t result = start->function(start->user_data);
        _temporary_detach(&start->temporary);
        free(allocator_default(), start, sizeof(*start));
        return (int)result;
    }

    thread_t thread_create(thread_function_t function, void *user_data, const char *name)
    {
        if (!function)
        {
            set_error("thread_create: no function");
            return {};
        }
        _thread_start_t *start = allocate_struct<_thread_start_t>(allocator_default());
        if (!start)
        {
            set_error("thread_create(%s): the thread's record was refused", name ? name : "pyco base");
            return {};
        }
        start->function = function;
        start->user_data = user_data;
        SDL_Thread *thread = _thread_start(_thread_main, name ? name : "pyco base", start);
        if (!thread)
        {
            set_error("thread_create(%s): %s", name ? name : "pyco base", SDL_GetError());
            free(allocator_default(), start, sizeof(*start));
            return {};
        }
        return {thread};
    }

    int32_t thread_join(thread_t thread)
    {
        if (!thread._sdl)
        {
            return 0;
        }
        int status = 0;
        SDL_WaitThread((SDL_Thread *)thread._sdl, &status);
        return (int32_t)status;
    }

    void thread_detach(thread_t thread)
    {
        if (thread._sdl)
        {
            SDL_DetachThread((SDL_Thread *)thread._sdl);
        }
    }

    bool is_valid(thread_t thread)
    {
        return thread._sdl != nullptr;
    }

    mutex_t mutex_create()
    {
        SDL_Mutex *mutex = SDL_CreateMutex();
        if (!mutex)
        {
            set_error("mutex_create: %s", SDL_GetError());
        }
        return {mutex};
    }

    void destroy(mutex_t mutex)
    {
        if (mutex._sdl)
        {
            SDL_DestroyMutex((SDL_Mutex *)mutex._sdl);
        }
    }

    void lock(mutex_t mutex)
    {
        if (mutex._sdl)
        {
            SDL_LockMutex((SDL_Mutex *)mutex._sdl);
        }
    }

    bool try_lock(mutex_t mutex)
    {
        return mutex._sdl ? SDL_TryLockMutex((SDL_Mutex *)mutex._sdl) : true;
    }

    void unlock(mutex_t mutex)
    {
        if (mutex._sdl)
        {
            SDL_UnlockMutex((SDL_Mutex *)mutex._sdl);
        }
    }

    condition_t condition_create()
    {
        SDL_Condition *condition = SDL_CreateCondition();
        if (!condition)
        {
            set_error("condition_create: %s", SDL_GetError());
        }
        return {condition};
    }

    void destroy(condition_t condition)
    {
        if (condition._sdl)
        {
            SDL_DestroyCondition((SDL_Condition *)condition._sdl);
        }
    }

    void wait(condition_t condition, mutex_t mutex)
    {
        if (condition._sdl && mutex._sdl)
        {
            SDL_WaitCondition((SDL_Condition *)condition._sdl, (SDL_Mutex *)mutex._sdl);
        }
    }

    bool wait(condition_t condition, mutex_t mutex, uint32_t timeout_milliseconds)
    {
        if (!condition._sdl || !mutex._sdl)
        {
            return false;
        }
        return SDL_WaitConditionTimeout((SDL_Condition *)condition._sdl, (SDL_Mutex *)mutex._sdl, (Sint32)timeout_milliseconds);
    }

    void signal(condition_t condition)
    {
        if (condition._sdl)
        {
            SDL_SignalCondition((SDL_Condition *)condition._sdl);
        }
    }

    void broadcast(condition_t condition)
    {
        if (condition._sdl)
        {
            SDL_BroadcastCondition((SDL_Condition *)condition._sdl);
        }
    }

    semaphore_t semaphore_create(uint32_t initial_count)
    {
        SDL_Semaphore *semaphore = SDL_CreateSemaphore(initial_count);
        if (!semaphore)
        {
            set_error("semaphore_create: %s", SDL_GetError());
        }
        return {semaphore};
    }

    void destroy(semaphore_t semaphore)
    {
        if (semaphore._sdl)
        {
            SDL_DestroySemaphore((SDL_Semaphore *)semaphore._sdl);
        }
    }

    void wait(semaphore_t semaphore)
    {
        if (semaphore._sdl)
        {
            SDL_WaitSemaphore((SDL_Semaphore *)semaphore._sdl);
        }
    }

    bool try_wait(semaphore_t semaphore)
    {
        return semaphore._sdl ? SDL_TryWaitSemaphore((SDL_Semaphore *)semaphore._sdl) : true;
    }

    bool wait(semaphore_t semaphore, uint32_t timeout_milliseconds)
    {
        return semaphore._sdl ? SDL_WaitSemaphoreTimeout((SDL_Semaphore *)semaphore._sdl, (Sint32)timeout_milliseconds) : true;
    }

    void post(semaphore_t semaphore)
    {
        if (semaphore._sdl)
        {
            SDL_SignalSemaphore((SDL_Semaphore *)semaphore._sdl);
        }
    }

    uint32_t value(semaphore_t semaphore)
    {
        return semaphore._sdl ? SDL_GetSemaphoreValue((SDL_Semaphore *)semaphore._sdl) : 0;
    }

    // Atomics: compiler builtins (SDL has no 64-bit atomic). All sequentially consistent.
#if defined(_MSC_VER)
    int32_t atomic_load(const atomic_int32_t *atomic) { return (int32_t)_InterlockedCompareExchange((volatile long *)&atomic->_value, 0, 0); }
    void atomic_store(atomic_int32_t *atomic, int32_t value) { _InterlockedExchange((volatile long *)&atomic->_value, (long)value); }
    int32_t atomic_add(atomic_int32_t *atomic, int32_t value) { return (int32_t)_InterlockedExchangeAdd((volatile long *)&atomic->_value, (long)value); }
    int32_t atomic_exchange(atomic_int32_t *atomic, int32_t value) { return (int32_t)_InterlockedExchange((volatile long *)&atomic->_value, (long)value); }
    bool atomic_compare_exchange(atomic_int32_t *atomic, int32_t expected, int32_t desired) { return (int32_t)_InterlockedCompareExchange((volatile long *)&atomic->_value, (long)desired, (long)expected) == expected; }
    int64_t atomic_load(const atomic_int64_t *atomic) { return (int64_t)_InterlockedCompareExchange64((volatile long long *)&atomic->_value, 0, 0); }
    void atomic_store(atomic_int64_t *atomic, int64_t value) { _InterlockedExchange64((volatile long long *)&atomic->_value, (long long)value); }
    int64_t atomic_add(atomic_int64_t *atomic, int64_t value) { return (int64_t)_InterlockedExchangeAdd64((volatile long long *)&atomic->_value, (long long)value); }
    int64_t atomic_exchange(atomic_int64_t *atomic, int64_t value) { return (int64_t)_InterlockedExchange64((volatile long long *)&atomic->_value, (long long)value); }
    bool atomic_compare_exchange(atomic_int64_t *atomic, int64_t expected, int64_t desired) { return (int64_t)_InterlockedCompareExchange64((volatile long long *)&atomic->_value, (long long)desired, (long long)expected) == expected; }
    void *atomic_load(const atomic_pointer_t *atomic) { return _InterlockedCompareExchangePointer((void *volatile *)&atomic->_value, nullptr, nullptr); }
    void atomic_store(atomic_pointer_t *atomic, void *value) { _InterlockedExchangePointer((void *volatile *)&atomic->_value, value); }
    void *atomic_exchange(atomic_pointer_t *atomic, void *value) { return _InterlockedExchangePointer((void *volatile *)&atomic->_value, value); }
    bool atomic_compare_exchange(atomic_pointer_t *atomic, void *expected, void *desired) { return _InterlockedCompareExchangePointer((void *volatile *)&atomic->_value, desired, expected) == expected; }
#else
    int32_t atomic_load(const atomic_int32_t *atomic) { return __atomic_load_n(&atomic->_value, __ATOMIC_SEQ_CST); }
    void atomic_store(atomic_int32_t *atomic, int32_t value) { __atomic_store_n(&atomic->_value, value, __ATOMIC_SEQ_CST); }
    int32_t atomic_add(atomic_int32_t *atomic, int32_t value) { return __atomic_fetch_add(&atomic->_value, value, __ATOMIC_SEQ_CST); }
    int32_t atomic_exchange(atomic_int32_t *atomic, int32_t value) { return __atomic_exchange_n(&atomic->_value, value, __ATOMIC_SEQ_CST); }
    bool atomic_compare_exchange(atomic_int32_t *atomic, int32_t expected, int32_t desired) { return __atomic_compare_exchange_n(&atomic->_value, &expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
    int64_t atomic_load(const atomic_int64_t *atomic) { return __atomic_load_n(&atomic->_value, __ATOMIC_SEQ_CST); }
    void atomic_store(atomic_int64_t *atomic, int64_t value) { __atomic_store_n(&atomic->_value, value, __ATOMIC_SEQ_CST); }
    int64_t atomic_add(atomic_int64_t *atomic, int64_t value) { return __atomic_fetch_add(&atomic->_value, value, __ATOMIC_SEQ_CST); }
    int64_t atomic_exchange(atomic_int64_t *atomic, int64_t value) { return __atomic_exchange_n(&atomic->_value, value, __ATOMIC_SEQ_CST); }
    bool atomic_compare_exchange(atomic_int64_t *atomic, int64_t expected, int64_t desired) { return __atomic_compare_exchange_n(&atomic->_value, &expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
    void *atomic_load(const atomic_pointer_t *atomic) { return __atomic_load_n(&atomic->_value, __ATOMIC_SEQ_CST); }
    void atomic_store(atomic_pointer_t *atomic, void *value) { __atomic_store_n(&atomic->_value, value, __ATOMIC_SEQ_CST); }
    void *atomic_exchange(atomic_pointer_t *atomic, void *value) { return __atomic_exchange_n(&atomic->_value, value, __ATOMIC_SEQ_CST); }
    bool atomic_compare_exchange(atomic_pointer_t *atomic, void *expected, void *desired) { return __atomic_compare_exchange_n(&atomic->_value, &expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
#endif

} // namespace pyco
