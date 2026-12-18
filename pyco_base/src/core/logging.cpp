// logging.cpp - the log levels and their sinks, the assert handler and the error message.

#include "internal.h"

namespace pyco
{

    // ============================================================================
    // assert / log / error
    // ============================================================================

    struct log_state_t
    {
        SDL_Mutex *mutex;           // recursive; a sink that logs would still be wrong, but will not deadlock
        atomic_int32_t state;       // _log_state_t; every entry point initialises on demand from any thread
        atomic_int64_t initializer; // the thread inside _log_initialize, so it can re-enter without waiting on itself
        bool console;
        log_level_t minimum_level;
        SDL_LogOutputFunction sdl_console; // SDL's default output, used for the console
        void *sdl_console_user_data;
        log_sink_t sinks[MAXIMUM_LOG_SINKS];
        uint32_t sink_count;
        char buffer[LOG_BUFFER_SIZE];
        assert_handler_t assert_handler;
        void *assert_user_data;
    };

    static log_state_t g_log;

    static void _log_dispatch(log_level_t level, const char *message);

    // SDL's own messages (category / priority) come through here once we own the output function.
    static void SDLCALL _log_sdl_output(void *user_data, int category, SDL_LogPriority priority, const char *message)
    {
        PYCO_UNUSED(user_data);
        PYCO_UNUSED(category);
        log_level_t level = log_level_t::info;
        if (priority <= SDL_LOG_PRIORITY_DEBUG)
        {
            level = log_level_t::debug;
        }
        else if (priority == SDL_LOG_PRIORITY_WARN)
        {
            level = log_level_t::warn;
        }
        else if (priority >= SDL_LOG_PRIORITY_ERROR)
        {
            level = log_level_t::error;
        }
        _log_dispatch(level, message);
    }

    enum _log_state_t : int32_t
    {
        _LOG_UNTOUCHED = 0,
        _LOG_INITIALIZING,
        _LOG_READY,
    };

    // Every logging entry point calls this, from any thread, and the first call wins. A plain
    // check-then-set let two first-time loggers both create the mutex - one leaked, and both
    // dispatched through half-built state.
    static void _log_initialize()
    {
        if (atomic_load(&g_log.state) == _LOG_READY)
        {
            return;
        }
        if (atomic_compare_exchange(&g_log.state, _LOG_UNTOUCHED, _LOG_INITIALIZING))
        {
            atomic_store(&g_log.initializer, (int64_t)thread_id());
            g_log.console = true;
#if defined(NDEBUG)
            g_log.minimum_level = log_level_t::info;
#else
            g_log.minimum_level = log_level_t::debug;
#endif
            g_log.mutex = SDL_CreateMutex();
            g_log.sdl_console = SDL_GetDefaultLogOutputFunction();
            // Ready before the output function is installed: installing it routes SDL's own
            // messages into _log_dispatch, which calls back in here. Everything dispatch reads
            // is set above, so the re-entrant call returns at the check instead of waiting.
            atomic_store(&g_log.state, _LOG_READY);
            SDL_SetLogOutputFunction(_log_sdl_output, nullptr);
            return;
        }
        if (atomic_load(&g_log.initializer) == (int64_t)thread_id())
        {
            return; // re-entered from inside our own initialisation: never wait on ourselves
        }
        while (atomic_load(&g_log.state) != _LOG_READY) // another thread got there first
        {
            thread_pause();
        }
    }

    static SDL_LogPriority _log_level_to_sdl(log_level_t level)
    {
        switch (level)
        {
        case log_level_t::debug:
            return SDL_LOG_PRIORITY_DEBUG;
        case log_level_t::info:
            return SDL_LOG_PRIORITY_INFO;
        case log_level_t::warn:
            return SDL_LOG_PRIORITY_WARN;
        case log_level_t::error:
            return SDL_LOG_PRIORITY_ERROR;
        }
        return SDL_LOG_PRIORITY_INFO;
    }

    static void _log_dispatch(log_level_t level, const char *message)
    {
        _log_initialize();
        if (level < g_log.minimum_level)
        {
            return;
        }
        SDL_LockMutex(g_log.mutex);
        if (g_log.console && g_log.sdl_console)
        {
            g_log.sdl_console(g_log.sdl_console_user_data, SDL_LOG_CATEGORY_APPLICATION, _log_level_to_sdl(level), message);
        }
        for (uint32_t sink_index = 0; sink_index < g_log.sink_count; sink_index++)
        {
            g_log.sinks[sink_index].write(g_log.sinks[sink_index].user_data, level, message);
        }
        SDL_UnlockMutex(g_log.mutex);
    }

    void log_variadic(log_level_t level, const char *format, va_list arguments)
    {
        _log_initialize();
        if (level < g_log.minimum_level)
        {
            return;
        }
        SDL_LockMutex(g_log.mutex);
        vsnprintf(g_log.buffer, sizeof(g_log.buffer), format, arguments);
        _log_dispatch(level, g_log.buffer);
        SDL_UnlockMutex(g_log.mutex);
    }

    void log(log_level_t level, const char *format, ...)
    {
        va_list arguments;
        va_start(arguments, format);
        log_variadic(level, format, arguments);
        va_end(arguments);
    }

#define LOG_FUNCTION(name, level)               \
    void name(const char *format, ...)          \
    {                                           \
        va_list arguments;                      \
        va_start(arguments, format);            \
        log_variadic(level, format, arguments); \
        va_end(arguments);                      \
    }
    LOG_FUNCTION(log_debug, log_level_t::debug)
    LOG_FUNCTION(log_info, log_level_t::info)
    LOG_FUNCTION(log_warn, log_level_t::warn)
    LOG_FUNCTION(log_error, log_level_t::error)
#undef LOG_FUNCTION

    const char *log_level_name(log_level_t level)
    {
        switch (level)
        {
        case log_level_t::debug:
            return "debug";
        case log_level_t::info:
            return "info";
        case log_level_t::warn:
            return "warn";
        case log_level_t::error:
            return "error";
        }
        return "?";
    }

    bool log_add_sink(const log_sink_t &sink)
    {
        _log_initialize();
        if (!sink.write)
        {
            return false;
        }
        SDL_LockMutex(g_log.mutex);
        bool added = g_log.sink_count < MAXIMUM_LOG_SINKS;
        if (added)
        {
            g_log.sinks[g_log.sink_count++] = sink;
        }
        SDL_UnlockMutex(g_log.mutex);
        return added;
    }

    void log_remove_sink(void *user_data)
    {
        _log_initialize();
        SDL_LockMutex(g_log.mutex);
        for (uint32_t sink_index = 0; sink_index < g_log.sink_count; sink_index++)
        {
            if (g_log.sinks[sink_index].user_data == user_data)
            {
                for (uint32_t move_index = sink_index; move_index + 1 < g_log.sink_count; move_index++)
                {
                    g_log.sinks[move_index] = g_log.sinks[move_index + 1];
                }
                g_log.sink_count--;
                break;
            }
        }
        SDL_UnlockMutex(g_log.mutex);
    }

    void log_set_minimum_level(log_level_t level)
    {
        _log_initialize();
        g_log.minimum_level = level;
    }

    log_level_t log_minimum_level()
    {
        _log_initialize();
        return g_log.minimum_level;
    }

    void log_set_console(bool enabled)
    {
        _log_initialize();
        g_log.console = enabled;
    }

    // ---- file sink -----------------------------------------------------------------

    static void _log_file_write(void *user_data, log_level_t level, const char *message)
    {
        filesystem::file_t file = *(const filesystem::file_t *)user_data;
        if (!filesystem::is_open(file))
        {
            return;
        }
        SDL_Time now = 0;
        SDL_DateTime date_time = {};
        char stamp[32] = "??:??:??.???";
        if (SDL_GetCurrentTime(&now) && SDL_TimeToDateTime(now, &date_time, true))
        {
            snprintf(stamp, sizeof(stamp), "%02d:%02d:%02d.%03d", date_time.hour, date_time.minute, date_time.second, date_time.nanosecond / 1000000);
        }
        char prefix[64];
        int prefix_length = snprintf(prefix, sizeof(prefix), "[%s] [%-5s] ", stamp, log_level_name(level));
        filesystem::write(file, prefix, (size_t)prefix_length);
        filesystem::write(file, message, strlen(message));
        filesystem::write(file, "\n", 1);
        if (level >= log_level_t::warn)
        {
            filesystem::flush(file);
        }
    }

    log_sink_t log_file_sink(const filesystem::file_t *file)
    {
        return {_log_file_write, (void *)file};
    }

    // ---- ring sink -----------------------------------------------------------------

    // The ring is written by whatever thread logs and read by whoever shows it, so it has a lock of
    // its own. The write is a sink and runs under the log's lock: the order is
    // the log's and then the ring's, and nothing here logs while it holds the ring's - which is why
    // a snapshot allocates its copy before it takes the lock and not under it, a failed allocation
    // being a line in the log.
    void log_ring_init(log_ring_t *ring, allocator_t *allocator, uint32_t byte_capacity, uint32_t record_capacity)
    {
        *ring = {};
        ring->_allocator = allocator ? allocator : allocator_default();
        ring->_byte_capacity = byte_capacity < 256 ? 256 : byte_capacity;
        ring->_record_capacity = record_capacity < 16 ? 16 : record_capacity;
        ring->_lock = mutex_create();
        ring->_bytes = allocate_array<char>(ring->_allocator, ring->_byte_capacity);
        ring->_records = allocate_array<_log_ring_record_t>(ring->_allocator, ring->_record_capacity);
        if (!ring->_lock._sdl || !ring->_bytes || !ring->_records)
        {
            log_ring_free(ring); // a ring with no lock or no room is a zero one: it writes nothing and reads as empty
        }
    }

    void log_ring_free(log_ring_t *ring)
    {
        if (ring->_bytes)
        {
            free(ring->_allocator, ring->_bytes, ring->_byte_capacity);
        }
        if (ring->_records)
        {
            free(ring->_allocator, ring->_records, (size_t)ring->_record_capacity * sizeof(_log_ring_record_t));
        }
        destroy(ring->_lock);
        allocator_t *allocator = ring->_allocator;
        *ring = {};
        ring->_allocator = allocator;
    }

    void log_ring_clear(log_ring_t *ring)
    {
        if (!ring->_bytes)
        {
            return;
        }
        lock(ring->_lock);
        ring->_write_offset = 0;
        ring->_record_head = 0;
        ring->_record_count = 0;
        unlock(ring->_lock);
    }

    static void _log_ring_pop_oldest(log_ring_t *ring)
    {
        ring->_record_head = (ring->_record_head + 1) % ring->_record_capacity;
        ring->_record_count--;
    }

    static void _log_ring_write(void *user_data, log_level_t level, const char *message)
    {
        log_ring_t *ring = (log_ring_t *)user_data;
        if (!ring->_bytes)
        {
            return;
        }
        uint32_t length = (uint32_t)strlen(message);
        if (length + 1 > ring->_byte_capacity)
        {
            length = ring->_byte_capacity - 1;
        }
        uint32_t bytes = length + 1;
        lock(ring->_lock);
        if (ring->_write_offset + bytes > ring->_byte_capacity)
        {
            // The line goes to the front, and the room it leaves at the end is given up. The
            // records in that room are the oldest - the ring holds its records in the order they
            // were written, from just ahead of the cursor round to it - so they go first: the
            // overlap below drops the oldest while it overlaps, and stopped at one of these to write
            // over a newer record it never put out.
            while (ring->_record_count && ring->_records[ring->_record_head].offset >= ring->_write_offset)
            {
                _log_ring_pop_oldest(ring);
            }
            ring->_write_offset = 0;
        }
        uint32_t begin = ring->_write_offset;
        uint32_t end = begin + bytes;
        // The oldest records sit just ahead of the write cursor; drop them while they overlap.
        while (ring->_record_count)
        {
            const _log_ring_record_t *oldest = &ring->_records[ring->_record_head];
            uint32_t oldest_end = oldest->offset + oldest->length + 1;
            bool overlaps = oldest->offset < end && begin < oldest_end;
            if (!overlaps)
            {
                break;
            }
            _log_ring_pop_oldest(ring);
        }
        if (ring->_record_count == ring->_record_capacity)
        {
            _log_ring_pop_oldest(ring);
        }
        memcpy(ring->_bytes + begin, message, length);
        ring->_bytes[begin + length] = 0;
        _log_ring_record_t *record = &ring->_records[(ring->_record_head + ring->_record_count) % ring->_record_capacity];
        record->level = level;
        record->offset = begin;
        record->length = length;
        ring->_record_count++;
        ring->_write_offset = end;
        ring->_sequence++;
        unlock(ring->_lock);
    }

    log_sink_t log_ring_sink(log_ring_t *ring)
    {
        return {_log_ring_write, ring};
    }

    // **One copy, in one go, under the lock.** The room is the ring's whole capacity, allocated
    // before the lock is taken: what the records need is known only under it, and an allocation
    // that fails says so in the log. The records come out oldest first and packed, so the copy's
    // bytes hold nothing but the records.
    log_ring_snapshot_t log_ring_snapshot(const log_ring_t *ring, allocator_t *allocator)
    {
        log_ring_snapshot_t snapshot = {};
        snapshot._allocator = allocator ? allocator : allocator_default();
        if (!ring->_bytes)
        {
            return snapshot;
        }
        snapshot._byte_size = ring->_byte_capacity;
        snapshot._record_size = ring->_record_capacity;
        snapshot._bytes = allocate_array<char>(snapshot._allocator, snapshot._byte_size);
        snapshot._records = allocate_array<_log_ring_record_t>(snapshot._allocator, snapshot._record_size);
        if (!snapshot._bytes || !snapshot._records)
        {
            log_ring_snapshot_free(&snapshot);
            return snapshot;
        }
        lock(ring->_lock);
        uint32_t at = 0;
        for (uint32_t index = 0; index < ring->_record_count; index++)
        {
            const _log_ring_record_t &record = ring->_records[(ring->_record_head + index) % ring->_record_capacity];
            memcpy(snapshot._bytes + at, ring->_bytes + record.offset, record.length);
            snapshot._bytes[at + record.length] = 0;
            snapshot._records[index] = {record.level, at, record.length};
            at += record.length + 1;
        }
        snapshot._count = ring->_record_count;
        snapshot._sequence = ring->_sequence;
        unlock(ring->_lock);
        return snapshot;
    }

    void log_ring_snapshot_free(log_ring_snapshot_t *snapshot)
    {
        if (snapshot->_bytes)
        {
            free(snapshot->_allocator, snapshot->_bytes, snapshot->_byte_size);
        }
        if (snapshot->_records)
        {
            free(snapshot->_allocator, snapshot->_records, (size_t)snapshot->_record_size * sizeof(_log_ring_record_t));
        }
        allocator_t *allocator = snapshot->_allocator;
        *snapshot = {};
        snapshot->_allocator = allocator;
    }

    uint32_t log_ring_count(const log_ring_snapshot_t *snapshot)
    {
        return snapshot->_count;
    }

    bool log_ring_get(const log_ring_snapshot_t *snapshot, uint32_t index, log_level_t *level, string_t *message)
    {
        if (index >= snapshot->_count)
        {
            return false;
        }
        const _log_ring_record_t &record = snapshot->_records[index];
        if (level)
        {
            *level = record.level;
        }
        if (message)
        {
            *message = {snapshot->_bytes + record.offset, record.length};
        }
        return true;
    }

    uint64_t log_ring_sequence(const log_ring_snapshot_t *snapshot)
    {
        return snapshot->_sequence;
    }

    // ---- assert / error -------------------------------------------------------------

    void set_assert_handler(assert_handler_t handler, void *user_data)
    {
        g_log.assert_handler = handler;
        g_log.assert_user_data = user_data;
    }

    void assert_fail(const char *expression, const char *file, int32_t line)
    {
        if (g_log.assert_handler)
        {
            g_log.assert_handler(g_log.assert_user_data, expression, file, line);
            return;
        }
        log_error("assertion failed: %s (%s:%d)", expression, file, line);
        PYCO_TRAP();
    }

    // ---- SDL's assertions ---------------------------------------------------------
    // **An SDL assertion is said, and the program goes on.** SDL's own handler shows a message box while video is up
    // (SDL_assert.c, SDL_PromptAssertion), and SDL_GPU's debug mode asserts with SDL_assert_release, on in every build.
    // pyco base's handler says each in the log the first time it fires, counts it, and answers: SDL_HINT_ASSERT as
    // SDL maps it when the person set it (SDL_ASSERT=break stops at SDL's line under a debugger); else the
    // application's assert handler, called with the condition marked as SDL's, and then on; else on. No trap of
    // pyco base's own: SDL built without its assertions runs the same lines, so going on is a state SDL supports.
    // SDL calls it on the asserting thread, holding its assertion mutex (SDL_assert.c:334-381): it takes only the
    // log's lock, which no thread holds across a call that can assert, and calls nothing of SDL's that asserts.

    static atomic_int64_t g_sdl_assertions;                  // answered by the handler below, since the process began
    static atomic_int32_t g_sdl_handler_decided;             // the install's once-a-process flag
    static constexpr size_t ASSERTION_CONDITION_BYTES = 512; // the marked condition handed to an application's handler: "SDL: " and SDL's own text, cut there

    // SDL_HINT_ASSERT's words, as SDL_PromptAssertion maps them (SDL_assert.c:178-196): an unknown word is an abort.
    static SDL_AssertState _sdl_assertion_hinted(const char *hint)
    {
        if (strcmp(hint, "abort") == 0)
        {
            return SDL_ASSERTION_ABORT;
        }
        if (strcmp(hint, "break") == 0)
        {
            return SDL_ASSERTION_BREAK;
        }
        if (strcmp(hint, "retry") == 0)
        {
            return SDL_ASSERTION_RETRY;
        }
        if (strcmp(hint, "ignore") == 0)
        {
            return SDL_ASSERTION_IGNORE;
        }
        if (strcmp(hint, "always_ignore") == 0)
        {
            return SDL_ASSERTION_ALWAYS_IGNORE;
        }
        return SDL_ASSERTION_ABORT;
    }

    static SDL_AssertState SDLCALL _sdl_assertion_answered(const SDL_AssertData *data, void *user_data)
    {
        PYCO_UNUSED(user_data);
        atomic_add(&g_sdl_assertions, 1);
        const char *condition = data->condition ? data->condition : "?";
        const char *file = data->filename ? data->filename : "?";
        if (data->trigger_count == 1) // SDL counts each site's firings, from 1, since the last SDL_Quit
        {
            log_error("SDL assertion: %s (%s, %s:%d)", condition, data->function ? data->function : "?", file, data->linenum);
        }
        const char *hint = SDL_GetHint(SDL_HINT_ASSERT);
        if (hint)
        {
            return _sdl_assertion_hinted(hint);
        }
        if (g_log.assert_handler)
        {
            char marked[ASSERTION_CONDITION_BYTES];
            snprintf(marked, sizeof(marked), "SDL: %s", condition);
            g_log.assert_handler(g_log.assert_user_data, marked, file, data->linenum);
        }
        return SDL_ASSERTION_IGNORE; // never ALWAYS_IGNORE: a site marked for ever would not reach a later recorder
    }

    void _sdl_assertions_install()
    {
        if (atomic_load(&g_sdl_handler_decided) || !atomic_compare_exchange(&g_sdl_handler_decided, 0, 1))
        {
            return; // decided once a process: an application that set a handler since, SDL's own among them, keeps it
        }
        if (SDL_GetAssertionHandler(nullptr) == SDL_GetDefaultAssertionHandler())
        {
            SDL_SetAssertionHandler(_sdl_assertion_answered, nullptr);
        }
    }

    int64_t _sdl_assertions_answered()
    {
        return atomic_load(&g_sdl_assertions);
    }

    static thread_local char g_error_message[LOG_BUFFER_SIZE];

    const char *error()
    {
        return g_error_message;
    }

    void set_error(const char *format, ...)
    {
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(g_error_message, sizeof(g_error_message), format, arguments);
        va_end(arguments);
        log_error("%s", g_error_message);
    }

    void relay_error(const char *message)
    {
        snprintf(g_error_message, sizeof(g_error_message), "%s", message ? message : "");
    }

} // namespace pyco
