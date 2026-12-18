// process.cpp - running other programs: the module's platform-free core. A context runs
// programs and one thread of its own watches them; the platform's seam (internal.h) starts each
// child as the leader of its own group, hears its exit, reads what it prints into chunks held
// until the app takes them and writes what the app queued, all of it recorded under the context's
// lock, and the loop woken once a batch. The thread never calls the app's code. No SIGCHLD handler:
// a library takes no process-wide signal.
//
// **A child's exit is held until release**: on POSIX its zombie, on Windows its process handle.
// While the pid is taken no new process can be given it, so the id of the group it leads stays its
// group's and a signal to that group after the child's exit reaches what it left running - never a
// stranger's group that took the id later.
//
// **Deadlines are times**: a spawn's timeout and stop's grace are now()'s moments in the slot, and
// the thread sleeps until the earliest (kqueue's timeout, a timerfd, the IOCP's) - one bookkeeping
// for every platform, and a stop that never puts off a timeout's deadline.

#include "internal.h"

namespace pyco
{
    namespace process
    {
        static pool_t<process_context_t> contexts; // the registry: the module's one static

        static process_context_t *_context(context_t context) { return contexts.items ? pool_get(&contexts, context.handle) : nullptr; }

        _process_slot_t *_slot(process_context_t *state, handle_t handle) { return pool_get(&state->processes, handle); }

        // A process the app still holds, under the lock: a released one is the thread's alone.
        static _process_slot_t *_held(process_context_t *state, process_t process)
        {
            _process_slot_t *slot = pool_get(&state->processes, process.handle);
            return slot && !slot->released ? slot : nullptr;
        }

        char *_chunk_bytes(_chunk_t *chunk) { return (char *)(chunk + 1); }

        static _chunk_t *_chunk_make(allocator_t *allocator, uint32_t capacity)
        {
            _chunk_t *chunk = (_chunk_t *)allocate(allocator, sizeof(_chunk_t) + capacity);
            if (!chunk)
            {
                return nullptr; // refused: its caller answers
            }
            *chunk = {};
            chunk->capacity = capacity;
            return chunk;
        }

        static void _chunk_free(allocator_t *allocator, _chunk_t *chunk) { free(allocator, chunk, sizeof(_chunk_t) + chunk->capacity); }

        static void _chunks_append(_chunks_t *chunks, _chunk_t *chunk)
        {
            if (chunks->last)
            {
                chunks->last->next = chunk;
            }
            else
            {
                chunks->first = chunk;
            }
            chunks->last = chunk;
        }

        static void _chunks_free(allocator_t *allocator, _chunks_t *chunks)
        {
            for (_chunk_t *chunk = chunks->first; chunk;)
            {
                _chunk_t *next = chunk->next;
                _chunk_free(allocator, chunk);
                chunk = next;
            }
            *chunks = {};
        }

        // The size of a read, and of the chunk it goes into: a pipe's, or the whole bound when it is smaller.
        uint32_t _chunk_size(const _stream_slot_t &stream) { return minimum(PIPE_CHUNK_BYTES, stream.bound); }

        // Under the lock: the number closed and marked closed in one critical section (internal.h).
        static void _stream_close(process_context_t *state, _stream_slot_t *stream)
        {
            if (stream->open)
            {
                _io_close(state, &stream->io);
                stream->open = false;
                stream->reading = false;
            }
        }

        static void _input_close(process_context_t *state, _input_slot_t *input)
        {
            if (input->open)
            {
                _io_close(state, &input->io);
                input->open = false;
                input->watching = false;
            }
            _chunks_free(state->allocator, &input->queued);
        }

        // Every stream of ours closed and every byte held let go: a released child's, and each left
        // at destroy. Under the lock.
        static void _pipes_let_go(process_context_t *state, _process_slot_t *slot)
        {
            for (uint32_t index = 0; index < 2; index++)
            {
                _stream_close(state, &slot->streams[index]);
                _chunks_free(state->allocator, &slot->streams[index].waiting);
            }
            _input_close(state, &slot->input);
        }

        // **Bytes to read** go into the tail chunk's room - a chunk made when it has none - never past
        // the bound; read straight into the chunk, never through a copy.
        _chunk_t *_chunk_room(process_context_t *state, _stream_slot_t *stream, uint32_t *room)
        {
            _chunk_t *last = stream->waiting.last;
            if (!last || last->end == last->capacity)
            {
                last = _chunk_make(state->allocator, _chunk_size(*stream));
                if (!last)
                {
                    return nullptr;
                }
                _chunks_append(&stream->waiting, last);
            }
            *room = minimum(last->capacity - last->end, stream->bound - stream->waiting.held);
            return last;
        }

        void _chunk_landed(_stream_slot_t *stream, _chunk_t *chunk, uint32_t count)
        {
            chunk->end += count;
            stream->waiting.held += count;
            stream->landed += count;
        }

        // A tail chunk a read made and nothing filled is the last, and the one before it is full: let go.
        void _chunk_drop_empty(process_context_t *state, _stream_slot_t *stream)
        {
            _chunk_t *empty = stream->waiting.last;
            if (!empty || empty->end != empty->begin)
            {
                return;
            }
            _chunk_t *before = stream->waiting.first == empty ? nullptr : stream->waiting.first;
            while (before && before->next != empty)
            {
                before = before->next;
            }
            stream->waiting.last = before;
            if (before)
            {
                before->next = nullptr;
            }
            else
            {
                stream->waiting.first = nullptr;
            }
            _chunk_free(state->allocator, empty);
        }

        void _stream_ended(process_context_t *state, _stream_slot_t *stream)
        {
            stream->ended = true; // every writer gone, the child and any descendant that held it
            _stream_close(state, stream);
        }

        void _stream_refused(process_context_t *state, _stream_slot_t *stream)
        {
            log_error("process(%s): the room for a child's output was refused: its stream is closed", state->name);
            stream->refused = true;
            _stream_ended(state, stream);
        }

        _chunk_t *_input_front(_input_slot_t *input) { return input->open ? input->queued.first : nullptr; }

        void _input_took(process_context_t *state, _input_slot_t *input, uint32_t count)
        {
            _chunk_t *first = input->queued.first;
            first->begin += count;
            input->queued.held -= count;
            if (first->begin == first->end)
            {
                input->queued.first = first->next;
                if (!input->queued.first)
                {
                    input->queued.last = nullptr;
                }
                _chunk_free(state->allocator, first);
            }
        }

        void _input_refused(process_context_t *state, _input_slot_t *input)
        {
            input->gone = true; // a write refused (EPIPE, EIO from a terminal, a broken pipe): nothing more reaches the child
            _input_close(state, input);
        }

        bool _input_drained(process_context_t *state, _input_slot_t *input)
        {
            if (!input->open || input->queued.first)
            {
                return false;
            }
            if (input->closing)
            {
                _input_close(state, input);
                return false;
            }
            return input->watching;
        }

        void _record_exit(process_context_t *state, handle_t handle, _process_slot_t *slot, const exit_t *ending)
        {
            slot->ending.code = ending ? ending->code : -1;
            slot->ending.signal = ending ? ending->signal : 0;
            slot->exited = true;
            slot->timeout_end = 0.0; // a deadline of a child gone
            slot->stall_limit = slot->stall_end = 0.0;
            state->running--;
            if (slot->released)
            {
                _reap(state, slot);
                pool_release(&state->processes, handle); // nobody holds it: its slot is free
            }
            broadcast(state->changed);
        }

        static uint64_t _landed(const _process_slot_t &slot) { return slot.streams[0].landed + slot.streams[1].landed; }

        // A stream that waits at its bound for the app: its reading off while it is open.
        static bool _held_back(const _process_slot_t &slot) { return (slot.streams[0].open && !slot.streams[0].reading) || (slot.streams[1].open && !slot.streams[1].reading); }

        // **A stall limit's clock**, at the thread's turn: started again from `moment` when bytes
        // landed since it last started - the thread turns after every batch it read, so that is when
        // they came - and held, no deadline at all, while a stream waits at its bound; read() starts
        // it again when the reading resumes.
        static void _stall_clock(_process_slot_t *slot, float64_t moment)
        {
            if (slot->stall_limit <= 0.0 || slot->exited)
            {
                return;
            }
            if (_held_back(*slot))
            {
                slot->stall_end = 0.0;
                return;
            }
            uint64_t landed = _landed(*slot);
            if (landed != slot->stall_landed || slot->stall_end == 0.0)
            {
                slot->stall_landed = landed;
                slot->stall_end = moment + slot->stall_limit;
            }
        }

        // **A timeout is a deadline**: past it the group is killed at once, the exit heard as any
        // other. **A grace is stop's**: past it whatever of the group lives is killed, the child's
        // exit or not. **A stall is silence past its limit**: killed as a timeout is. Each its own
        // time, so none puts another off.
        float64_t _deadlines_passed(process_context_t *state, float64_t moment)
        {
            float64_t earliest = 0.0;
            for (uint32_t index = 0; index < state->processes.capacity; index++)
            {
                _process_slot_t *slot = &state->processes.items[index];
                if (!slot->pid)
                {
                    continue;
                }
                if (slot->timeout_end > 0.0 && moment >= slot->timeout_end)
                {
                    slot->timeout_end = 0.0;
                    slot->ending.timed_out = true;
                    _signal(state, slot, signal_t::kill);
                }
                if (slot->grace_end > 0.0 && moment >= slot->grace_end)
                {
                    slot->grace_end = 0.0;
                    _signal(state, slot, signal_t::kill);
                }
                _stall_clock(slot, moment);
                if (slot->stall_end > 0.0 && moment >= slot->stall_end)
                {
                    slot->stall_limit = slot->stall_end = 0.0;
                    slot->ending.stalled = true;
                    _signal(state, slot, signal_t::kill);
                }
                const float64_t ends[3] = {slot->timeout_end, slot->grace_end, slot->stall_end};
                for (uint32_t which = 0; which < 3; which++)
                {
                    if (ends[which] > 0.0 && (earliest == 0.0 || ends[which] < earliest))
                    {
                        earliest = ends[which];
                    }
                }
            }
            return earliest;
        }

        bool _thread_done(process_context_t *state)
        {
            lock(state->mutex);
            bool done = state->stopping && state->running == 0;
            unlock(state->mutex);
            return done;
        }

        context_t create(const description_t &description, bool *refused)
        {
            if (refused)
            {
                *refused = false;
            }
            static_assert(MAXIMUM_CONTEXTS <= HANDLE_MAXIMUM_CONTEXTS, "process::MAXIMUM_CONTEXTS must fit HANDLE_CONTEXT_BITS");
            if (!contexts.items)
            {
                pool_init(&contexts, allocator_default(), handle_type_t::process_context, MAXIMUM_CONTEXTS);
            }
            handle_t handle = pool_alloc(&contexts);
            if (!handle_is_valid(handle))
            {
                set_error("process::create: too many contexts (MAXIMUM_CONTEXTS = %u)", MAXIMUM_CONTEXTS);
                return {};
            }
            process_context_t *state = pool_get(&contexts, handle);
            state->self = {handle};
            state->context_id = handle_index(handle) + 1;
            state->allocator = description.allocator ? description.allocator : allocator_default();
            snprintf(state->name, sizeof(state->name), "%s", description.name ? description.name : "process");
            uint32_t capacity = description.maximum_processes ? minimum(description.maximum_processes, HANDLE_INDEX_MASK) : MAXIMUM_PROCESSES;
            // Asked: a pool refused would hand out no process, and every spawn would answer EAGAIN.
            if (!pool_init(&state->processes, state->allocator, handle_type_t::process, capacity, state->context_id))
            {
                set_error("process::create(%s): the room for its processes was refused", state->name);
                pool_release(&contexts, handle); // zeroes the slot: nothing else was made
                if (refused)
                {
                    *refused = true;
                }
                return {};
            }
            state->mutex = mutex_create();
            state->changed = condition_create();
            bool locks = state->mutex._sdl && state->changed._sdl;
            bool queued = locks && _queue_open(state); // says why itself when it cannot
            bool made = queued;
            if (made)
            {
                char thread_name[48];
                snprintf(thread_name, sizeof(thread_name), "%s processes", state->name);
                state->thread = thread_create(_thread_main, state, thread_name);
                made = is_valid(state->thread);
            }
            if (!made)
            {
                if (!locks || queued)
                {
                    set_error("process::create(%s): no mutex, condition or thread", state->name);
                }
                if (queued)
                {
                    _queue_close(state);
                }
                pyco::destroy(state->mutex);
                pyco::destroy(state->changed);
                pool_free(&state->processes);
                pool_release(&contexts, handle);
                return {};
            }
            return state->self;
        }

        void destroy(context_t context)
        {
            process_context_t *state = _context(context);
            if (!state)
            {
                return;
            }
            // Every group is killed, released or not and after its child's exit too - the app lets go
            // of everything it started; the thread hears each exit still to come, and ends once none
            // is left to hear.
            lock(state->mutex);
            state->stopping = true;
            for (uint32_t index = 0; index < state->processes.capacity; index++)
            {
                _process_slot_t *slot = &state->processes.items[index];
                if (slot->pid)
                {
                    _signal(state, slot, signal_t::kill);
                }
            }
            unlock(state->mutex);
            _queue_poke(state); // a thread with nothing running to hear is told to look
            thread_join(state->thread);
            // The thread is gone: what every slot still holds - the exits held, the streams and bytes
            // of children the app never released - let go, with no lock left to take.
            for (uint32_t index = 0; index < state->processes.capacity; index++)
            {
                _process_slot_t *slot = &state->processes.items[index];
                if (slot->pid && slot->exited)
                {
                    _reap(state, slot);
                }
                _pipes_let_go(state, slot);
            }
            _queue_close(state);
            pyco::destroy(state->mutex);
            pyco::destroy(state->changed);
            pool_free(&state->processes);
            pool_release(&contexts, context.handle); // zeroes the slot
        }

        bool is_valid(context_t context) { return _context(context) != nullptr; }

        // What no platform may start: no program, too many or a null argument, merged as input or
        // output, a terminal beside a stream of another mode. -> its words, or 0.
        static const char *_refused(const spawn_description_t &description)
        {
            if (!description.arguments || !description.argument_count || description.argument_count > MAXIMUM_ARGUMENTS || !description.arguments[0])
            {
                return "no program, or more than MAXIMUM_ARGUMENTS arguments";
            }
            for (uint32_t index = 0; index < description.argument_count; index++)
            {
                if (!description.arguments[index])
                {
                    return "an argument is null";
                }
            }
            if (description.input == stream_mode_t::merged || description.output == stream_mode_t::merged)
            {
                return "only error can be merged - into wherever output goes";
            }
            if (description.terminal && (description.input != stream_mode_t::null || description.output != stream_mode_t::null || description.error != stream_mode_t::null))
            {
                return "a terminal is all three streams - leave input, output and error null";
            }
            return nullptr;
        }

        process_t spawn(context_t context, const spawn_description_t &description, int32_t *system_error)
        {
            if (system_error)
            {
                *system_error = 0;
            }
            process_context_t *state = _context(context);
            const char *refused = state ? _refused(description) : "not a process context";
            if (refused)
            {
                set_error("process::spawn(%s): %s", description.arguments && description.argument_count && description.arguments[0] ? description.arguments[0] : "", refused);
                if (system_error)
                {
                    *system_error = EINVAL;
                }
                return {};
            }
            // The slot reserved under the lock; the platform builds what the child is given - the
            // environment, the program found on its PATH, its streams - without it, and takes it
            // around the start and the watch.
            lock(state->mutex);
            handle_t handle = pool_alloc(&state->processes);
            _process_slot_t *slot = handle_is_valid(handle) ? pool_get(&state->processes, handle) : nullptr;
            if (slot)
            {
                slot->streams[0].bound = slot->streams[1].bound = description.output_bytes ? description.output_bytes : OUTPUT_BUFFER_BYTES;
                slot->input.bound = description.input_bytes ? description.input_bytes : INPUT_QUEUE_BYTES;
                state->running++; // before the platform watches it: an exit it hears at once is counted off
            }
            unlock(state->mutex);
            uint32_t skipped = 0; // PATH entries passed over, said where nothing was found
            int32_t error = slot ? _spawn(state, handle, slot, description, &skipped) : EAGAIN;
            lock(state->mutex);
            if (slot && error)
            {
                state->running--;
                pool_release(&state->processes, handle);
                handle = INVALID_HANDLE;
            }
            else if (slot && description.timeout > 0.0 && !slot->exited)
            {
                slot->timeout_end = now() + description.timeout;
            }
            unlock(state->mutex);
            if (handle_is_valid(handle) && description.timeout > 0.0)
            {
                _queue_poke(state); // the thread sleeps until this deadline too
            }
            if (error)
            {
                if (error == ENOENT && skipped)
                {
                    set_error("process::spawn(%s): %s; %u empty or relative PATH %s not searched", description.arguments[0], strerror(error), skipped, skipped == 1 ? "entry was" : "entries were");
                }
                else
                {
                    set_error("process::spawn(%s): %s", description.arguments[0], error == EAGAIN ? "too many processes (maximum_processes)" : strerror(error));
                }
                if (system_error)
                {
                    *system_error = error;
                }
                return {};
            }
            return {handle};
        }

        char *find_program(allocator_t *allocator, const char *program, int32_t *system_error)
        {
            allocator = allocator ? allocator : allocator_default();
            char resolved[4096];
            uint32_t skipped = 0;
            int32_t error = program && program[0] ? _find_program(allocator, program, resolved, sizeof(resolved), &skipped) : ENOENT;
            char *found = error ? nullptr : string_duplicate(allocator, resolved);
            error = !error && !found ? ENOMEM : error;
            if (error)
            {
                const char *name = program ? program : "";
#if defined(_WIN32)
                bool named = !strchr(name, '/') && !strchr(name, '\\') && !(name[0] && name[1] == ':');
#else
                bool named = !strchr(name, '/');
#endif
                if (error == ENOMEM)
                {
                    set_error("process::find_program(%s): its room was refused", name);
                }
                else if (named && error == ENOENT && skipped)
                {
                    set_error("process::find_program: no `%s` found on PATH; %u empty or relative %s not searched", name, skipped, skipped == 1 ? "entry was" : "entries were");
                }
                else if (named && error == ENOENT)
                {
                    set_error("process::find_program: no `%s` found on PATH", name);
                }
                else
                {
                    set_error("process::find_program(%s): %s", name, error == EINVAL ? "a batch file, which is never started (CVE-2024-27980)" : strerror(error));
                }
            }
            if (system_error)
            {
                *system_error = error;
            }
            return found;
        }

        bool exited(context_t context, process_t process, exit_t *result)
        {
            process_context_t *state = _context(context);
            if (!state)
            {
                return false;
            }
            lock(state->mutex);
            _process_slot_t *slot = _held(state, process);
            bool ended = slot && slot->exited;
            if (ended && result)
            {
                *result = slot->ending;
            }
            unlock(state->mutex);
            return ended;
        }

        bool wait(context_t context, process_t process, float64_t seconds, exit_t *result)
        {
            process_context_t *state = _context(context);
            if (!state)
            {
                return false;
            }
            float64_t until = now() + maximum(seconds, 0.0);
            lock(state->mutex);
            _process_slot_t *slot = _held(state, process);
            while (slot && !slot->exited)
            {
                float64_t left = until - now();
                if (left <= 0.0)
                {
                    break;
                }
                pyco::wait(state->changed, state->mutex, (uint32_t)minimum(left * 1000.0 + 1.0, (float64_t)UINT32_MAX));
                slot = _held(state, process); // released by another thread while this one slept
            }
            bool ended = slot && slot->exited;
            if (ended && result)
            {
                *result = slot->ending;
            }
            unlock(state->mutex);
            return ended;
        }

        int32_t pid(context_t context, process_t process)
        {
            process_context_t *state = _context(context);
            if (!state)
            {
                return 0;
            }
            lock(state->mutex);
            _process_slot_t *slot = _held(state, process);
            int32_t answer = slot ? slot->pid : 0;
            unlock(state->mutex);
            return answer;
        }

        void release(context_t context, process_t process)
        {
            process_context_t *state = _context(context);
            if (!state)
            {
                return;
            }
            lock(state->mutex);
            _process_slot_t *slot = _held(state, process);
            if (slot)
            {
                _pipes_let_go(state, slot);           // nobody reads them now; a child still writing is being killed
                _signal(state, slot, signal_t::kill); // the whole group, after the child's exit too: the app lets go of everything it started
                slot->grace_end = 0.0;
            }
            if (slot && slot->exited)
            {
                _reap(state, slot);
                pool_release(&state->processes, process.handle);
            }
            else if (slot)
            {
                slot->released = true; // the thread reaps it and frees the slot once it has heard the exit
            }
            unlock(state->mutex);
        }

        bool signal(context_t context, process_t process, signal_t kind)
        {
            process_context_t *state = _context(context);
            if (!state)
            {
                return false;
            }
            lock(state->mutex);
            _process_slot_t *slot = _held(state, process);
            bool reached = slot && _signal(state, slot, kind);
            unlock(state->mutex);
            return reached;
        }

        // Terminated now - hung up, a terminal's child: an interactive shell ignores SIGTERM, and on
        // SIGHUP passes it to its jobs, in groups of their own only it can reach - and killed at the
        // grace's end, whatever of the group then lives. A group nothing of which took the first
        // needs no grace.
        void stop(context_t context, process_t process, float64_t grace)
        {
            process_context_t *state = _context(context);
            if (!state)
            {
                return;
            }
            bool sooner = false;
            lock(state->mutex);
            _process_slot_t *slot = _held(state, process);
            if (slot && _signal(state, slot, slot->terminal ? signal_t::hang_up : signal_t::terminate))
            {
                float64_t end = now() + (grace > 0.0 ? grace : STOP_GRACE_SECONDS);
                if (slot->grace_end == 0.0 || end < slot->grace_end) // a second stop never lengthens the grace
                {
                    slot->grace_end = end;
                    sooner = true;
                }
            }
            unlock(state->mutex);
            if (sooner)
            {
                _queue_poke(state);
            }
        }

        void set_stall_limit(context_t context, process_t process, float64_t seconds)
        {
            process_context_t *state = _context(context);
            if (!state)
            {
                return;
            }
            lock(state->mutex);
            _process_slot_t *slot = _held(state, process);
            bool armed = slot && !slot->exited;
            if (armed)
            {
                slot->stall_limit = maximum(seconds, 0.0);
                slot->stall_end = slot->stall_limit > 0.0 && !_held_back(*slot) ? now() + slot->stall_limit : 0.0;
                slot->stall_landed = _landed(*slot);
            }
            unlock(state->mutex);
            if (armed)
            {
                _queue_poke(state); // the thread sleeps until this deadline too, or no longer for the one cleared
            }
        }

        // A piped stream of a process the app holds, under the lock: null for one that is no pipe.
        static _stream_slot_t *_piped(_process_slot_t *slot, stream_t stream)
        {
            uint32_t index = stream == stream_t::error ? 1u : 0u;
            return slot && slot->streams[index].piped ? &slot->streams[index] : nullptr;
        }

        static bool _stream_at_end(const _stream_slot_t *stream) { return !stream || (stream->ended && stream->waiting.held == 0); }

        uint32_t read(context_t context, process_t process, stream_t stream, char *bytes, uint32_t capacity)
        {
            process_context_t *state = _context(context);
            if (!state || !bytes)
            {
                return 0;
            }
            lock(state->mutex);
            _process_slot_t *slot = _held(state, process);
            _stream_slot_t *piped = _piped(slot, stream);
            uint32_t taken = 0;
            bool resumed = false;
            while (piped && piped->waiting.first && taken < capacity)
            {
                _chunk_t *first = piped->waiting.first;
                uint32_t count = minimum(capacity - taken, first->end - first->begin);
                memcpy(bytes + taken, _chunk_bytes(first) + first->begin, count);
                first->begin += count;
                taken += count;
                if (first->begin == first->end)
                {
                    piped->waiting.first = first->next;
                    if (!piped->waiting.first)
                    {
                        piped->waiting.last = nullptr;
                    }
                    _chunk_free(state->allocator, first);
                }
            }
            if (piped)
            {
                piped->waiting.held -= taken;
                // **Reading again at a low watermark**: once a chunk's worth is free, never at any
                // byte taken, or a pipe at its bound read 4 KiB at a time is a disable and an enable
                // each time. Switched on from this thread, under the lock: the number is the slot's own.
                if (piped->open && !piped->reading && piped->bound - piped->waiting.held >= _chunk_size(*piped))
                {
                    _reading_on(state, process.handle, piped);
                    piped->reading = true;
                    resumed = slot->stall_limit > 0.0;
                }
            }
            unlock(state->mutex);
            if (resumed)
            {
                // A stall limit held while the stream waited starts again at the thread's turn - its clock is cleared -
                // and the thread may be asleep with no deadline: a child that wrote its bound exactly and then hung
                // would otherwise never be heard again.
                _queue_poke(state);
            }
            return taken;
        }

        uint32_t readable(context_t context, process_t process, stream_t stream)
        {
            process_context_t *state = _context(context);
            if (!state)
            {
                return 0;
            }
            lock(state->mutex);
            _stream_slot_t *piped = _piped(_held(state, process), stream);
            uint32_t held = piped ? piped->waiting.held : 0;
            unlock(state->mutex);
            return held;
        }

        bool at_end(context_t context, process_t process, stream_t stream)
        {
            process_context_t *state = _context(context);
            if (!state)
            {
                return true;
            }
            lock(state->mutex);
            bool ended = _stream_at_end(_piped(_held(state, process), stream));
            unlock(state->mutex);
            return ended;
        }

        // Bytes waiting on a piped stream, or every piped stream at its end - and never the child's
        // exit, which is wait's: an exit with a grandchild holding the pipe, or one stream ended and
        // the other silent, would answer at once each time and a reading loop spin.
        bool wait_output(context_t context, process_t process, float64_t seconds)
        {
            process_context_t *state = _context(context);
            if (!state)
            {
                return false;
            }
            float64_t until = now() + maximum(seconds, 0.0);
            lock(state->mutex);
            bool answered = false;
            for (;;)
            {
                _process_slot_t *slot = _held(state, process);
                const _stream_slot_t *output = _piped(slot, stream_t::output);
                const _stream_slot_t *error = _piped(slot, stream_t::error);
                bool waiting = (output && output->waiting.held) || (error && error->waiting.held);
                answered = !slot || waiting || (_stream_at_end(output) && _stream_at_end(error));
                float64_t left = until - now();
                if (answered || left <= 0.0)
                {
                    break;
                }
                pyco::wait(state->changed, state->mutex, (uint32_t)minimum(left * 1000.0 + 1.0, (float64_t)UINT32_MAX));
            }
            unlock(state->mutex);
            return answered;
        }

        bool write(context_t context, process_t process, string_t bytes, bool *refused_room)
        {
            if (refused_room)
            {
                *refused_room = false;
            }
            process_context_t *state = _context(context);
            if (!state)
            {
                return false;
            }
            lock(state->mutex);
            _process_slot_t *slot = _held(state, process);
            _input_slot_t *input = slot && slot->input.piped ? &slot->input : nullptr;
            const char *refused = !input                                             ? "its input is no pipe"
                                  : input->gone                                      ? "the child let go of its input"
                                  : !input->open || input->closing                   ? "its input is closed"
                                  : bytes.length > input->bound - input->queued.held ? "past input_bytes"
                                                                                     : nullptr;
            _chunk_t *chunk = !refused && bytes.length ? _chunk_make(state->allocator, bytes.length) : nullptr;
            if (!refused && bytes.length && !chunk)
            {
                refused = "the room for its bytes was refused"; // nothing queued
                if (refused_room)
                {
                    *refused_room = true;
                }
            }
            if (chunk)
            {
                memcpy(_chunk_bytes(chunk), bytes.data, bytes.length);
                chunk->end = bytes.length;
                _chunks_append(&input->queued, chunk);
                input->queued.held += bytes.length;
                if (!input->watching)
                {
                    _writing_on(state, process.handle, input);
                    input->watching = true;
                }
            }
            unlock(state->mutex);
            if (refused)
            {
                set_error("process::write: %s", refused);
            }
            return !refused;
        }

        bool refused(context_t context, process_t process, stream_t stream)
        {
            process_context_t *state = _context(context);
            if (!state || (uint32_t)stream >= 2)
            {
                return false;
            }
            lock(state->mutex);
            _process_slot_t *slot = _held(state, process);
            bool refused_room = slot && slot->streams[(uint32_t)stream].refused;
            unlock(state->mutex);
            return refused_room;
        }

        uint32_t writing(context_t context, process_t process)
        {
            process_context_t *state = _context(context);
            if (!state)
            {
                return 0;
            }
            lock(state->mutex);
            _process_slot_t *slot = _held(state, process);
            uint32_t queued = slot ? slot->input.queued.held : 0;
            unlock(state->mutex);
            return queued;
        }

        void close_input(context_t context, process_t process)
        {
            process_context_t *state = _context(context);
            if (!state)
            {
                return;
            }
            lock(state->mutex);
            _process_slot_t *slot = _held(state, process);
            if (slot && slot->terminal)
            {
                set_error("process::close_input: a terminal's input ends with its end-of-file character (^D at a line's start), written by the app - closing the master ends the terminal, not the input");
            }
            else if (slot && slot->input.open)
            {
                if (slot->input.queued.held)
                {
                    slot->input.closing = true; // the thread closes it after the last byte
                }
                else
                {
                    _input_close(state, &slot->input);
                }
            }
            unlock(state->mutex);
        }

        bool resize(context_t context, process_t process, const terminal_size_t &size)
        {
            process_context_t *state = _context(context);
            if (!state)
            {
                return false;
            }
            lock(state->mutex);
            _process_slot_t *slot = _held(state, process);
            bool resized = slot && slot->terminal && slot->streams[(uint32_t)stream_t::output].open && _resize(slot, size); // the system tells the program in front
            unlock(state->mutex);
            return resized;
        }
    } // namespace process
} // namespace pyco
