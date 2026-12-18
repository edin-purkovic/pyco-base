# Threads and jobs

`pyco::jobs` runs work on worker threads: asset decoding, shader compilation, bulk
processing. The primitives it is built on (`thread_t`, `mutex_t`, `condition_t`,
`semaphore_t`, atomics) are in core and usable on their own. Everything is SDL-free at
the header level; `jobs.cpp` and `core/threads.cpp` wrap SDL threads, mutexes, semaphores and
atomics.

## The model

- **A worker's stack is pyco base's word, not the platform's**: every thread pyco base starts - a jobs
  worker, `thread_create`'s - is given `THREAD_STACK_BYTES` (1 MiB, pyco_base_config.h). The platforms differ: a new
  thread gets 512 KiB on macOS, the executable's 1 MiB by default on Windows, the stack's limit on Linux. A depth a
  file's bytes drive is bounded against it - the shader compiler's `MAXIMUM_NESTING_DEPTH` takes at most three quarters
  of it in every build, measured (the sanitizers' deepest). **A thread pyco base did not start needs at least
  `THREAD_STACK_BYTES` to compile a shader**: the main thread - 8 MiB on macOS, but the executable's default 1 MiB on
  Windows - and any thread an app starts itself rather than through `thread_create` (512 KiB on macOS). The bound holds
  on such a thread only while it has that much.

- **A context owns its workers.** `jobs::create({.worker_count, .name, .allocator})`
  starts the threads (`worker_count` 0 -> logical cores - 1); `jobs::destroy` executes
  what is still queued, waits for jobs in flight, delivers the main-thread queue and joins.
  Create one context per kind of work instead of a priority scheme: a `compute` pool with
  most of the cores and an `io` pool with two workers for jobs that block on disk.
- **A job is a function and a pointer.** `job_t { function, user_data }`; the callback is
  `void (*)(void *user_data, uint32_t worker_index)`. The pointee must outlive the job:
  a struct the caller keeps, an element of a request array, or a heap block the job
  itself (or its main-thread continuation) frees.
- **Wait groups count what is still pending.** `wait_group_t` is a caller-owned atomic
  counter; `= {}` is "nothing pending". `run(jobs, job, &group)` increments it before the
  job is visible to any worker, the worker decrements it as the last thing it does with
  that job, `wait(jobs, &group)` returns when it reads zero. `is_done` / `pending` poll it
  from the frame loop. The group must outlive the jobs that count on it; a stack group is
  fine as long as `wait` is called before the frame returns.
- **Waiting helps, it never parks.** `wait` and `parallel_for` execute other jobs until
  the group is empty, on whatever thread calls them. That is why a job can wait inside a
  job on every worker at once without deadlock, and why the main thread counts as a
  worker: it is `worker_index` 0. A helping thread takes the *newest* queued job (most
  likely a child it just pushed) while idle workers take the oldest; oldest-first for
  everyone expands recursive fan-outs breadth-first and fills the queue with every level
  of the tree before a single leaf runs.
- **`parallel_for(jobs, count, batch_size, function, user_data)`** splits `[0, count)` into
  batches, runs them across the workers and the calling thread, and returns when all are
  done. The range callback is `void (*)(void *user_data, uint32_t begin, uint32_t end,
  uint32_t worker_index)`.
- **`run_on_main` delivers to the main thread.** `ui`, `application`, `audio` and the
  window side of `graphics` (`begin_frame`, `begin_window`) stay main-thread-only; a job that
  produces something for them queues a continuation with `run_on_main(jobs, job)`. Resources,
  uploads and `graphics::commands_t` are worker-safe (see `graphics.md`, "Commands"): a job
  creates its texture and records its pass itself, and only the bookkeeping goes to main. Every iteration of application's loop (`poll()`, `run`) runs the queue of every
  context (an `application` hook, registered by `create`); without an application, or
  when the context was created before `application::init`, call `jobs::update(jobs)`
  yourself. An update runs what was queued when it began: **a job queued from a main-thread job runs at the next
  iteration**, so a continuation that hands on the next chunk of its work, or queues itself, lets the frames
  come between. `main_pending(jobs)` counts what is waiting. A loop that is at rest (`application::pacing_t::on_demand`) is woken
  for it: the continuation runs in the turn that follows, not at the next event - and **the iteration that ran one is
  followed by a frame**, the library not knowing which results change what is drawn. What the continuation put in
  `allocator_temporary()` is standing for that frame. It runs before the frame is counted, so it reads the last
  frame's `frame_index()` and `delta_time()`; and a `request_frame` it makes is put down by that frame - a frame
  that wants another asks from the frame.
- **The queues are bounded.** `QUEUE_CAPACITY` and `MAIN_QUEUE_CAPACITY` (config, per
  context override in `description_t`). `run` and `run_on_main` return false with
  `error()` set when full; nothing grows silently. `parallel_for` on a full queue runs its
  batches on the calling thread.
- **`worker_index`** is 1..`worker_count` on the context's own workers and 0 on every other
  thread that executes its jobs (the main thread helping, a worker of another context
  inside a wait). If several such threads help at once they share index 0, so per-index
  accumulators are exact for workers and approximate for 0.

## What may be called from a worker

| worker-safe | main thread only |
|---|---|
| `allocator_default`, the tracking allocator (unless `no_lock`), arenas you own, `allocator_temporary()` (see below) | `application::*` (windows, events, input, clipboard, cursors) |
| logging, `error()` / `set_error` (per thread), `random`, math, strings, containers you own | `graphics::begin_frame / end_frame / begin_window / end_window / screenshot / claim / release / set_present_mode`, `graphics::create / destroy` |
| `graphics::make_* / destroy / update / copy_texture / blit_texture / generate_mipmaps / flush` (per-thread staging; implicit uploads are submitted when the top-level job ends), `graphics::begin_commands / submit` and every recording call on your own commands, `read_texture / read_buffer` | |
| `filesystem::read / read_text / write / exists / list / glob / make_directory / remove / rename / copy`, path helpers, `file_t` IO on files not shared between threads | `ui::*`, `audio::*` |
| `shaders::compile` (pure; give it a real allocator when the result travels) | `filesystem` dialogs and watchers, `jobs::create / destroy` |
| `jobs::run / run_on_main / wait / parallel_for / is_done / pending`, the threading primitives | `jobs::update` when you want delivery on the main thread (it runs on whatever thread calls it) |

## Temporary memory is per thread

`allocator_temporary()` is one arena per thread:

- main thread: the per-frame arena, rewound by every iteration of application's loop as before - or, for a host with
  a loop of its own and no application, by its own `allocator_temporary_reset()` once per iteration;
- a jobs worker: the worker's own arena, rewound after every *top-level* job (a job that
  waits and thereby runs other jobs keeps its scratch until it returns), which gives back what its jobs have stopped
  needing - and when its queue runs dry, about to sleep, it closes its window of rewinds early, so one huge
  job's scratch goes back at the worker's second idle after it rather than after many more jobs;
- a `thread_create()` thread: an arena that lives until the thread function returns and
  is never rewound - fine for a short thread, use your own `arena_t` for a long loop;
- any other thread: asserts.

Rule: **temporary memory on a worker lives for one job.** Anything a job hands back - to a
wait group's owner, to `run_on_main` - comes from a real allocator.

## Threading primitives

`thread_create(function, user_data, name)` (the name shows in the debugger) /
`thread_join` / `thread_detach`; `thread_id()`, `is_main_thread()` (the thread that
called `application::init`, or the first thread that asked), `processor_count()`,
`now()` (monotonic seconds, any thread - `application::time()` is the frame's time),
`thread_sleep`, `thread_yield`, `thread_pause`.

`mutex_t` (`mutex_create`, `lock` / `try_lock` / `unlock`), `condition_t`
(`condition_create`, `wait(condition, mutex[, timeout])`, `signal`, `broadcast`),
`semaphore_t` (`semaphore_create(initial)`, `wait` / `try_wait` / `wait(timeout)`, `post`,
`value`). All are `destroy`ed, all are zero-valid: a zero mutex locks as a no-op, a zero
semaphore never blocks.

`atomic_int32_t`, `atomic_int64_t`, `atomic_pointer_t` with `atomic_load / store / add
(returns the previous value) / exchange / compare_exchange`, sequentially consistent.
Function calls, not inline builtins - for coordination, not for the inner loop of a
`parallel_for` batch.

## Patterns

Fire and forget with a main-thread continuation (decode on a worker, upload on main):

```cpp
struct texture_load_t { jobs::context_t jobs; graphics::context_t gpu; char *path; image_t image; graphics::texture_t *target; };

static void _upload(void *user_data, uint32_t)
{
    texture_load_t *load = (texture_load_t *)user_data;
    *load->target = graphics::make_texture(load->gpu, {.width = load->image.width, .height = load->image.height, .data = load->image.pixels, .data_size = load->image.width * load->image.height * 4});
    image_free(&load->image);
    free(allocator_default(), load->path);
    free(allocator_default(), load, sizeof(*load));
}

static void _decode(void *user_data, uint32_t)
{
    texture_load_t *load = (texture_load_t *)user_data;
    image_load(&load->image, allocator_default(), load->path);
    jobs::run_on_main(load->jobs, {_upload, load});
}

texture_load_t *load = allocate_struct<texture_load_t>(allocator_default());
*load = {io, gpu, string_duplicate(allocator_default(), path), {}, &texture};
jobs::run(io, {_decode, load});
```

A batch polled from the frame loop:

```cpp
jobs::wait_group_t loading = {};
jobs::run(io, batch, count, &loading);
...
if (jobs::is_done(&loading)) { ... }
```

Dependencies without a graph - a job that waits on its children (helps while it waits):

```cpp
static void _build(void *user_data, uint32_t)
{
    jobs::wait_group_t children = {};
    jobs::run(jobs, child_jobs, child_count, &children);
    jobs::wait(jobs, &children); // safe on every worker at once
    ... // continue with the results
}
```

## Verification

- `pyco-base-tests` covers the primitives, `parallel_for`, nested waits on every worker
  (4 workers and 1), the wait backoff path, main-thread delivery order, the per-worker
  scratch arena, a full queue, `destroy` with queued jobs, and 8 producer threads
  hammering `run` - under the tracking allocator.
- `cmake --preset tsan && cmake -P tests/tsan/check.cmake` is the thread sanitizer's gate: it
  builds with ThreadSanitizer at `-O1`, runs the `pyco-tsan-probe` canary first - a race on
  purpose on a struct its owner reads by name, which is how a caller waits on a job's `user_data`
  or a wait group, and which the sanitizer stops seeing at `-O0` - and only once both of the
  probe's races are reported does it believe `pyco-base-tests`, which must report nothing
  (docs/building.md, under the presets).
- `jobs --selftest` runs the blur and the streamed loads headlessly; `jobs --screenshot
  out.png`, `jobs --track-memory --close-after N` as in `cube`.
- `variants` compiles a whole variant set with one job per variant (`shaders::compile_variants`
  takes a jobs context).
- `hot_reload_jobs` compiles on a worker and reloads the shader in place through `run_on_main`;
  the log line for a reload reports the frame time before the swap. `hot_reload` is the
  same on the main thread, for comparison.
