// jobs.cpp - worker threads, the job queue, wait groups, parallel_for and the
// main-thread queue. One bounded ring under a mutex plus a semaphore for idle workers;
// waiting threads help execute instead of parking, so nested waits never deadlock.

#include "internal.h"
#include <stdio.h>

namespace pyco
{
    namespace jobs
    {
        struct _job_entry_t
        {
            job_t job;
            wait_group_t *group;
        };

        struct jobs_context_t;

        struct _worker_t
        {
            jobs_context_t *state;
            uint32_t index; // 1-based; 0 is "not a worker of this context"
            SDL_Thread *thread;
            thread_temporary_t temporary;
            char name[64];
        };

        struct jobs_context_t
        {
            bool active;
            context_t self;
            uint32_t context_id;
            allocator_t *allocator;
            char name[32];
            uint32_t worker_count;
            _worker_t *workers;
            size_t temporary_arena_size;

            SDL_Mutex *queue_mutex;
            SDL_Semaphore *queue_semaphore; // one post per pushed job (capped at the worker count), one per worker at destroy
            _job_entry_t *queue;            // ring
            uint32_t queue_capacity;
            uint32_t queue_head;
            uint32_t queue_count;
            SDL_AtomicInt in_flight; // popped and not yet finished
            SDL_AtomicInt stopping;

            SDL_Mutex *main_mutex;
            job_t *main_queue; // ring
            uint32_t main_capacity;
            uint32_t main_head;
            uint32_t main_count;
            bool hooked;
        };

        static pool_t<jobs_context_t> contexts;
        static thread_local _worker_t *g_current_worker; // set for the lifetime of a worker thread

        static jobs_context_t *_context_slot(context_t context)
        {
            if (!contexts.items)
            {
                return nullptr;
            }
            return pool_get(&contexts, context.handle);
        }

        static uint32_t _worker_index(const jobs_context_t *state)
        {
            return g_current_worker && g_current_worker->state == state ? g_current_worker->index : 0;
        }

        // ---- queue -------------------------------------------------------------------

        static bool _push(jobs_context_t *state, const job_t *jobs_array, uint32_t count, wait_group_t *group)
        {
            if (group)
            {
                atomic_add(&group->_pending, (int32_t)count); // before the jobs are visible: no waiter sees an empty group early
            }
            SDL_LockMutex(state->queue_mutex);
            if (state->queue_count + count > state->queue_capacity)
            {
                uint32_t queued = state->queue_count;
                SDL_UnlockMutex(state->queue_mutex);
                if (group)
                {
                    atomic_add(&group->_pending, -(int32_t)count);
                }
                set_error("jobs::run(%s): queue full (%u queued + %u > capacity %u)", state->name, queued, count, state->queue_capacity);
                return false;
            }
            for (uint32_t job_index = 0; job_index < count; job_index++)
            {
                uint32_t slot = (state->queue_head + state->queue_count) % state->queue_capacity;
                state->queue[slot] = {jobs_array[job_index], group};
                state->queue_count++;
            }
            SDL_UnlockMutex(state->queue_mutex);
            uint32_t wake = count < state->worker_count ? count : state->worker_count;
            for (uint32_t wake_index = 0; wake_index < wake; wake_index++)
            {
                SDL_SignalSemaphore(state->queue_semaphore);
            }
            return true;
        }

        // Idle workers take the oldest job (fair); a thread helping inside wait() takes the
        // newest, which is most likely one of the children it just pushed. Oldest-first for
        // everyone turns a recursive fan-out breadth-first and fills the queue with every
        // level of the tree before any leaf runs.
        static bool _pop(jobs_context_t *state, _job_entry_t *entry, bool newest)
        {
            SDL_LockMutex(state->queue_mutex);
            if (!state->queue_count)
            {
                SDL_UnlockMutex(state->queue_mutex);
                return false;
            }
            if (newest)
            {
                *entry = state->queue[(state->queue_head + state->queue_count - 1) % state->queue_capacity];
            }
            else
            {
                *entry = state->queue[state->queue_head];
                state->queue_head = (state->queue_head + 1) % state->queue_capacity;
            }
            state->queue_count--;
            SDL_AddAtomicInt(&state->in_flight, 1);
            SDL_UnlockMutex(state->queue_mutex);
            return true;
        }

        // The group is touched exactly once after the job ran, and never again: a waiter may
        // free it the moment it reads zero.
        static void _execute(jobs_context_t *state, const _job_entry_t *entry, uint32_t worker_index)
        {
            entry->job.function(entry->job.user_data, worker_index);
            if (entry->group)
            {
                atomic_add(&entry->group->_pending, -1);
            }
            SDL_AddAtomicInt(&state->in_flight, -1);
        }

        static void _backoff(uint32_t *idle_iterations)
        {
            if (*idle_iterations < WAIT_SPIN_ITERATIONS)
            {
                thread_pause();
            }
            else if (*idle_iterations < WAIT_SPIN_ITERATIONS * 2)
            {
                thread_yield();
            }
            else
            {
                SDL_DelayNS((Uint64)WAIT_SLEEP_MICROSECONDS * 1000);
            }
            (*idle_iterations)++;
        }

        static int SDLCALL _worker_main(void *user_data)
        {
            _worker_t *worker = (_worker_t *)user_data;
            jobs_context_t *state = worker->state;
            g_current_worker = worker;
            _temporary_attach(&worker->temporary, state->allocator, state->temporary_arena_size);
            for (;;)
            {
                SDL_WaitSemaphore(state->queue_semaphore);
                if (SDL_GetAtomicInt(&state->stopping))
                {
                    break;
                }
                _job_entry_t entry;
                while (_pop(state, &entry, false))
                {
                    _execute(state, &entry, worker->index);
                    allocator_temporary_reset(); // top level only: a job that waits runs other jobs on top of its own scratch
#if !defined(PYCO_NO_GRAPHICS)
                    graphics::_flush_thread_uploads(); // resources the job created reach the GPU now, not at some later flush
#endif
                }
                _temporary_idle(); // the queue empty, about to sleep: an idle edge
            }
            _temporary_detach(&worker->temporary);
            g_current_worker = nullptr;
            return 0;
        }

        // ---- public: jobs --------------------------------------------------------------

        bool run(context_t jobs, job_t job, wait_group_t *group)
        {
            return run(jobs, &job, 1, group);
        }

        bool run(context_t jobs, const job_t *jobs_array, uint32_t count, wait_group_t *group)
        {
            jobs_context_t *state = _context_slot(jobs);
            if (!state)
            {
                set_error("jobs::run: invalid context");
                return false;
            }
            if (!count)
            {
                return true;
            }
            for (uint32_t job_index = 0; job_index < count; job_index++)
            {
                if (!jobs_array[job_index].function)
                {
                    set_error("jobs::run(%s): job %u has no function", state->name, job_index);
                    return false;
                }
            }
            return _push(state, jobs_array, count, group);
        }

        void wait(context_t jobs, wait_group_t *group)
        {
            if (!group)
            {
                return;
            }
            jobs_context_t *state = _context_slot(jobs);
            PYCO_ASSERT(state && "jobs::wait: invalid context");
            uint32_t worker_index = state ? _worker_index(state) : 0;
            uint32_t idle_iterations = 0;
            while (atomic_load(&group->_pending) > 0)
            {
                _job_entry_t entry;
                if (state && _pop(state, &entry, true))
                {
                    _execute(state, &entry, worker_index);
                    idle_iterations = 0;
                    continue;
                }
                _backoff(&idle_iterations);
            }
        }

        bool is_done(const wait_group_t *group)
        {
            return !group || atomic_load(&group->_pending) <= 0;
        }

        int32_t pending(const wait_group_t *group)
        {
            return group ? atomic_load(&group->_pending) : 0;
        }

        struct _range_job_t
        {
            range_function_t function;
            void *user_data;
            uint32_t begin;
            uint32_t end;
        };

        static void _range_job(void *user_data, uint32_t worker_index)
        {
            _range_job_t *range = (_range_job_t *)user_data;
            range->function(range->user_data, range->begin, range->end, worker_index);
        }

        void parallel_for(context_t jobs, uint32_t count, uint32_t batch_size, range_function_t function, void *user_data)
        {
            if (!count || !function)
            {
                return;
            }
            if (!batch_size)
            {
                batch_size = 1;
            }
            jobs_context_t *state = _context_slot(jobs);
            uint32_t batch_count = (count + batch_size - 1) / batch_size;
            if (!state || batch_count == 1)
            {
                function(user_data, 0, count, state ? _worker_index(state) : 0);
                return;
            }

            // Payloads on the stack when they fit, from the context's allocator otherwise
            // (any thread may call this; allocator_temporary() is not available on all of them).
            constexpr uint32_t STACK_BATCHES = 32;
            _range_job_t stack_ranges[STACK_BATCHES];
            job_t stack_jobs[STACK_BATCHES];
            _range_job_t *ranges = stack_ranges;
            job_t *job_array = stack_jobs;
            bool heap = batch_count > STACK_BATCHES;
            if (heap)
            {
                ranges = allocate_array<_range_job_t>(state->allocator, batch_count);
                job_array = allocate_array<job_t>(state->allocator, batch_count);
            }
            for (uint32_t batch_index = 0; batch_index < batch_count; batch_index++)
            {
                uint32_t begin = batch_index * batch_size;
                uint32_t end = begin + batch_size < count ? begin + batch_size : count;
                ranges[batch_index] = {function, user_data, begin, end};
                job_array[batch_index] = {_range_job, &ranges[batch_index]};
            }

            wait_group_t group = {};
            if (_push(state, job_array, batch_count, &group))
            {
                wait(jobs, &group);
            }
            else
            {
                log_debug("jobs::parallel_for(%s): queue full, running %u batch(es) on the calling thread", state->name, batch_count);
                uint32_t worker_index = _worker_index(state);
                for (uint32_t batch_index = 0; batch_index < batch_count; batch_index++)
                {
                    function(user_data, ranges[batch_index].begin, ranges[batch_index].end, worker_index);
                }
            }
            if (heap)
            {
                free(state->allocator, ranges, sizeof(_range_job_t) * batch_count);
                free(state->allocator, job_array, sizeof(job_t) * batch_count);
            }
        }

        // ---- public: main-thread queue -----------------------------------------------

        bool run_on_main(context_t jobs, job_t job)
        {
            jobs_context_t *state = _context_slot(jobs);
            if (!state)
            {
                set_error("jobs::run_on_main: invalid context");
                return false;
            }
            if (!job.function)
            {
                set_error("jobs::run_on_main(%s): job has no function", state->name);
                return false;
            }
            SDL_LockMutex(state->main_mutex);
            if (state->main_count >= state->main_capacity)
            {
                SDL_UnlockMutex(state->main_mutex);
                set_error("jobs::run_on_main(%s): main-thread queue full (capacity %u)", state->name, state->main_capacity);
                return false;
            }
            state->main_queue[(state->main_head + state->main_count) % state->main_capacity] = job;
            state->main_count++;
            SDL_UnlockMutex(state->main_mutex);
            // The job is where the loop's next turn will find it: a loop that is asleep is
            // woken for it. After the mutex is let go - the wake takes no lock, and its caller
            // holds none of this context's while it runs.
            application::_wake();
            return true;
        }

        // What was queued for the main thread when the drain began, run on the calling thread; true where anything
        // ran. **A job queued while the drain runs is the next drain's**, as an event pushed while the
        // loop tells its batch is the next iteration's: a main-thread job that queues another - a chunk of work
        // handing on the next chunk, or itself - would otherwise hold the main thread for as long as it keeps
        // queuing, frames and all. run_on_main's wake turns the loop for it.
        static bool _run_main_jobs(jobs_context_t *state)
        {
            uint32_t worker_index = _worker_index(state);
            SDL_LockMutex(state->main_mutex);
            uint32_t queued = state->main_count;
            SDL_UnlockMutex(state->main_mutex);
            bool ran = false;
            for (uint32_t taken = 0; taken < queued; taken++)
            {
                SDL_LockMutex(state->main_mutex);
                if (!state->main_count)
                {
                    SDL_UnlockMutex(state->main_mutex); // another thread's update took them meanwhile
                    break;
                }
                job_t job = state->main_queue[state->main_head];
                state->main_head = (state->main_head + 1) % state->main_capacity;
                state->main_count--;
                SDL_UnlockMutex(state->main_mutex); // run outside the lock: the job may queue more
                job.function(job.user_data, worker_index);
                ran = true;
            }
            return ran;
        }

        void update(context_t jobs)
        {
            jobs_context_t *state = _context_slot(jobs);
            if (state)
            {
                _run_main_jobs(state);
            }
        }

        uint32_t main_pending(context_t jobs)
        {
            jobs_context_t *state = _context_slot(jobs);
            if (!state)
            {
                return 0;
            }
            SDL_LockMutex(state->main_mutex);
            uint32_t count = state->main_count;
            SDL_UnlockMutex(state->main_mutex);
            return count;
        }

        // The loop's turn. A job run on the main thread is the app's own code handed something
        // by a worker - a result, a picture decoded - and which of them change what is drawn the
        // library cannot know: the iteration that ran one is followed by a frame. One that ran
        // none says nothing, and a loop that waits for a reason draws nothing for it.
        static void _update_hook(void *user_data)
        {
            jobs_context_t *state = (jobs_context_t *)user_data;
            if (_run_main_jobs(state))
            {
                application::_frame_wanted();
            }
        }

        // ---- public: context -----------------------------------------------------------

        static void _free_state(jobs_context_t *state)
        {
            if (state->queue_mutex)
            {
                SDL_DestroyMutex(state->queue_mutex);
            }
            if (state->main_mutex)
            {
                SDL_DestroyMutex(state->main_mutex);
            }
            if (state->queue_semaphore)
            {
                SDL_DestroySemaphore(state->queue_semaphore);
            }
            free(state->allocator, state->queue, sizeof(_job_entry_t) * state->queue_capacity);
            free(state->allocator, state->main_queue, sizeof(job_t) * state->main_capacity);
            free(state->allocator, state->workers, sizeof(_worker_t) * state->worker_count);
        }

        context_t create(const description_t &description)
        {
            static_assert(MAXIMUM_CONTEXTS <= HANDLE_MAXIMUM_CONTEXTS, "jobs::MAXIMUM_CONTEXTS must fit HANDLE_CONTEXT_BITS");
            allocator_t *allocator = description.allocator ? description.allocator : allocator_default();
            if (!contexts.items)
            {
                pool_init(&contexts, allocator_default(), handle_type_t::jobs_context, MAXIMUM_CONTEXTS);
            }
            handle_t handle = pool_alloc(&contexts);
            if (!handle_is_valid(handle))
            {
                set_error("jobs::create: too many contexts (MAXIMUM_CONTEXTS = %u)", MAXIMUM_CONTEXTS);
                return {};
            }
            jobs_context_t *state = pool_get(&contexts, handle);
            state->self = {handle};
            state->context_id = handle_index(handle) + 1;
            state->allocator = allocator;
            snprintf(state->name, sizeof(state->name), "%s", description.name ? description.name : "jobs");

            uint32_t cores = processor_count();
            uint32_t worker_count = description.worker_count ? description.worker_count : (cores > 1 ? cores - 1 : 1);
            if (worker_count > MAXIMUM_WORKERS)
            {
                log_warn("jobs::create(%s): %u workers requested, clamped to MAXIMUM_WORKERS = %u", state->name, worker_count, MAXIMUM_WORKERS);
                worker_count = MAXIMUM_WORKERS;
            }
            state->worker_count = worker_count;
            state->temporary_arena_size = description.temporary_arena_size ? description.temporary_arena_size : TEMPORARY_ARENA_BLOCK_SIZE;
            state->queue_capacity = description.queue_capacity ? description.queue_capacity : QUEUE_CAPACITY;
            state->main_capacity = description.main_queue_capacity ? description.main_queue_capacity : MAIN_QUEUE_CAPACITY;
            state->queue = allocate_array<_job_entry_t>(allocator, state->queue_capacity);
            state->main_queue = allocate_array<job_t>(allocator, state->main_capacity);
            state->workers = allocate_array<_worker_t>(allocator, worker_count);
            state->queue_mutex = SDL_CreateMutex();
            state->main_mutex = SDL_CreateMutex();
            state->queue_semaphore = SDL_CreateSemaphore(0);
            if (!state->queue_mutex || !state->main_mutex || !state->queue_semaphore)
            {
                set_error("jobs::create(%s): %s", state->name, SDL_GetError());
                _free_state(state);
                pool_release(&contexts, handle);
                return {};
            }
            state->active = true;
            for (uint32_t worker_index = 0; worker_index < worker_count; worker_index++)
            {
                _worker_t *worker = &state->workers[worker_index];
                worker->state = state;
                worker->index = worker_index + 1;
                snprintf(worker->name, sizeof(worker->name), "%s %u", state->name, worker->index);
                worker->thread = _thread_start(_worker_main, worker->name, worker);
                if (!worker->thread)
                {
                    set_error("jobs::create(%s): SDL_CreateThread failed for worker %u: %s", state->name, worker->index, SDL_GetError());
                    destroy(state->self);
                    return {};
                }
            }
            state->hooked = application::_add_hook(_update_hook, state);
            if (!state->hooked)
            {
                log_debug("jobs: no application; call jobs::update() yourself");
            }
            log_info("jobs: context %u \"%s\", %u worker(s), queue %u, main queue %u", state->context_id, state->name, worker_count, state->queue_capacity, state->main_capacity);
            return {handle};
        }

        void destroy(context_t jobs)
        {
            jobs_context_t *state = _context_slot(jobs);
            if (!state)
            {
                return;
            }
            PYCO_ASSERT(!(g_current_worker && g_current_worker->state == state) && "jobs::destroy from one of the context's own workers");
            if (state->hooked)
            {
                application::_remove_hook(state);
            }

            // Queued jobs are executed, not dropped (they may own memory); this thread helps.
            uint32_t worker_index = _worker_index(state);
            uint32_t idle_iterations = 0;
            for (;;)
            {
                _job_entry_t entry;
                if (_pop(state, &entry, false))
                {
                    _execute(state, &entry, worker_index);
                    idle_iterations = 0;
                    continue;
                }
                SDL_LockMutex(state->queue_mutex);
                bool drained = state->queue_count == 0 && SDL_GetAtomicInt(&state->in_flight) == 0;
                SDL_UnlockMutex(state->queue_mutex);
                if (drained)
                {
                    break;
                }
                _backoff(&idle_iterations);
            }

            SDL_SetAtomicInt(&state->stopping, 1);
            for (uint32_t worker_slot = 0; worker_slot < state->worker_count; worker_slot++)
            {
                if (state->workers[worker_slot].thread)
                {
                    SDL_SignalSemaphore(state->queue_semaphore);
                }
            }
            for (uint32_t worker_slot = 0; worker_slot < state->worker_count; worker_slot++)
            {
                if (state->workers[worker_slot].thread)
                {
                    SDL_WaitThread(state->workers[worker_slot].thread, nullptr);
                }
            }
            // Deliver what the jobs handed to the main thread, and what those queued in turn: nothing queued is
            // dropped, a job owning what it carries.
            while (_run_main_jobs(state))
            {
            }
            log_debug("jobs: destroy context %u \"%s\"", state->context_id, state->name);
            _free_state(state);
            pool_release(&contexts, jobs.handle); // zeroes the slot
        }

        bool is_valid(context_t jobs)
        {
            return _context_slot(jobs) != nullptr;
        }

        uint32_t worker_count(context_t jobs)
        {
            jobs_context_t *state = _context_slot(jobs);
            return state ? state->worker_count : 0;
        }
    } // namespace jobs
} // namespace pyco
