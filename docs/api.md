# API reference (by module)

Everything below is declared in `pyco_base/pyco_base.h` inside `namespace pyco`. Modules are
nested namespaces: `pyco::application`, `pyco::filesystem`, `pyco::document`, `pyco::nodes`,
`pyco::diagram`, `pyco::shapes`, `pyco::text`, `pyco::graphics`, `pyco::ui` (with `pyco::ui::game`),
`pyco::audio`, `pyco::jobs`, `pyco::process`; `pyco::shaders` and `pyco::svg` are in their own headers and
libraries (the last two sections). This is a map, not a copy of the header - the header's comments are the
source of truth for parameters. Examples assume `using namespace pyco;`.

## Types and macros

- Integers: the `<stdint.h>` names (`uint32_t`, `int64_t`, ...), `size_t`, `ptrdiff_t`.
- `float32_t` / `float64_t` - the only two type aliases pyco base defines.
- Every enum is an `enum class name_t : uint32_t` whose value 0 is the default.
- Macros (the only prefixed names): `PYCO_ASSERT(expression)` (compiled out when
  `ASSERTS_ENABLED` is false; traps on failure), `PYCO_COUNT_OF(array)`,
  `PYCO_UNUSED(x)`.
- `PYCO_ADDRESS_SANITIZED` / `PYCO_THREAD_SANITIZED`: defined, with no value, where the compiler
  instruments the code for that sanitizer, and not defined anywhere else - asked `#if defined(...)`. They reach an app's
  code when it links pyco-base under `PYCO_ADDRESS_SANITIZER` / `PYCO_THREAD_SANITIZER`; the CMake side (the
  `pyco-sanitizer` and `pyco-sanitizer-options` targets, `pyco_sanitizer_ignore`) is in docs/building.md.

## core (`pyco::`)

**Log / error**
- `log_level_t { debug, info, warn, error }`.
- `log_debug/info/warn/error(format, ...)`, `log(level, format, ...)`, `log_variadic`, `log_level_name(level)`.
  Every message (pyco base's and SDL's own) is formatted once and fanned out to the console
  (SDL's default output) and every sink, under a lock. `log_set_minimum_level(level)` /
  `log_minimum_level()` (debug in debug builds, info otherwise); `log_set_console(bool)`.
- Sinks: `log_sink_t { write(user_data, level, message), user_data }`, `log_add_sink(sink)` (up to
  `MAXIMUM_LOG_SINKS`), `log_remove_sink(user_data)`. A sink must not log.
  - File: `log_file_sink(&file)` over a `filesystem::file_t` the caller opened (write or append) and keeps
    alive; writes `[HH:MM:SS.mmm] [level] message`, flushed on warn / error. Remove the sink, then close the file.
  - Ring: `log_ring_t`, `log_ring_init(&ring, allocator, byte_capacity, record_capacity)`, `log_ring_free`,
    `log_ring_clear`, `log_ring_sink(&ring)`. Any thread logs into it and any thread reads it: it has a lock of its own,
    and **a read is a snapshot** - `log_ring_snapshot(&ring, allocator)`, the records and their bytes copied in one go
    under that lock (the frame's temporary allocator, in practice), then `log_ring_count(&snapshot)`,
    `log_ring_get(&snapshot, index, &level, &message)` (index 0 is the oldest; the message lives as long as the
    snapshot), `log_ring_sequence(&snapshot)` (records ever written: compare two to notice new ones), and
    `log_ring_snapshot_free`. A console that shows another thread's lines wakes the loop from a sink of its own: the
    ring's write through `log_ring_sink`, then `application::wake()` (`examples/diagnostics`).
- `set_assert_handler(handler, user_data)` replaces what a failed `PYCO_ASSERT` does (default: log + trap);
  returning from a custom handler continues execution. SDL's assertions reach it too, marked `SDL: ...`, after
  pyco base has said them in the log; the program goes on after it, and `SDL_ASSERT` in the environment outranks it
  (`graphics.md`, Context and windows). `assert_fail(expression, file, line)` is what the macro calls
  on a failure - the handler where one is set, else the failure logged and a trap - public because the macro expands
  in the caller's code.
- `error()` - last error message (thread-local). `set_error(format, ...)` also logs it.
- `relay_error(message)` - `error()` set to a failure another thread logged as it failed, and nothing logged: a job's
  refusal handed to the thread that asks for its result (`ui::code_reload`), logged once. Null is `""`; a longer message
  is cut at `LOG_BUFFER_SIZE`.

**Handles**
- `handle_t { uint64_t value }` - index | type | generation, low to high; generation 0 is reserved, so an all-zero
  handle is always invalid. The widths are config's: `HANDLE_INDEX_BITS` (26), `HANDLE_TYPE_BITS` (10) and
  `HANDLE_GENERATION_BITS` (28), summing to 64. The top `HANDLE_CONTEXT_BITS` (4) of the generation name the context
  that owns the resource and the rest, `HANDLE_COUNTER_BITS`, count; `HANDLE_MAXIMUM_CONTEXTS` (15) is how many ids
  that leaves, 0 meaning no context. The layout's masks and shifts are `HANDLE_INDEX_MASK`, `HANDLE_TYPE_MASK`,
  `HANDLE_GENERATION_MASK`, `HANDLE_COUNTER_MASK`, `HANDLE_TYPE_SHIFT` and `HANDLE_GENERATION_SHIFT`.
- `handle_type_t { none, buffer, texture, sampler, shader, pipeline, sound, sound_instance, audio_bus, compute_pipeline, window, graphics_context, audio_context, ui_context, watcher, watch, file, jobs_context, commands, records, ui_builder, text_context, text_face, gamepad, node, process_context, process, user = 64 }` - user code's types start at `user`.
- `handle_make/index/type/generation/is_valid/equals`, `handle_context(handle)` (the owning context's id, the
  generation's top bits), `INVALID_HANDLE`.

**Allocators**
- `allocator_t { allocate, reallocate, free, user_data }` - function-pointer vtable.
- `allocator_default()`, `allocator_temporary()` - the latter is one arena per thread: per frame on the main thread
  (rewound by every iteration of application's loop - `poll()`, `run`), per job on a jobs worker, per thread on a `thread_create` thread; see `docs/jobs.md`.
  `allocator_temporary_reset()` rewinds the calling thread's, its blocks kept and every pointer from it
  invalid: application's iteration and a jobs worker call it, so never inside application's loop or a job; **a host with
  a loop of its own** - a ui context made with no application - calls it once per iteration, after its last use of that
  iteration's scratch and before its frames, never between a group's frames, or every frame's scratch is kept.
- `arena_fill_released()`: **every arena fills what it releases**, for a program's own test runs alone - its
  suite, its selftest. Each rewind writes 0xDD over the bytes it releases and each trim over the block it frees, so a
  pointer kept past a rewind reads 0xDD and fails where it reads, not an old string that happened to stay. Off by
  default; it takes no argument, so it can only turn the fill on, and nothing turns it off. **It is no attack vector, by
  construction**: only code turns it on - pyco base reads no environment variable, argument, file
  or setting for it; it is asked once, first in main, before any thread pyco base makes (`thread_create`, a jobs
  context's workers) and before the program's own - a call after one is the caller's mistake, refused, false and said;
  it writes a fixed byte inside the bounds an arena has already released, changing no size, bound or pointer and adding
  no read; and it lowers exposure rather than raising it, as a debug heap's fill does - a stale read finds 0xDD, not
  what was there. True once on. pyco base's own runners ask it first in main and fail if it is refused.
- `allocate / reallocate / free / allocate_zeroed`, `allocate_array<T>(allocator, count)`,
  `allocate_struct<T>(allocator)`, `align_up(value, alignment)`.
- `arena_t { backing, first, current, block_size, total_allocated, need_this_window, need_last_window, window_rewinds,
  idle_closed }` over a chain of `arena_block_t { next, size, used }`, each block's data following its header:
  `arena_init(&arena, backing, block_size)`, `arena_free` (releases every block), `arena_reset` (rewinds, and **gives
  back what it has stopped using**: it keeps the larger of the need - the blocks a rewind put something in -
  of the window of `ARENA_TRIM_WINDOW` rewinds under way and the one before, and once it holds more than
  `ARENA_TRIM_FACTOR` times that and `ARENA_TRIM_MINIMUM` more it gives back whole blocks down to it - any
  block nothing was put in since the last rewind, never the first - so a steady loop frees and allocates nothing, and one
  unusual frame's blocks go back within two windows; every arena, the threads' scratch among them, and a thread's idle
  edge - application's wait with nothing owed, a jobs worker on an empty queue - closes its scratch's window early,
  once an idle), `arena_allocate(&arena, size, alignment = DEFAULT_ALIGNMENT)` (null where the backing refuses a
  block, the arena as it was), `arena_allocator(&arena)` adapter. **A shrink is in place**: the adapter's
  `reallocate` to a size no larger, the block aligned as asked, answers the same pointer - nothing moved, nothing asked
  of the backing, nothing refused; where it is the arena's last allocation its tail goes back to the arena (the next
  allocation takes it, and `arena_fill_released` fills it), any other's stays the arena's until the rewind. A growth
  is a fresh allocation and a copy, as before.
- Noting: `noted_allocator_t { backing, refused }` wraps any allocator (null: the default), `noted_allocator(&noted)`
  adapter: every call passed through, `refused` set true when one answers null and never cleared - a read wrapped whole
  in it tells a refused room from a value that did not read, every door under it keeping its shape (
  `document::load` tells its file's read so). One thread's at a time, as the allocator it wraps.
- Tracking: `tracking_allocator_t` wraps any allocator. `tracking_init(&tracking, tracking_description_t{backing,
  no_records, no_backtrace, no_scribble, no_lock})`, `tracking_allocator(&tracking)` adapter,
  `tracking_stats(&tracking)` -> `tracking_stats_t { live_count/bytes, peak_count/bytes, total_count/bytes,
  frame_count/bytes/frees, canary_failures, unknown_frees }`, `tracking_next_frame` (resets the `frame_*` counters),
  `tracking_set_scope(&tracking, "graphics")` tags subsequent allocations, `tracking_check` verifies every
  live block's canaries, `tracking_report(&tracking, level, maximum_entries)` lists live blocks largest
  first with scope and the call stack that allocated them (one `at` line per frame, symbolicated where
  the platform can; `TRACKING_BACKTRACE_FRAMES` deep, off with `no_backtrace`), `tracking_free` reports
  leaks and drops the table. Blocks are scribbled 0xCD on allocate / 0xDD on free with 8-byte canaries
  on both sides. The stack starts inside pyco base's `allocate` wrapper when that is not inlined - read
  down to the first frame outside the allocator layer. The live blocks are `tracking_allocator_t::table`, a `map_t`
  of `tracking_record_t { pointer, raw, size, raw_size, alignment, scope, sequence, frames, frame_count }` - `pointer`
  the block handed out and `raw` the backing allocation, `frames` innermost first with the allocator layer already
  dropped, `frame_count` 0 where capture is off or the platform has none.

**Threads** (see `docs/jobs.md`)
- `thread_t`: `thread_create(function, user_data, name)` (`int32_t (*)(void *user_data)`), `thread_join` (returns the
  result), `thread_detach`, `is_valid`. `thread_id()`, `is_main_thread()`, `processor_count()`, `now()` (monotonic
  seconds, any thread), `thread_sleep(milliseconds)`, `thread_yield()`, `thread_pause()`.
- `mutex_t`: `mutex_create`, `destroy`, `lock`, `try_lock`, `unlock`. `condition_t`: `condition_create`, `destroy`,
  `wait(condition, mutex)`, `wait(condition, mutex, timeout_milliseconds)`, `signal`, `broadcast`. `semaphore_t`:
  `semaphore_create(initial)`, `destroy`, `wait`, `try_wait`, `wait(semaphore, timeout_milliseconds)`, `post`, `value`.
  All zero-valid: a zero handle is a no-op.
- `atomic_int32_t / atomic_int64_t / atomic_pointer_t`: `atomic_load`, `atomic_store`, `atomic_add` (previous value),
  `atomic_exchange`, `atomic_compare_exchange(atomic, expected, desired)`; sequentially consistent.

**Strings / hashing**
- `string_t { data, length }`, `string(c_string)` (for text pyco base or the app made: past `STRING_MAXIMUM_LENGTH`,
  `UINT32_MAX - 1`, an assert), `string_from(text, size_t length, &out, maximum = STRING_MAXIMUM_LENGTH)` (text
  another program handed over, made a `string_t` only within what one holds - false and said past it),
  `string_to_comment(text, size_t length, before, out, capacity)` (bytes from elsewhere made a `//` **line** comment's
  text, one byte for one into the caller's room: every byte under 0x20, 0x7f and `\` written `?`, and a `?` after a `?`
  - `before` the byte written just before - written `_`, so no line end, splice or `??/` trigraph; `*/` is left as it is,
  so it is no rule for a block comment; false and nothing written when `capacity` is under `length + 1`),
  `string_equals`, `string_duplicate(allocator, c_string)`,
  `string_format(allocator, format, ...)`, `string_format_variadic` - each made at its length, and null with nothing
  written when the allocator refuses.

**Hashing** (fixed algorithms, fixed results everywhere and forever: values go into files and case labels)
- Identifiers, `constexpr`: `hash_fnv1a_64(text)` / `(text, length)`, `hash_fnv1a_32(...)`, and the runtime
  `(const void *, size)` overloads; `hash_text(text)` is the identity hash (FNV-1a 64) - a literal folds at compile
  time (`constexpr uint64_t SAVE = hash_text("save")`, `case hash_text("save"):`) and equals the runtime value of the
  same characters. `hash_mix(uint64_t)` (splitmix64 finaliser), `hash_combine(seed, value)` (ordered composite keys).
- Bulk data: `hash_xxhash_64(data, size, seed = 0)` (XXH64), `hash_wyhash_64(data, size, seed = 0)` (wyhash final
  v4.3, default secret).
- Integrity: `hash_crc32(data, size, previous = 0)` (IEEE, zip / PNG; pass the previous value to continue),
  `hash_sha256(data, size) -> sha256_t { bytes[32] }`.
- Streaming: `hash_function_t { fnv1a_64, fnv1a_32, xxhash_64, wyhash_64, crc32, sha256 }`,
  `hash_begin(function, seed = 0) -> hasher_t` (a value, zero-valid: `= {}` is an fnv1a_64 hasher),
  `hash_update(&hasher, data, size)` any number of times, `hash_end(&hasher) -> digest_t { bytes[32], size }` in the
  canonical byte order; `digest_uint32` / `digest_uint64` / `digest_equals` / `digest_hex(digest, out, out_size)`.
  Same digests as the one-shot calls. `filesystem::hash_file(function, path, &digest, seed = 0)` streams a file.
- `hash_key(key)` / `key_equals(first, second)` - overload these for custom map key types (`map_t` hashes through
  `hash_key`; strings through `hash_text`).

**Random** (PCG32; a zero-initialised `random_t` is the sequence of seed 0)
- `random_t`, `random_seed(&random, seed, stream)`, `random_uint32/uint64/float` (`[0, 1)`),
  `random_range(&random, minimum, maximum)` (float `[min, max)`, int32 `[min, max]` unbiased),
  `random_chance(&random, probability)`, `random_unit_vector2/3`, `random_in_unit_sphere`,
  `random_shuffle(&random, items, count)`.
- Stateless: `random_hash_uint32(index, seed)`, `random_hash_float(index, seed)`.

**Containers** (trivially-copyable elements only)
**Strings**
- `string_to_float64(text, &value, &end = 0)` / `string_to_float32`: decimal text to a
  number in the C locale, whatever the process locale is, and without touching the global
  one. Parse every number that came out of a file through these - plain `strtod` / `atof`
  read the locale, so `1.5` is 1 under a German or French one. Both round correctly, to the
  nearest value and a tie to the even one, whatever rounding mode the thread has set: a float32
  is read from the text once, never as a double cast down - that rounds twice, and
  `1.0000000596046447753906250000001`, just past the midpoint between 1 and the next float, would
  come out as 1. A decimal's first 19 significant digits decide it by Eisel-Lemire (Lemire 2021;
  without fallback, Mushtak and Lemire 2023), in core's own arithmetic; a longer decimal they do
  not decide - it lies between two that round apart, which is rare - and hexadecimal, inf and nan
  go to the platform's strtod in the C locale, with round-to-nearest set around it when the
  thread's mode is another. A decimal of any length - a JSON number may be millions of digits -
  costs its scan: past 769 significant digits (114 for a float) strtod is handed the first of
  them, the exponent set for those left out, and a sticky `1` when any left out is not zero,
  which rounds as every digit would (fast_float's bound). Three platforms' strtods cost three
  different things on a long text; this is the same on all of them.
- `float64_to_string(buffer, size, value, decimals)` / `float32_to_string`: the way back,
  `decimals` places after a '.', never the locale's separator. Returns the length written.
  Anything a person can type back in - a field, a property row, a file - round-trips through
  this pair rather than through `snprintf`.
- `int64_to_string(buffer, size, value)` / `uint64_to_string`: an integer's decimal digits, a
  `-` first when negative - a digit loop, which the `.pdoc` writer and `pyco_json.h`'s both call;
  `snprintf` costs a dozen times more. Returns the length written, like `snprintf`, truncation
  included; 21 bytes always hold one.
- `float64_to_round_trip_string(buffer, size, value)` / `float32_to_round_trip_string`: the text
  a data file writes - the shortest decimal that reads back to exactly `value` through the reader
  of its own type, the nearest to `value` when two are that short, a tie to the even one (`0.1` is
  `0.1`, a float32's `0.1` is `0.1`), laid out as `%.Pg` lays it out with P its digit count but at
  least 15 (6 for a float32), in the C locale; nan, inf and -inf as those words. The digits are
  Giulietti's Schubfach. The `.pdoc` writer and `pyco_json.h`'s both call it, so the two formats
  spell a number alike. Returns the length written, like `snprintf`; 64 bytes always hold it.

**Civil date and time** (`date_time_t`, `weekday_t`) - what a calendar shows, not a point on
a monotonic clock. Proleptic Gregorian, its own arithmetic, no leap seconds.
- `date_time_t { year, month, day, hour, minute, second, nanosecond }`, month and day
  **1-based**. **Zero is "no date"**: `date_time_t{}` has month 0 and `date_time_valid()`
  says so - a field with no value, a range with no end and an unset preference are all that
  zero. Built with `date(y, m, d)` / `date_time(y, m, d, h, mi, s = 0)`.
- Parts: `date_time_valid`, `is_leap_year`, `days_in_month`, `day_of_week` (Sunday = 0),
  `day_of_year`, `iso_week_of_year(value, &iso_year = 0)` - ISO 8601, so the first days of
  January can be week 52 or 53 of the *previous* week-numbering year, which is what
  `iso_year` is for.
- Order: `date_time_compare` (an unset date sorts before every real one, so a list holding
  some sorts without special-casing them), `date_time_same_day`.
- Epoch: `date_time_to_epoch` / `date_time_from_epoch`, nanoseconds since 1970-01-01 UTC -
  the unit `filesystem_entry_t` already carries. Days-from-civil arithmetic, never `mktime`
  or `localtime`, which read the process locale and the TZ database. `date_time_to_epoch` answers false for an
  instant int64 nanoseconds cannot hold (before 1677-09-21, after 2262-04-11); `date_time_add_*` answer the value as it
  was for a result past those instants or past an `int32_t` year.
- `add_checked(first, second, &sum)` and `multiply_checked(first, second, &product)`: an int64 sum or product where it
  fits, false and the out value untouched where it would overflow - asked by bounds first, never evaluated, no compiler
  builtin.
- Arithmetic: `date_time_add_days`, `add_months`, `add_years`, `add_seconds`,
  `days_between`. **Months and years clamp the day**: 31 January + 1 month is 28/29
  February, 29 February + 1 year is 28 February - what a month-stepping calendar header has
  to do, and an overflowing version would silently walk the date past every short month.
- Clock (the only three that ask the OS, through SDL): `date_time_now` (UTC),
  `date_time_now_local`, `date_time_local_offset` (seconds east of UTC), `date_time_today`.
- Text: `date_time_to_string(buffer, size, value, format, names = nullptr)` /
  `date_time_from_string(text, format, &value, names = nullptr)` with an **explicit**
  pattern, never the OS locale - `YYYY YY MM M MMM MMMM DD D ddd dddd HH H hh h mm m ss s
  fff A a`, anything else copied through, `'…'` a literal. `fff` is milliseconds, and a run of `f` of another width is
  the same milliseconds padded to it (`ffff` writes `0123`), read back as such: past 999 is no fraction of a second, and
  is refused. Parsing takes one digit where the
  pattern asks for two, matches names case-insensitively, and returns false without touching
  the value when the text is not a real date. `date_time_names_t` / `date_time_names_english()`
  supply the month and weekday names; an app that is not English passes its own rather than
  the library shipping a locale database.

- `list_t<T>`: `list_init free reserve reserve_more push push_zeroed push_reserved insert insert_reserved pop last
  remove_swap remove_ordered resize truncate shrink clear`. **A list refuses as its allocator does**: `list_reserve` and `list_resize` answer false and
  `list_push` and `list_push_zeroed` null, with the list as it was - its data, capacity, length and values - and still
  usable. `list_init`'s capacity is a hint: refused, it leaves a zero list. `list_push`'s answer may be let go, since a
  refused push writes nothing; an answer written through, or a reserve before a write into `data`, is asked. **Room
  already had**: `list_push_reserved(list) -> T &`, a zeroed slot in room the caller reserved, so there is no
  refusal to answer; past the room it stops in every build - `PYCO_ASSERT`, then a trap whatever the assert handler or
  `ASSERTS_ENABLED`. **An insert**: `list_insert(list, index, value) -> T *` (`index` 0..length), the room had before
  anything moves - null, with the list as it was, when refused, so as `list_push`'s its answer may be let go; `value`
  may be one of the list's own; **New** `list_insert_reserved(list, index, value) -> T &` is an insert
  into room the caller reserved, as `list_push_reserved` is a push - it never grows, and past the room or past the
  length it stops in every build. **A shrink**: `list_truncate(list, length)`, never longer than the list
  - nothing is allocated, so nothing is refused; past the length it stops in every build as `list_push_reserved` does.
  A shrink is never written as a `list_resize`, whose answer says a growth may have been refused. **No door wraps a
  length**: a full list at `UINT32_MAX` entries refuses `list_push`, `list_push_zeroed` and
  `list_insert` (null, nothing touched), and **New** `list_reserve_more(list, count) -> bool` is room for `count` past
  the length, the sum made in 64 bits - false past `UINT32_MAX` or refused, the list as it was; it is what
  `list_reserve(list, list->length + count)`, which wraps before the door sees it, is written as. **An index past the
  length stops in every build** as `list_push_reserved` does: `list_insert`'s past the length, `list_remove_swap`'s and
  `list_remove_ordered`'s at or past it, `list_insert_reserved`'s past it or past the room, and `list_pop` on an empty
  list. **New** **`list_shrink(list) ->
  bool`**: the capacity made the length, for a list that has stopped growing - an empty list's block freed (the list as
  after `= {}` but for its allocator), a list at its capacity asking nothing, else one reallocate to the length;
  refused, false with the list as it was and nothing said, since a shrink not had is room kept and nothing lost (its
  answer may be let go). It may move the block, so every pointer into the list is stale after it, as after a growth.
  What comes back is the allocator's: the default's realloc gives the tail back to the system (past 16-byte alignment a
  fresh block, the old freed); the tracking allocator with records a fresh block, the old freed; an arena, the
  temporary one among them, shrinks in place - its last allocation's tail back to the arena, otherwise nothing, and
  nothing taken.
- `map_t<K,V> { keys, values, states, capacity, length, tombstones, allocator }` (`capacity` a power of two, a state a
  byte per slot: `MAP_SLOT_EMPTY`, `MAP_SLOT_USED`, `MAP_SLOT_TOMB`): `map_init free clear reserve set get has remove
  next` (open addressing, tombstones; keys through `key_equals` / `hash_key`, overloaded for your own). A probe stops
  only at an empty slot, so tombstones count against the load: `map_set` rehashes at the capacity the *live* entries
  need - usually the one the table already has - and grows only when the live set has outgrown it. A table that
  churns therefore never fills with tombstones and never spins. Refused the room to grow, `map_reserve` answers false
  and `map_set` null, the map as it was.
- `pool_t<T>`: `pool_init free alloc get release` - fixed capacity, hands out `handle_t`. `pool_init` answers false
  when its arrays are refused, leaving a zero pool that hands out nothing.

**Math** (`vector2_t vector3_t vector4_t quaternion_t matrix4_t rectangle_t color_t`)
- Scalars: `minimum maximum clamp interpolate radians degrees`, `PI TAU`, and the factors `radians` and `degrees`
  multiply by, `DEGREES_TO_RADIANS` / `RADIANS_TO_DEGREES`. **`clamp`'s answer is inside its bounds for any value**:
  a NaN is answered as `low`, an infinity as its end, -0 inside [0, 1] stays -0, and an integer is
  clamped as before. **`minimum` and `maximum` answer a NaN by operand order** (`first < second ? first : second`):
  a door whose meaning needs a finite number asks `isfinite` itself rather than lean on either.
- **`float_to_integer(value, low, high, &out)`: a float made an integer for any value**: a NaN answers
  false and leaves `out` as it was; anything else, an infinity included, is held to `[low, high]` and then truncated
  toward zero, so a value past the range is the bound on its side. The bounds lie within +-2^53, where a double holds
  every integer (asserted). It converts and does not round: a caller that means to round rounds first (`floor(value +
  0.5)`, `round`, `ceil`). Converting a NaN or an out-of-range float with a cast is undefined behaviour; this is the door
  pyco base's own conversions take, and a component or an app's own control has the same one.
- vector2/3/4: `add subtract multiply scale negate dot cross length normalize interpolate`, `vector4_xyz`.
  `vector2_interpolate` / `vector3_interpolate` and `color_interpolate` are the straight lines
  animation is built out of; none of them clamps, so a curve that overshoots passes its endpoint.
- matrix4 (column-major, `elements[column * 4 + row]`): `identity at set multiply
  multiply_vector4 transform_point transform_direction transpose inverse translate scale
  rotate rotate_x/y/z perspective orthographic look_at`. Projections are left-handed, depth 0..1.
  Inline for a sweep: `matrix4_compose(position, rotation, scale)` - what
  `translate(position) * to_matrix4(rotation) * scale(scale)` gives, written out - and
  `matrix4_multiply_affine(first, second)`, the product of two matrices whose bottom row is `0 0 0 1`
  (not checked; written so). Equal to the general path within the last bits a fused multiply-add moves.
- quaternion: `identity from_axis_angle from_euler to_euler multiply normalize slerp rotate to_matrix4`.
  `quaternion_from_euler(radians)` turns about z first, then x, then y - a roll, a pitch, a yaw, Unity's order - so
  `from_euler({0, a, 0})` is `from_axis_angle({0, 1, 0}, a)`. `quaternion_to_euler(rotation)` takes
  them back, x in [-pi/2, pi/2] and y, z in (-pi, pi]; at a pole z is 0 and y carries both, and whatever z it
  answers, y makes the turn again with it. The input is normalised first; zero answers zeros.
- color: `color(r,g,b,a)`, `color_rgb8(r,g,b,a)`, `color_from_hex(text, &value)` /
  `color_to_hex(buffer, size, color, alpha = false)`: the hex a color is written and pasted
  as - `#rgb`, `#rgba`, `#rrggbb`, `#rrggbbaa`, either case, the hash optional. A form that
  is not one of those leaves the value untouched and returns false, so a half-typed field
  keeps what it had. The named colors, `rgb()` and `hsl()` are a stylesheet's and live in
  the svg front end. `color_from_hsv` / `color_to_hsv` and `color_from_hsl` / `color_to_hsl`
  are the two ends of the same cone: hue 0..360 wraps, the other two are 0..1 and clamp, and
  a grey has hue 0. HSV is a picker's own square; HSL is how CSS writes a color down and
  where a tint and a shade of one live either side of lightness 0.5. `color_space_t { srgb, linear, oklab }`,
  `color_to_linear` / `color_from_linear`, `color_to_oklab` / `color_from_oklab` and
  `color_interpolate(first, second, amount, space)` - premultiplied in every space - and the gradient run
  (`gradient_t`, below under ui's authoring).
- Operators (the one sanctioned exception): vectors get `+ - * /` (componentwise `*`,
  scalar `* /`), unary `-`, compound forms, `== !=`; `quaternion * quaternion`,
  `quaternion * vector3` (rotate); `matrix4 * matrix4`, `matrix4 * vector4`; colors `+ *`.

**Image**
- `image_t { width, height, pixels (RGBA8), allocator }`.
- `image_load(&image, allocator, path, refused = nullptr)` (PNG/BMP), `image_decode(&image, allocator, bytes, size,
  refused = nullptr)` (PNG/BMP from memory, any thread: a color font's bitmaps), `image_save_png(image, path)`,
  `image_free`. A load or a decode whose pixels the allocator refuses is false + error(), the image empty;
  **`*refused`**, when asked, says a false was that refusal rather than bytes it cannot read, in the
  pattern of `utf16_to_utf8`'s `replaced` - so a cache asks it again rather than keeping "unreadable" as the answer.
- `image_thumbnail(source, size, allocator, &out)` - a picture scaled to fit a `size` x `size` square with its
  aspect kept: its longer side is `size`, and the output is that picture and **not a padded square** (centring it in
  a tile is the tile's drawing). **Never enlarged** - a source already inside the square is copied as it is.
  Averaged in **linear light with the alpha premultiplied**: a grid of black and white pixels comes out 188 and not
  128, and a transparent edge does not darken what is beside it. RGBA8 in and out; false for an empty source, and
  false + error() for pixels the allocator refuses.
- `rectangle_fit(size, inside)` (constexpr, beside the vector functions) - a size fitted inside a rectangle with its
  aspect kept, centred: the one definition of where a picture stands in a box, for what draws it and for what asks
  where it was drawn. It scales up as well as down; a size with no area fills the rectangle.

## shapes

2D paths, stroking and anti-aliased rasterising into an 8-bit coverage mask. No color and
no backend: the vector layer under the icon runtime, usable on its own. Full notes in
`shapes.md`.

- Paths: `path_t { commands, points, refused }`, `path_init free clear`; `move_to line_to
  quadratic_to cubic_to arc_to close`; `add_rectangle add_rounded_rectangle add_ellipse
  add_circle`; `is_empty current_point bounds` (`bounds_t`, tight - curve extrema solved
  for). `command_t { move, line, quadratic, cubic, close }`. `arc_to` takes SVG's endpoint
  form and folds it into cubics as it is added. **A builder's refusal is asked once, on the path**:
  each command has its own room and all its points' first and writes whole or not at all, so the two lists are
  always in step; a refused one sets `refused`, and nothing more is written until `path_clear` or `path_init` - a
  refused path is a whole prefix of the one asked for. `fill`, `stroke` and `encode` refuse a refused path (false,
  said), as whoever uses one asks `refused` there. `fill`, `stroke` and `rasterize` have every room before their first
  write: false, the mask as it was. `figure_add` answers null for the paint cap or a refused room, nothing added; `encode`
  has its whole room first: false, the bytes as they were.
- Transforms: `transform_t { a b c d e f }` (SVG's `matrix(...)`), `transform_identity
  translate scale rotate multiply` (`multiply(first, second)` applies `first` then
  `second`), `transform_point transform_direction transform_magnitude`.
- Stroking: `stroke_t { width, cap_t, join_t, miter_limit }`, `cap_t { butt, round,
  square }`, `join_t { miter, round, bevel }`; `stroke_to_path(&outline, path, stroke,
  tolerance)` expands a stroke into the outline that covers it.
- Rasterising: `mask_t { width, height, coverage, allocator }`, `mask_init clear free`;
  `fill(&mask, path, transform, fill_rule_t, scratch = 0)` and `stroke(&mask, path,
  transform, stroke_t, scratch = 0)`. `fill_rule_t { nonzero, even_odd }`. Both compose
  with `max()` and clip to the mask; `scratch` 0 means `allocator_temporary()`.
- Figures: `figure_t { size, paths, path_paints, paints, allocator }` - one drawing, paint
  per path. `paint_t { paint_kind_t kind, fill_rule_t rule, stroke_t stroke, color_t
  color }`, `paint_kind_t { fill, stroke }`; `figure_init free clear`, `figure_add(&figure,
  paint)` returns the path to build into (identical paints share a slot,
  `MAXIMUM_FIGURE_PAINTS` = 255). `rasterize(&mask, figure, transform, scratch = 0)`,
  `fit(figure, width, height)` for the transform that centres a figure in a mask.
- Sets: `figure_set_t { data, size, offsets, names, count }` - a view over baked data,
  nothing owned, `= {}` valid. `decode(&figure, set, index)`, `figure_size(set, index, &size)`
  (the viewBox from the head of the figure's own bytes, no decode - a symbol sized every frame
  for nothing), `find(set, name, &index)` (a
  miss is false and leaves `error()` alone), `name(set, index)`. `offsets` has count + 1
  entries; `names` is sorted, so `find` is a binary search. This is what a generated icon
  header is.
- Baked format: `encode(&bytes, figure)` / `decode(&figure, bytes, size)`,
  `FIGURE_FORMAT_VERSION`. Little-endian, coordinates 16-bit over a per-figure scale; this
  is what `pyco-svgc` writes into a header and the icon runtime reads back.
- Surfaces: `surface_t { width, height, pixels, allocator }` (RGBA8, straight alpha, `= {}`
  empty); `surface_init(&surface, allocator, width, height)`, `surface_clear(&surface,
  color)`, `surface_free(&surface)`; `composite(&surface, mask, color, origin)` (coverage
  times color, source over), `composite_gradient(&surface, mask, gradient, kind, start, end,
  origin)` (a run of stops, each pixel through `gradient_position` and `gradient_evaluate` at its
  centre) and `composite_gradient(&surface, mask, from, to, start, end, origin)` (the two-color
  linear form, which is that with `gradient_two`); `blit(&surface, source, source_rectangle, destination, blit_options_t { tint,
  transform, tile, repeat, nearest, coverage, coverage_origin, premultiplied })` (`premultiplied`: the source's color
  already carries its alpha, as a text atlas's color page does) - bilinear (or nearest),
  never sampling outside the source rectangle. What the ui's software renderer is made of;
  see shapes.md "Surfaces". `draw(&surface, figure, transform, current_color = white, scratch = 0)`: a figure in
  its own paints, each path filled (its rule kept) or stroked and composited source over in the figure's order, a
  `currentColor` path in `current_color` times the paint's alpha. A surface's pixels are an `image_t`'s:
  `image_t image = {surface.width, surface.height, surface.pixels, surface.allocator}` shares them.

## filesystem

Process-wide and stateless. Paths are UTF-8 with `/` separators; OS results are normalised to `/`.

**A refused allocation is a failure like any other**: every function answers it as it answers its
failures - null, `{}`, false or 0 - with `error()` saying the room was refused, and nothing written through null. A
question that answers "nothing" quietly (`canonical_path`, `interrupted_save`, `is_symbolic_link`) never answers a
refusal that way: it says it. `list` and `glob` are whole or not at all, the caller's list untouched by a failure. A
dialog's answer is every chosen path or none (0 paths, "cancelled or failed"). `path_join`, `path_normalize` and
`path_with_extension` answer null + `error()` on a refused room, the one failure they have. A walk refused a room on
any thread answers `walk_state_t::failed` from then on, after the entries it already handed over; a match that could
not be made answers `refused`, never "no rule matched".

- Types: `path_kind_t { none, file, directory, other }`, `path_info_t { kind, size, modified_time, changed_time,
  created_time }` (nanoseconds since the epoch; `changed_time` the last change of the content or of anything about the
  file, `created_time` its birth where the platform keeps one - macOS, Windows, Linux's statx - and 0 where it does not;
  never POSIX's change time), `entry_t { name, kind, size, modified_time }`.
- **Stamps**: `file_identity_t { device, file_low, file_high }` (POSIX st_dev and st_ino; Windows the
  volume serial and the 128-bit file id) and `file_stamp_t { identity, size, modified_time, changed_time, created_time
  }`, what a file is at one moment; `stamp(path, &out)` (links followed; false with no `error()` where nothing is
  there), `stamp(file, &out)` (an open handle's own file - a `replace` handle's staging file),
  `stamps_equal(first, second)` (identity, size and both times, **equality and never order**: a modification time can
  be set backwards, and the change time cannot, on POSIX). `read` and `read_text` take a last `file_stamp_t *stamp`,
  the stamp of the descriptor they read, taken before its first byte; `commit(file, &stamp)` the stamp of what the
  save left at the path, from its own descriptor - after a rename the staging file's, which took the path and the
  change time the rename gave it. Windows: written and not run; its commit stamps the path just after.
  `commit(file, &stamp, &check)`: a `commit_check_t { unchanged(user_data, target), user_data }` asked after the staging
  file is written and synced and just before it takes the path - in place, before anything is overwritten; false
  refuses the save, the staged write dropped, the reason in `error()`.
- Whole files: `read(allocator, path, &data, &size, maximum = 0)` (one allocation of `size + 1`, 0-terminated; a
  `maximum` is what the reader holds, and a file past it is refused from its size before anything is allocated or read,
  `error()` naming both), `read_text(allocator, path, &length, maximum = 0)`,
  `read_beneath(allocator, root, name, &data, &size, maximum = 0, &failure = null)` (a file a stranger's file names -
  a list line, an atlas's image, a repository's setting - read as `read` reads, but `name` relative with no empty and no
  `..` part, opened from the root's own handle **through no link in any part**, and a regular file alone, asked of what
  was opened; a link on the way, a FIFO, a device or a folder is refused without its open waiting, `error()` saying
  which. `root` is opened as given. Linux's half asks openat2, a kernel without it refused; the Linux and Windows halves
  are written and not compiled here. **Why it did not read**, where `failure` is asked: `read_failure_t { none,
  missing, link, not_regular, too_large, denied, refused_room, bad_name, failed }`. A fact of the tree - missing (a file
  where a folder is named too), link, not_regular, too_large, denied - is then a quiet answer, `error()` untouched and
  nothing logged; a fault - refused_room, bad_name, failed - is said and logged as well. Unasked, every one is said),
  `read_beneath_head(allocator, root, name, head, &data, &size, &file_size = null, &failure = null)` (its first `head`
  bytes, opened by `read_beneath`'s own open - what a walker sniffs to tell text from binary before it reads a file
  whole: one allocation of the bytes read + 1, never more than the file holds; a file longer than the head is no
  failure and never `too_large`, `file_size` its whole size from the open handle, so `file_size > size` says it was cut;
  a file that shrank before the read `failed`, as a short read; a head of 0 refused, `failed`), `write(path, data, size)`, `write_text(path, text)` - each a **save**, below,
  for a regular file or a path still to be made; a FIFO, a device or a socket is written as it is - and
  `append_text(path, text)`.
- File handles (`file_t`, a `handle_t` over a registry of `MAXIMUM_OPEN_FILES`; a closed handle and every
  copy of it fail the generation check): `open(path, file_mode_t { read, write, append, read_write, replace, create },
  &cause = nullptr) -> file_t`,
  `close(file)`, `is_open(file)`, `read(file, buffer, size)` (bytes read, short at the end), `write(file, data, size)`
  (bytes written), `write_text(file, text)`, `seek(file, offset, seek_origin_t { begin, current, end })`,
  `position(file)`, `size(file)`, `flush(file)`, `commit(file, &stamp = nullptr)`. Reads and writes on one file are not serialised across
  threads. `write` is "create or truncate" and **not a save**: a log or an export, never a file a person owns.
- **An exclusive create**: `open(path, file_mode_t::create, &cause)` makes a new empty file and is refused where
  anything is at the name - a file, a folder, a symbolic link whether or not it leads anywhere (none is followed at
  the last name). The check and the make are one system call (POSIX `O_CREAT | O_EXCL`; Windows `CREATE_NEW`, written
  and not compiled here), so a file another hand made between a look and the create is never emptied: what "New File"
  wants, where a look and then `write` would truncate. `open_cause_t { none, exists, missing, permission, other }`
  lets an app tell "something is already there" from the rest; `create` fills every cause, and the other modes, whose
  streams are SDL's and keep no errno, say `other` on any failure. Write and seek only.
- **A save replaces a file's content and nothing else about it**. `open(path, file_mode_t::replace)` writes
  to a staging file, `.<name>.<8 hex>.pyco~` beside the file the path names (every link followed, as open(2) follows
  them; a link to nothing has its target made where its directory is). The path is untouched until `commit(file)`,
  which closes the handle in every outcome - false + `error()` naming the step, the path as it was; `close` without a
  commit cancels the save. What the file is stays as it was: the link and its target, the mode, owner and group, the
  ACL, the extended attributes and the creation date, and for a file with more than one name, the file under every
  name. The commit is one of two:
  - **by rename**, atomic: the staging file is given the file's metadata (not `COPYFILE_METADATA`, whose
    `COPYFILE_STAT` would carry the old modification time), synced, renamed over it, and the directory synced. A
    crash leaves the whole old content or the whole new. It is a new file to the OS: its inode, another process's
    open descriptors and its `flock` locks are the old file's;
  - **in place**, recoverable, where a rename would change what the file is - a second hard link, an owner or a
    group this process cannot give (found by giving it), a directory that refuses the staging file (which then goes
    under `preferences_path("pyco", "saves")`), a mount point. The old content is copied aside and synced, the file
    overwritten and synced, the copy removed; a failure writes the copy back. **A crash leaves the copy**,
    `.<name>.<8 hex>.pyco-old~`: `interrupted_save(allocator, path)` names one (null, quietly, when there is none, or
    while a save in another process holds it), and `discard_interrupted_save(path)` removes it. Nothing else does.
  Refused by name: a locked or immutable file, a read-only one, one this process cannot read, a directory, a missing
  directory, a loop of links. "Saved" means on the disk - `F_FULLFSYNC` on macOS, about 9 ms a save, 19 at worst - so an
  autosave belongs on a worker. A save moves the modification and change times and nothing a person sees. Each save's
  files are held under `flock` for the handle's life, and the next save of a name removes the leftovers of a crash it
  can lock without waiting. Linux: the extended attributes carry the ACL, and an `EPERM` on `security.*` is let pass
  (written and not compiled here). Windows: `ReplaceFileW`, no save in place and no copy, written and unverified.
- On disk: `exists`, `info(path, &info)`, `make_directory` (with parents), `remove` (a file, an empty
  directory, or a symbolic link as itself), `remove_recursive`, `rename` (the OS's one-volume rename, which **replaces**
  a file there - what a save by rename wants; a person's move is `move`), `list(allocator, path, &entries)` (one level, sorted),
  `glob(allocator, path, pattern, &entries, case_insensitive)` (`*` / `?` never cross `/`). An entry
  owns its name, so pair every `list` / `glob` with `free_entries(allocator, &entries)` - `list_free`
  alone leaks one allocation per file.
- **The system's Trash**: `move_to_trash(path, &cause = nullptr)` moves a file, a symbolic link (as itself) or a folder
  whole where the person can put it back - **never a removal**: a volume with no Trash answers false and
  `trash_cause_t::no_trash`, and whether to delete for good is the app's to ask. Refused before the system is asked:
  an empty or relative path or the root (`invalid`), `MAXIMUM_PATH` bytes or more (`too_long`), nothing there
  (`missing`); `permission` and `other` are the system's refusals, error() with its words and never the path's bytes.
  The path reaches the system as a file URL or a path, never through a shell. **Blocking: a folder whole may take
  time, so call it from a job**; any thread. macOS: NSFileManager's `trashItemAtURL` (a job's own manager off the
  main thread). Windows: IFileOperation with `FOFX_RECYCLEONDELETE`, a delete that would not recycle refused by the
  progress sink. Linux: the freedesktop.org Trash specification - the home trash on the home's volume, else the
  volume's `.Trash/$uid` (a directory, not a link, sticky) or `.Trash-$uid`; the `.trashinfo` made exclusively first,
  the item renamed in with `RENAME_NOREPLACE`. Windows and Linux are written and not compiled here, and no case moves
  anything for real: a case's Trash would be the person's own.
- **A transfer**: a file or a folder copied or moved whole. `copy(from, to, &answer = nullptr)` and
  `move(from, to, &answer = nullptr)` do it on the calling thread; the cursor, in the walk's shape, does it a slice at a
  time - `open(allocator, transfer_description_t { from, to, move, entries_per_step, jobs }, &transfer)`,
  `poll(&transfer, &progress, &answer) -> transfer_state_t { running, done, failed, cancelled }`, `cancel`, `close` -
  on a pool's workers, one job at a time, or on the calling thread at each `poll`. `transfer_progress_t { entries_done,
  entries_total, bytes_done, bytes_total }` (the totals 0 while the source is listed). `transfer_answer_t { cause,
  where, left, message }`, its texts bounded, with `transfer_cause_t { none, exists, inside_itself, special, mount,
  too_long, missing, permission, full, refused, changed, cancelled, other }` - filesystem's own, not a parser's causes.
  It does not wake the loop when it ends, as the walk does not: an app reads `poll` in the frames it asks while it
  shows the transfer. `transfer_in_flight(name)` says a leaf name has the shape a transfer gives what it has in flight
  - a staging, `.name.XXXXXXXX.copying`, or a moved original set aside, `.name.XXXXXXXX.moving` - read by the rule that
  makes them: for a listing that hides them while a transfer runs, and for what will find a crash's.
  - **`copy` no longer replaces a file there** (SDL's copy, used before, truncated the destination
    before reading a byte, left a partial file on a failure, followed a link and kept no mode or time). **Never over
    something**: a destination there is refused before anything is made, and again by the last rename, which is
    exclusive.
  - **Whole or not at all**: everything is made under a hidden sibling of the destination, `.name.XXXXXXXX.copying`,
    and put in place by one exclusive rename; a failure or a cancel removes it, the source as it was. A move in one
    volume is one exclusive rename - **but onto another spelling of the source's own entry** ("a.txt" to "A.txt" on a
    disk that folds case): that is renamed in place, the one thing a move ever lands on. The same device and inode
    (Windows: volume and file index), the same directory, and a folder or a file with one link: a hard link of the
    source is an entry of its own and is refused, and so is a copy onto itself. Between volumes the copy, the original renamed aside in its own directory
    (`.name.XXXXXXXX.moving`), the copy put in place, the original removed - each failure undoing the steps before
    it. Only what the listing named is removed, so a file put into the source after it was listed is left in the
    original set aside and named in `left`, never lost; and a moved original's file only while it is still the one
    copied (identity, size, modification time), so one written after its copy is kept with its new bytes. A trailing
    separator is the platform's alone: on POSIX a name ending in `\` is that name. A crash can leave either hidden name.
  - **The source is listed whole first** - the walk, through no link - so a pipe, a socket or a device (`special`),
    an unreadable directory (`permission`), another volume mounted inside it (`mount`) and a path past the bound
    (`too_long`: the smaller of `MAXIMUM_PATH` and the platform's own, 1024 bytes on macOS) are refused before
    anything is made, and a pipe is never opened. **A link is copied as a link**, its text as it was, and **never
    followed**: every entry is opened through no link at all (`O_NOFOLLOW_ANY`), so one swapped in while the copy runs
    is refused (`changed`). **Into itself** is refused by the directories' identities, not their spelling.
  - **What the platform keeps of a file is kept** - macOS: a clone where the volume makes one, else `fcopyfile`'s
    bytes, mode, times and extended attributes; a directory's after its entries. **Set-id bits are dropped** and **a
    hard link is copied as two files**, as the Finder and `cp -R` copy one. The original's directories are given their
    owner's write permission as they are emptied, as little as removes them. Linux and Windows: written and not built
    here (Windows narrower, by whole paths).
- `is_symbolic_link(path)`: is the path **itself** a symbolic link, whatever it points at - something, nothing or
  itself? The one question asked of the name and not of what it leads to: `exists`, `info` and `list` follow a link,
  so to them a link to a directory is a directory. What walks a tree asks it of every entry, or the walk leaves the
  tree; `remove_recursive` does, and **removes a link as itself, never what is behind it**. False, with no `error()`,
  where nothing has that name; a hard link is not one. **A trailing separator is not part of a name**: these three -
  `is_symbolic_link`, `remove`, `remove_recursive` - take every one off before they ask or act, so `link/`, which is
  how a path completed by a shell ends and which to the OS is the directory the link leads to, is the link here: said
  to be one, and removed as itself. `exists`, `info` and `list` are the OS's reading, named either way.
- `canonical_path(allocator, path)`: the path **as the file system names it** - absolute, every symbolic link
  followed, every `.` and `..` gone, no trailing separator - so two paths that are one place are one string. It is
  the only form "is this inside that" can be asked in when one of the two was written by somebody else: a path out
  of a drag from another application against one typed on a command line (`/tmp/project` is `/private/tmp/project`
  on macOS). Null where nothing is there, with no `error()`, as `info`'s answer is; null + `error()` where it could
  not be asked. The path must exist - one still to be made is asked through its directory. The case of letters is
  the volume's own spelling on macOS (as probed on APFS) and Windows and as asked elsewhere, and so there is the form of an
  accented letter (a name held composed and asked with letter and accent apart comes back as the volume has it); a hard link is another name and not a link
  to follow; so it is a path's spelling and not a file's identity. `path_normalize` asks the string alone.
- Directories: `base_path()`, `preferences_path(allocator, organisation, application)`, `current_directory(allocator)`,
  `user_folder(allocator, folder_t { home, desktop, documents, downloads, music, pictures, public_share, saved_games, screenshots, templates, videos })`.
- Path strings (views into the argument unless they allocate): `path_file_name`, `path_stem`, `path_extension`,
  `path_directory`, `path_is_absolute`, `path_join(allocator, first, second)`, `path_normalize(allocator, path)`,
  `path_with_extension(allocator, path, extension)`, `path_has_extension(path, "psl;png")`. **A separator is the
  platform's**: `/` everywhere, and `\` on Windows alone - on macOS and Linux a `\` is a byte of a
  name, a drive (`c:`) is Windows' alone, and `path_normalize` rewrites `\` to `/` on Windows alone. The walk's root,
  the watcher's paths and the directories SDL hands back (`base_path`, `preferences_path`, `user_folder`) follow the
  same rule: **a home whose name holds a `\` finds its preferences at its true path from now on** - what an earlier
  build kept under the rewritten path stays there, not migrated.
- Ignore rules (gitignore's pattern language as a value; no disk access, any thread): `parse(allocator, bytes, length,
  directory, source, &rules, options)` builds one rule file's `ignore_rules_t` - `directory` is where the file sits
  relative to the walk's root (`""` at the root), `source` the caller's name for it, `options.case_insensitive` git's
  `core.ignoreCase` (ASCII letters fold, as in git's C locale) - and `free(&rules)` gives it back. `match(&rules, path,
  is_directory)` is one file's answer: the last of its rules matching `path` (relative to the root), as `ignore_match_t
  { verdict (none / ignored / included), file, rule, refused }`, the rule with its text and line as `git check-ignore
  -v` names them. `match(files, count, path, is_directory)` asks several in git's order - the deepest directory's file
  first, then the caller's own sources (info/exclude, then `core.excludesFile`) - each below its own directory, and
  every directory above `path` first: what is under an ignored directory is never included again. The answers are git's
  own walk's, what `git status` shows: a directory is asked as itself with `is_directory`, never with a trailing `/`
  (`git check-ignore abc/` matches the string and disagrees with the walk). A rule git would never match is kept and
  marked `never_matches` - so is one taking more bytes than any path holds (`MAXIMUM_PATH`). A line identical to a later
  one is kept and marked `repeated`, and costs nothing else: the later one decides for it. A file of
  `IGNORE_MAXIMUM_BYTES` (100 MiB) or more is `too_large` and holds none, as in git. So is one past
  `IGNORE_MAXIMUM_RULES` (65,536 rule lines), which git does follow. **The wildcard rules bound a path's chain**, not
  one file: every rule file a path is asked of (the caller's sources, then each directory's above it) adds its
  `programs` and `program_tokens` (`ignore_rules_t`: the program rules no literal, suffix, prefix or extension
  answers, and their tokens), and a file that would take its chain past `IGNORE_MAXIMUM_PROGRAMS` (4,096) or
  `IGNORE_MAXIMUM_PROGRAM_TOKENS` (65,536) is `too_large`. The walk and the ignore tree pass the chain's totals above
  a file as `ignore_options_t { programs_above, program_tokens_above }`; a file parsed alone takes 0, its own bound, and
  a caller's own sources are parsed as a chain of their own (git's `ignore_sources` so: info/exclude, then
  core.excludesFile). A file that adds no program is never refused for the chain above it.
  This holds one path's match to what the bound costs however deep the folder (`pyco_base_config.h` says
  what was measured). Each is said once at warn, naming the chain's totals, and the walk goes on under the parents'
  rules. Tracked
  files are git's business: git shows a tracked file under an ignore rule, and only the caller knows the index.
- The walk (every entry under a directory, the rules obeyed; one walker for a tree's search, quick open, find in files
  and the watcher): `open(allocator, walk_description_t {root, start, rule_files, extras, extra_count, rule_options,
  skip_names, boundary_names, boundary_fresh, skip_hidden, follow_links, report_ignored, with_details, link_targets,
  maximum_depth, jobs, excludes}, &walk)`, then `next(&walk, &entry, wait)` until `done` - `pending` when asked without waiting and nothing has
  come yet, so a quick open on the main thread asks each frame and shows what came - and `close(&walk)` at any time.
  `rule_files` (".gitignore;.ignore") are read in each directory entered, a later name over an earlier, never through a
  link and not at 100 MiB or more; `extras` are the caller's own sources under them (info/exclude, core.excludesFile);
  **an ignored directory is never entered**, and with `report_ignored` it is handed back with its rule. `excludes` (an
  `ignore_rules_t` the caller keeps alive; find in files' globs) are asked of every entry before any rule file: a path
  they make ignored is never handed back, `report_ignored` or not, a directory never entered and its rule files never
  read, and nothing in a rule file brings it back; a `start` at or under one gives nothing. `start` walks a
  subdirectory with the rule files above it read first - or names a file, handed back alone, decided as any
  entry and its directory never listed, its ignore answer the one the root's rule files give down to it. `boundary_names` (".git") makes a directory holding one -
  directory or file - another repository: handed back and not entered, as `git status` has it, or with
  `boundary_fresh` entered with the rules above dropped, as ripgrep does. A link is handed back as one and not entered
  unless `follow_links`, and a link that leads back above itself never is - nor one to the root or a directory above
  the root, which would contain the walk: a walk never reads past its root. **What a link leads to, when asked**
  (`link_targets`, off unless asked): a link not followed is still `other`, and `target_kind` says what it
  leads to - `directory`, `file`, `other`, or `none` for nothing or a loop - by one more stat a link on the walk's thread
  (the pool's with `jobs`), with the target's `target_size` and `target_modified_time` beside `with_details`; a followed
  link's `target_kind` is its `kind` and any other entry's its own, so one field says what a row is or leads to. A
  `walk_entry_t {path, composed, kind, is_link, entered, boundary, unreadable, size, modified_time, ignore, target_kind,
  target_size, target_modified_time}` holds its path relative to the root, the disk's
  bytes, `entered` for a directory whose own entries follow (not one handed back unentered: ignored and reported, a
  boundary, a loop, past `maximum_depth`),
  and on macOS `composed` where the composed form differs (the form git names paths in); its strings live until the
  next `next`. A directory's entries come together and by name, an entered directory first among its own; on the
  calling thread depth first, with `jobs` a directory a job and directories in no order - a job reads one directory
  and goes, and then the allocator must be one any thread may use.
- Files as a format (`text/uri-list`, RFC 2483 - what every OS drag and every browser carries files as,
  `application::FORMAT_FILES`): `file_uri(path, out, capacity)` (an absolute path as a file URI, RFC 8089: every byte
  outside the unreserved set percent-encoded, a drive letter's `:` kept; false for a relative path or one that does not
  fit), `uri_list_paths(allocator, data, size, &paths)` (the local paths a list names, in order, as one block the array
  and its strings share - comments, other schemes, other machines' files and malformed escapes skipped; 0 with no error
  for none; a null `paths` only counts and allocates nothing), `uri_list_from_paths(allocator, paths, count, &data,
  &size)` (CR LF after every line; one allocation of size + 1, 0-terminated).
- Dialogs (asynchronous; the callback runs on the main thread inside an iteration of application's loop, paths valid during
  the callback): `dialog_description_t { window, title, default_path, filters, filter_count, allow_many, accept_label }`,
  `dialog_filter_t { name, pattern }`, `show_open_file_dialog(description, callback, user_data)`,
  `show_save_file_dialog`, `show_open_folder_dialog`; `callback(user_data, paths, path_count)`, 0 paths = cancelled.
  `accept_label` is the accept button's word ("Create"; null = the system's own), shown everywhere; `title`
  is shown on Windows and Linux, and on macOS only without a parent `window` (with one the dialog is a sheet, and a
  sheet has no title bar). Both through `SDL_ShowFileDialogWithProperties`.
- Watcher (a native source where the system has one and the volume is local - FSEvents on macOS, inotify on Linux,
  ReadDirectoryChangesW on Windows - and the poll elsewhere; **each watcher with a native watch costs one thread** -
  macOS's a dispatch queue, Linux's and Windows' its own, sleeping until the system has news, and a thread whose wait
  fails for good falls every watch of its watcher back to the poll, said once in the log; a root removed and made
  again, or replaced, is heard again on every system; a rename is removed +
  created; a modification is reported once the file stopped changing - two looks in a row, or `interval` seconds
  unchanged for a native watch; the snapshot and each path's lstat decide what happened, an event being a hint of where
  to look): `watcher_description_t { allocator, interval (the poll's period, a native
  watch's settle time), pending_paths (a native watch's paths waiting at most; past it the watch is walked whole, as
  the system's own overflow is), jobs (reads the watches' directories - every walk's, the first included - while the
  snapshot stays the main thread's alone; zero: the main thread reads them; a watch removed or the watcher destroyed
  while a rescan reads waits for the directories in flight, `WALK_DIRECTORIES_IN_FLIGHT` at most; the pool outlives
  the watcher, and the watcher's allocator is then used from its workers) }`. **A watch's first walk is synchronous**:
  `watch` returns with its snapshot made - about 2.4 s for a 306,000-file tree with warm caches on the main thread.
  **Every later whole walk is a rescan pulled over iterations** - the system's events lost, the
  pending bound passed, the poll's look - at most `WATCH_RESCAN_BUDGET` (4 ms) of an update, so none holds a frame;
  what events name while it runs is asked once it ends, each path once, and `scan` finishes it at once. A removal
  looks at what it held alone - a file one entry, a directory its own entries - never the whole snapshot. **A refused
  room is events lost**: the snapshot is kept as it was and the watch walked whole again at the poll's
  next turn, so a change is told late and never wrongly - never a file told removed for a walk that could not see it;
  `create_watcher` and `watch` (its first walk included) answer `{}` + `error()`; a hearing that cannot be held is
  polled, said once. The calls:
  `create_watcher(description) -> watcher_t`, `destroy(watcher)`, `is_valid`, `watch_description_t { path, recursive,
  extensions, rule_files, extras, extra_count, rule_options, skip_names, boundary_names, boundary_fresh, skip_hidden,
  follow_links, poll, directories, allow_missing, link_targets }`, `watch(watcher, description) -> watch_t` (a directory or one path), `unwatch`, `update(watcher)` (called by
  every iteration of application's loop through a hook), `scan(watcher)` (now, regardless of the interval; a native watch's modification is told once it has held for the interval - by an update, or by a scan after it, never by the look that first sees it), `event_count(watcher)`,
  `events(watcher)` -> `watch_event_t { watch, type (modified / created / removed), path, kind (file / directory: what
  the path is, or was for removed), is_link }` (paths temporary-allocated), `set_interval`. **A watch told of links**
  (`link_targets`): `is_link` says a path is a symbolic link, `kind` being what it leads to, so a link to a
  directory made while the watch runs comes as the link it is, not as a directory the watch never enters; a path that
  turns from a link into what it led to, or back, is removed and created. Off, `is_link` is never set and nothing else
  changes. Either way the watcher's own walk asks what each link leads to on the walk's thread, never the main one. **Directories are told to a watch
  that asks** (`directories`): every directory the walk hands back - entered or not: a boundary, a
  loop, the subdirectories of a watch that is not recursive, a link to a directory whether followed or not - created
  and removed, never modified (its time moves with every entry made or removed in it, each told as its own); a path
  that changes kind is removed, then created; and within one update a directory is told created before what it holds
  and removed before what it held, whatever order the system named them in, so a tree applies the events as they come.
  `extensions` filters files alone. A watch that does not ask is told exactly what it was, every event a file's.
  **A watch that is not recursive is never heard recursively** - a single path, a directory with
  `recursive` false: its directory's entries made, removed or renamed, the way to it, and each file it holds for its own
  writes (on macOS a vnode a file, up to `WATCH_FILE_HEARINGS` (64); past it the directory is heard by a stream, said
  once in the log). What a source hands over that is not the watch's own - a single file's siblings, what lies below a
  directory's entries - is dropped before the pending set, and the loop is woken only for what is kept: `~/.gitconfig`
  watched costs nothing when the rest of the home directory changes. A watched path whose directory goes is heard at the
  deepest directory standing on the way to it and told created when it comes back; with `allow_missing` a path that does
  not exist yet is watched so from the start (without it, `watch` refuses one). A single path is told as whatever it
  comes as - a file, or a directory (`kind` directory, asked for or not), never what a directory holds. A directory is scanned by one walk with the watch's rules, so **a change inside an ignored directory
  is never seen** - the directory is never read - and a file an edit to a rule file makes ignored is reported removed,
  one included again created. A link to a file is watched as what it leads to; a link to a directory is entered only
  with `follow_links`, and never round a loop - and a native watch then hears what it leads to under the link's path:
  an event under a followed directory is news under every link that leads there, and a directory outside the root
  gets a stream of its own (one for links into it and into what it holds; none once no link leads there). A link that
  leads to nothing the watch has yet - nowhere, a FIFO, a directory not followed - is heard where it leads: the thing
  made there, or a directory on the way, asks the link again, so what then comes through it is news under its path;
  outside the root that place is heard for its entries alone, never recursively. One that is not on a local volume
  makes the whole watch a polled one, said once in the log. A path's names are asked as the walk
  asks them - `skip_names` and `skip_hidden` of every component, the depth - so a write under `.git` is never news to
  a watch that skips it. The snapshot is keyed by the path itself, compared.
- The rules of one path at a time (what a native watcher asks of an event's path, with no walk):
  `open(allocator, ignore_tree_description_t {root, rule_files, extras, extra_count, rule_options, boundary_names,
  boundary_fresh}, &tree)`, `match(&tree, path, is_directory, &beyond_boundary)` - the walk's answer, the rule files of
  each directory above the path read the first time it is asked and kept; `beyond_boundary` where a directory above is
  a boundary the walk does not enter - `forget(&tree, directory)` when a rule file in it or below it changes, or the
  directory itself was replaced (it and every directory under it read again; "" the whole tree), `close(&tree)`. One
  thread at a time.
- **Find in files** (`search.cpp`): `search_open(allocator, search_description_t { walk, query, ignore_case,
  whole_word, regex, overrides, override_count, jobs, file_bytes, file_count, match_count, excerpt_bytes, file_steps,
  includes, include_count, excludes, exclude_count, globs_ignore_case, words }, &search)`,
  `search_next(&search, &batch) -> search_state_t` (pending / batch / done), `search_close(&search)`. Every file the
  walk reaches is searched on `jobs` and its matches handed over in batches the opening thread polls, never waiting:
  `search_batch_t { files, file_count, matches, match_count, files_walked, files_searched, matches_total,
  files_left_out, done, stopped }`, a `search_file_t { path, match_count, skipped, converted, size }` for every file its matches name and
  every one skipped, a `search_match_t { file, line, column, begin, end, excerpt, excerpt_begin, excerpt_end,
  cut_before, cut_after }` each, in its file's order; valid until the next call. `files_searched` counts the files
  whose text was searched to its end. **A literal** (`text::find`'s rules, `ignore_case` and `whole_word` its options)
  or **a pattern** (`regex`, the caller's compiled `text::regex_t`, kept until close returns; case and whole word its
  compile's flags, so `ignore_case` or `whole_word` with one is refused), or **the query's terms in words** (`words`,
  below).
  - **Words mode** (`words`: `search_words_t::off` - exact, the zero every caller had - `identifier` or `line`): the
    query is a `text::word_query_t` (its rules below, under text), each term in one word or a run of one identifier, in
    any order, ASCII folded under `ignore_case`. `identifier`: every term held by one identifier, the identifier the
    match, several a line. `line`: every term held in one line, the match from the first word holding a term to the end of the
    last (a run's first word the one it begins in, its last the one it ends in; a run is inside one identifier), one a
    line. Refused at open: with a pattern, with `whole_word` (a term matches inside a word), an unknown mode,
    and a query `word_query_parse` refuses, its sentence after "search_open: " - a window asks `word_query_parse` itself
    for the bare sentence. A file is passed once in `word_search_step`s of SEARCH_STEP_ALLOWANCE: every byte scanned or
    passed and every code point compared is a step, added up against `file_steps` as a pattern's are (past it,
    `too_slow` with its matches so far), and close waits for one step. Skipping is by the anchor's key, a byte every
    match holds: a file lacking any term's key is passed in one scan a term; within a file, only the identifiers or
    lines holding the anchor's key are looked at word by word. No identifier is too long: the work is linear and
    counted, and an excerpt is cut at a code point as any match's.
  - **A pattern's search is one paused search a match**: `regex_search_begin`, then `regex_search_step` with
    SEARCH_STEP_ALLOWANCE (2^20 steps, a millisecond or two) until it answers, so the file is read once whatever the
    pattern, with no window and no seam, and the cancel and the caps are read between steps - close waits for one step,
    never a file's work: bounded by steps, and where the pattern has a literal prefix by bytes too, since the regex scans
    for the prefix inside a step without counting it (one scan to the next candidate, linear in a file of at most
    `file_bytes`; such a scan costs no steps, so `file_steps` does not weigh it either). The steps are added up against `file_steps` (SEARCH_FILE_STEPS, 2^32): past it the file is
    listed `too_slow` with its matches so far. A match found, the next search begins at its end, a code point on from
    an empty one; **an empty match is not listed** - it shows nothing. A slot's scratch (`regex_scratch_make`, sized by
    the program) is made on the opening thread the first time a pattern's file is handed to it and freed at close: at
    most two a worker, so the scratches hold at most 2 x workers x the program's scratch size; one refused is
    `stopped = refused`, never a job run without one.
  - **The walk is the search's**, on its pool (`walk.jobs`, `with_details`, `report_ignored` - off, so an ignored file
    is never handed back to be searched - and `excludes` are set), so the allocator is used from the workers: one any
    thread may use (the default, a tracking allocator - never an arena). `jobs` is required.
  - **Globs: `includes` and `excludes`**, each a list in the ignore rules' own language, one rule an entry, parsed at
    open as one rule file of its own at the root (`globs_ignore_case` its `case_insensitive`; case-sensitive unless it
    is set). So a bare name (`*.cpp`, `build`) is asked at any depth, a `/` before the end anchors at the root
    (`src/*.cpp`), a trailing `/` is a directory's alone, `**` is gitignore's, and `!` includes again within its own
    list - the last entry that matches decides, and nothing under a directory the list selected is taken back. There
    are no braces, and a field's commas are the app's to split. **An exclude** is the walk's `excludes`: a path it
    selects is never walked into nor searched, over every rule file and every include, an override's path with it -
    an excluded file is not counted, not listed. **An include** is asked of each walked file on the opening thread,
    every directory above it first, so a directory selected takes all under it; a file no include selects is left
    out - not listed, not read, counted in `files_left_out` and **not against `file_count`**, which caps the files
    taken (`files_walked`), so `*.md` in a tree of 300,000 files is not stopped at 200,000 walked. Includes prune no
    directory: the walk under them is bounded by the tree and by close. An override is searched
    only where the walk reaches its file, so the globs decide for it as for its file on disk. **Refused at open**, the
    list and the index said: past SEARCH_GLOB_PATTERNS (256) entries or SEARCH_GLOB_BYTES (16 KiB) with a line break
    each a list; an entry that is empty, a comment (`#`), holds a line break or a NUL, or has a `.`, `..` or empty
    component (`./src` can never match a walked path); one the matcher keeps as `never_matches` (an unclosed `[`, an
    unknown class, a trailing lone `\`) or that leaves no rule. The lists are held below the ignore rules' own bounds
    by static_asserts, so one is never `too_large` - a list left unfollowed would search every file.
  - **A search is as fast as its pool, never its polls**: a slot - two a worker - is a runner job that takes the next
    walked file from a shared queue itself, searches it, puts its result on a shared finished ring and takes the next,
    until the queue is empty, the results waiting reach SEARCH_PENDING_FILES, the next file's bytes do not fit beside
    those in flight, or the search stops. `search_next` pulls the walk onto the queue, starts a runner for each idle
    slot while files wait, drains the ring and hands results over: what one poll does is bounded (4,096 drained, 4,096
    walk entries, a runner a slot, one batch), and between two polls a runner may search the whole queue. The queue, the
    ring, the counts and the slots' `running` are under one mutex, held for a pop or a push alone; both rings are made at
    open, so nothing is allocated under it.
  - **A file's job**: its head read through no link (`read_beneath_head`, TEXT_SNIFF_BYTES), a binary one skipped;
    then the whole of it through no link at most the size the head saw (`read_beneath`), decoded (`decode_text`: a mark
    taken off, UTF-16 converted - `converted`, its offsets the UTF-8's); then searched a window at a time
    (SEARCH_WINDOW_BYTES, `to` a needle short of the next window, so a match begun in it is its own), the cancel and
    the caps read between windows and between matches. Lines and columns are counted in the same pass. An override's
    text (`search_override_t { path, text }`, an open file's unsaved UTF-8, copied at open) is searched in place of
    its file, for a path the walk reaches.
  - **Skipped, and listed** (`search_skip_t`): `binary`; `too_large` past `file_bytes` - by the walk's size, on the
    opening thread with no read, or by the file's own; `unreadable` (gone, denied, not a regular file, a failed read:
    quietly); `link` (a link on the way: a file under a followed link is never read through it); `changed` (grown past
    the size its head saw while it was read). A link the walk hands back is no file and is not listed.
  - **The bounds**, each said in words (error()) where it is reached:
    `file_count` (SEARCH_FILES, 200,000) stops the walk's pull at that many files taken - `stopped = files`, the files
    already taken still searched; `match_count` (SEARCH_MATCHES, 20,000) is reserved a match at a time by an atomic count, and the one past
    it stops every job at its next match - `stopped = matches`; `file_bytes` (SEARCH_FILE_BYTES, 16 MB) skips a file;
    `excerpt_bytes` (SEARCH_EXCERPT_BYTES, 256) cuts a match's line around it at code points (`cut_before`,
    `cut_after`) - a match across a line's end is shown to its first line's end, `excerpt_begin <= excerpt_end <=
    excerpt.length` always; a batch holds at most SEARCH_BATCH_MATCHES (1,000) matches and SEARCH_BATCH_FILES (1,000) files - a
    file with more comes again in the next; the walk is pulled SEARCH_BATCH_ENTRIES (4,096) entries a call at most and
    not while SEARCH_PENDING_FILES (4,096) wait; two runners a worker search at once, and a file reserves min(its size,
    `file_bytes`) x 5 / 2 against SEARCH_IN_FLIGHT_BYTES (256 MB) - its bytes and a UTF-16 one's UTF-8 - so none but
    the first is taken past it (SEARCH_FILE_BYTES is at most two fifths of it, so one always fits). **A runner that
    stops because the next file's bytes do not fit is started again only by a poll**: with many workers and files near
    `file_bytes`, the runners past the bound wait for the next `search_next`, while those within it go on - no fault, the
    bound doing its work. **The caps
    are ceilings**: a description lowers `file_bytes`, `file_count`, `match_count`, `excerpt_bytes` and `file_steps`,
    never raises them - past its configuration's is refused at open - so the excerpts' sum is below 2^31 bytes by
    construction (a static_assert on SEARCH_MATCHES x SEARCH_EXCERPT_BYTES). A
    room refused on any thread is `stopped = refused`, never a short list called complete - and a refused search always
    reaches its last batch (`done`, `refused`) once its jobs have ended, whatever stays refused: what it could not hand
    over is let go at close. The matches, their
    excerpts and the batch's arrays are what the search holds besides: at most `match_count` x (`excerpt_bytes` + a
    match's record).
  - **A search that stops closes its walk at once** (a cap, a refused room): the opening thread then waits for the
    directories being read, at most WALK_DIRECTORIES_IN_FLIGHT, each one directory's listing, and no reader goes on in a
    tree no one will be shown. The walk itself has no back-pressure: a walk the search does not pull reads on and holds
    the tree's listing.
  - **`search_close` at any time**: a flag every job reads between windows and between matches, the walk closed, the
    jobs in flight waited for (`jobs::wait`, which runs other jobs meanwhile), everything freed.

## document

pyco base's text format (`.pdoc`): records (`type name` header lines) with one attribute per line
(`- key: value`), blocks (`| row` lines directly after an attribute with an empty value), comments and
blank lines. Nesting is by reference, never by indentation; every line parses on its own. The grammar,
the reasoning and the streaming rules are in `docs/document.md`.

- Types: `row_t { text, source }`, `entry_kind_t { attribute, comment, blank }`, `entry_t { kind, key, value,
  comment, source, line, rows }` (a node in the document's arena: a pointer stays valid until `destroy`),
  `record_t { type, name, comment, source, line, offset, path, entries }`, `document_t { allocator, path, crlf,
  no_final_newline, preamble, records }` (`= {}` is an empty document; everything it holds lives in its arena),
  `token_t { end, number, identifier, string }`.
- DOM: `init(allocator, &document)` (a live document is released first), `destroy`, `parse(allocator, text,
  length, &document, path, failure = nullptr)` (false + `error()` `path:line:column: message`, the document stays
  empty; handed a `failure_t { line, column, offset, message[LOG_BUFFER_SIZE], cause }`, the failure is written
  there in place of `set_error` - nothing logged, `error()` untouched; `cause` a
  `failure_cause_t { text, refused, unread }`: the text's own failure, a room refused, or the file not read - only
  `text` is a broken file),
  `write(allocator, document)` (exact size, 0-terminated; null, said, when a room was refused),
  `load(allocator, path, &document, failure = nullptr)` (the failure as parse's; a file that could not be read is
  `unread`, said by the read as every filesystem door says it, and the read's room refused is `refused`),
  `save(document, path)`.
  A load / change / save cycle writes every untouched line back verbatim (comments, blanks, spacing, CRLF).
- Records: `find(&document, type, name)`, `find_next(&document, type, after)` (file order; `after == nullptr` starts),
  `add(&document, type, name)` (`[[nodiscard]]`: null, said, the document as it was, on a refused room),
  **New** `insert(&document, index, type, name)` (the same, at `index`: 0 to the record count, which appends; every
  later record's index moved up), `remove(&document, record)`. Entries: `has(record, key)`, `find(record, key)`, `find_next(record, key, after)`
  (repeated keys), `remove(record, key)`, `add_comment(record, text)`, `add_blank(record)` (each null, said, the record
  as it was, on a refused room).
- Readers (`reader_t`: a cursor over one value; each `read_*` consumes one token and the comma after it; the
  first failure latches with `error()` set and outputs untouched; a copy is a checkpoint; a missing key is
  `failed + missing` with `error()` untouched): `read(record, key)` / `read(entry)` (the inline tokens, or every
  row with line breaks as separators), `line_count(entry)`, `read_line(entry, row)`, `peek`, `at_end`,
  `read_float32 / read_float64 / read_int32 / read_uint32 / read_int64 / read_uint64 / read_bool /
  read_identifier(reader, &value)`, `read_text(reader, allocator, &value)` (a string, unescaped, 0-terminated),
  `read_enum(reader, names, count, &index)`, `read_end(reader)`, `read_bytes(entry, allocator, &data, &size)`
  (base64: an inline string or the rows), `read_block_text(entry, allocator, &text)` (rows joined with `\n`).
  Record level: the same names as `(record, key, ...)`, and `read_vector2 / vector3 / vector4 / quaternion /
  color / matrix4` at both levels - inline in the header as the pattern for an app's own types.
- Writers (`writer_t`): `write(record, key)` (replaces the first attribute with that key in place, keeping its
  position and comment) / `append(record, key)` (repeated keys) / **New** `insert(record, index, key)` (always a new
  attribute, at `index` among the record's entries - comments and blanks counted, 0 to their count at `write_end`, which
  appends - every later entry's index moved up; past the count, stopped); `write_float32 / ... / write_uint64 /
  write_bool / write_identifier / write_text (always quoted) / write_enum(writer, ...)`; `write_line` (ends a
  row; the first call makes the value a block), `write_end -> bool` (commits; tokens after the last `write_line`
  are a final row); `write_bytes(record, key, data, size)`, `write_block_text(record, key, text)`; record-level
  `write_*(record, key, value) -> bool` and the math types (`write_matrix4` writes four rows). **An attribute is
  written whole or not at all**: what a writer builds is its own until `write_end`, which has every room
  in the record's allocator before it replaces or adds the attribute - so a refused one answers false, said, with
  the record as it was (the old value kept), and `writer_t::entry` is set only by a `write_end` that committed. The
  answer may be let go where `error()` is enough. Floats are the
  shortest text that reads back to the same value; only rewritten attributes are reformatted.
- Streaming (`cursor_t`: one record at a time from a file in `CHUNK_SIZE` chunks or from memory; a record
  and everything it points to live until the next `next` / `close`): `open(allocator, path, &cursor)`,
  `open_text(allocator, text, length, &cursor, path)`, `next(&cursor, &record)` (false at the end, or on an
  error: `cursor.failed`), `seek(&cursor, offset)` (any byte offset: the next record header at or after it;
  lines are 0 after a seek past 0), `locate(&cursor, type, name, &offset)` (a scan forward; leaves the cursor
  on that record; false is a lookup miss, `error()` untouched), `close`; `append(file, record)` writes one
  record's lines to an open `filesystem::file_t`. `parse` is a cursor consumer, so both share one parser.
- Schema (`schema_t`: what a document may contain; a consumer of the DOM, `= {}` valid): `schema_init(allocator, &schema)`
  (releases a live one), `schema_destroy`, `schema_add_type(&schema, schema_type_description_t { name, base, name_rule
  { optional, required, none }, allow_unknown })`, `schema_add_field(type, schema_field_description_t { key, kind,
  default_value (value text: "0, 0, 0"), optional, list, repeated, reference_type, names, name_count })` (null + `error()`
  when the default does not read as the kind) -> `schema_field_t { key, kind, default_value, has_default, optional,
  list, repeated, reference_type, names, type }` (`type` the one it was added to), `field_kind_t { boolean, int32,
  uint32, int64, uint64, float32, float64,
  identifier, text, bytes, vector2, vector3, vector4, quaternion, color, matrix4, reference, enumeration, any }`,
  `schema_find_type`, `schema_find_field` (walks the base chain), `schema_derives`, `field_kind_name`, `name_rule_name`.
  The `.pdoc` twin (a `type` record per type, a `field` record per field, an optional `schema` record; validated by a
  built-in schema of schemas): `schema_parse(allocator, text, length, &schema, path)`, `schema_load`, `schema_write`
  (the canonical twin), `schema_save`. `validate(document, schema, &problems)` appends every `problem_t { kind, record, entry,
  field, line, column, message }` in file order and is true when there is none, and logs nothing - its problems are its
  report. `message` is the words alone, made at their length on the list's allocator, so pair every `validate` with
  `free_problems(allocator, &problems)` - `list_free` alone leaks one allocation per problem; `problem_format(problem,
  buffer, size)` writes the one line with its place in front ("path:line[:column]: type[ name]: words") and answers
  as snprintf does; `problem_kind_t { unknown_type, name_rule,
  unknown_key, repeated_key, bad_value, bad_reference, missing_field }`, with `field` the schema's side of it (the
  suggestion for an unknown key, the one missing, the one whose value failed). `rename(record, entry, key)` is the
  unknown-key fix, false, said, the key as it was, on a refused room; `read(schema, record, key)` is
  `read(record, key)` with the field's default when the key is absent.
- Editor support: `editor_provider_t { provider }` - `editor_provider(&provider, schema, allocator =
  nullptr)` fills in the `.pdoc` half of a `text::language_provider_t`, `&provider.provider` being what
  `ui::set_code_provider` takes, and `free_editor_provider` releases what it kept for every document it was asked
  about. The schema is the caller's and must outlive it; null reports the format's own parse errors and completes
  nothing. `docs/document.md`, "Editor support".
- Config: `document::CHUNK_SIZE` (1 MB), `document::ARENA_BLOCK_SIZE` (64 KB); `document::BYTES_ROW_COLUMNS`
  (76) in the header.

## nodes

A typed tree with columnar storage: a node is a handle and a type, a type is columns, nodes form a tree
with several roots, and an aspect is columns shared across types. `docs/nodes.md` is the reference.

- Handles: `node_t { handle }` (`handle_type_t::node`, `{}` = none, `equals(a, b)`; a 28-bit generation whose first
  value a slot takes is mixed from its tree's seed, so another tree refuses it), `type_t`, `aspect_t` (`{ index }`, 0
  = none, registered things count from 1), `column_t { index, _owner }` (the registration that made it: a column of
  another type or aspect is refused with `set_error`, `{}` silently), `NO_ROW`.
- The value: `tree_t { allocator, _state }` - `= {}` answers nothing; `tree_init(&tree, allocator)`, `tree_free`,
  `reserve(tree, node_capacity)` / `reserve(tree, type, count)` / `reserve(tree, aspect, count)`; `clear(tree)` (every
  node gone, release hooks first, the registrations, capacities and intern'ed names kept, old handles dead) and
  `trim(tree)` (the pools, aspects, free list and names to what is live; the slot table kept).
  `statistics(tree)` -> `statistics_t { nodes, slots, free_slots, roots, types, aspects, names, bytes_reserved,
  bytes_in_use }`, `type_statistics(tree, type)` -> `type_statistics_t { rows, capacity, bytes }`.
- Types: `begin_type(tree, name)`, `add_column(builder, name, size, alignment, kind = raw, default = nullptr)`,
  `add_aspect(builder, aspect)`, `set_release(builder, release, user_data)` (`release_function_t(tree, node, user_data)`,
  run for every node about to die), `set_clone(builder, clone, user_data)` (`clone_function_t(from, source, to, copy,
  user_data)`, called for every copy once the copy stands; a type with a release hook and no clone hook is refused by
  clone), `set_type_description(builder, type_description_t)` (`category, description,
  required_parent, singleton, hidden` - stored, never acted on), `end_type(builder)`, `register_type(tree, name, size,
  alignment)`. `find_type`, `type_count`, `type_name`, `type_description`, `type_allows_parent(tree, type, parent)`,
  `type_has_aspect`, `column_count`, `find_column`, `column_name`, `column_size`, `column_kind`, `column_default`.
  `value_kind_t { raw, boolean, int32, uint32, int64, uint64, float32, float64, vector2, vector3, vector4, quaternion,
  color, string, handle, node_reference, int8, uint8, int16, uint16, matrix4, transform2x3, structure }` is metadata;
  the tree reads it only in `clone`'s reference remap.
- What a column says of itself: `add_member(builder, column, name, offset, size, kind, description =
  {})` (a member says what a column says) and
  `set_column_description(builder, column, description)` on either builder; `member_t { name, offset, size, kind }`,
  `column_description_t { description, minimum, maximum, step, value_names, value_count, flags }` with `COLUMN_HIDDEN`,
  `COLUMN_READ_ONLY`, `COLUMN_TRANSIENT`, `COLUMN_ANGLE` (radians shown in degrees, its range and step in degrees;
  a float's alone); `member_count(tree, column)`, `member(tree, column, index)`, `member_description(tree, column,
  index)`,
  `column_description(tree, column)`, and `column_name` / `column_size` / `column_kind` / `column_default(tree,
  column)` by the column alone; `value_kind_size(kind)` (the bytes a kind reads, 0 for raw, string and structure);
  `column_at(tree, type, index)` / `column_at(tree, aspect, index)` (the columns in order from 0, `{}` past the count).
  Config: `MAXIMUM_MEMBERS` (64 a builder).
- Nodes: `create(tree, type)` / `create(tree, type, count, out_nodes)`, `destroy` (children become roots),
  `destroy_subtree`, `destroy_later` + `flush`, `valid`, `at(tree, slot_index)`, `count(tree)` / `count(tree, type)`,
  `type_of`, `clone(tree, root, parent)` and `clone(from, root, to, parent)` (types matched
  by name, refused with nothing created on a mismatch; references inside the subtree follow it, outside ones kept in
  a tree and cleared across trees), and `clone(from, root, to, parent, clone_options_t { match, report })`
  (`clone_match_t { exact, by_name }`; `by_name` carries a column whose name, size and kind agree and defaults the
  rest, aspects by name, counting the rest in `clone_report_t { nodes, columns_dropped, columns_defaulted,
  aspects_dropped, aspects_defaulted }`).
- Data: `data` / `data_const` (the first column), `field` / `field_const`, `column_data(tree, type, column)`,
  `view(tree, type)` -> `view_t { data, stride, count, handles, rows_version }`, `each(tree, type, function,
  user_data)`. Mutable access bumps the versions; the `_const` twins and bulk access do not.
- Versions and ticks (`docs/nodes.md`, "Versions"): `version(tree, node)`, `type_version(tree, type)`,
  `rows_version(tree, type)` / `rows_version(tree, aspect)`, `column_version(tree, column)`, `structure_version(tree)`, `labels_version(tree)` (a name or a flag of any node), `serial(tree)` (the tree's own
  number, 0 uninitialised, another for a tree made again),
  `touch(tree, node)` / `touch(tree, column)` (a bulk writer's word), `change_tick(tree)` and `tick_after(tick,
  since)` (a signed difference: the counter wraps).
- Flags: `set_enabled` / `enabled` / `enabled_in_hierarchy` (two flags, kept: no walk), `set_user_flags` /
  `user_flags` (eight bits the app owns). `view_t::enabled` and `aspect_view_t::enabled`: a row, 1
  where the node and every ancestor is enabled, kept by set_enabled's walk, every reparent and the moves.
- Hierarchy: `attach(tree, child, parent)` (a cycle is refused), `attach_before(tree, child, sibling)` and
  `attach_at(tree, child, parent, index)` (one change to a place; `{}` parent the roots, past the end the
  end), `detach`, `parent`, `first_root`, `first_child`, `last_child`, `next_sibling`, `previous_sibling`, `child_count`
  (kept), `depth` (kept, 0 at a root), `root_count`, `move_before` / `move_after`. Walks without a callback, `{}` root
  the forest: `next_in_subtree(tree, root, node)`, `next_skipping_children`, `first_children_first(tree, root)` /
  `next_children_first(tree, root, node)` (post-order, root last). `visit(tree, root, function, user_data, order =
  visit_order_t::parents_first)` with `visit_function_t` answering `visit_result_t { next, skip_children, stop }`;
  `visit_order_t { parents_first, children_first }`. Questions: `child_of_type`, `ancestor_of_type`, `is_ancestor`,
  `sibling_index`, `root_of`.
- Names and paths: `set_name` / `name` / `interned` / `intern` (kept for the tree's life; any other name is given back
  with its last carrier) / `find` / `find_child` / `child_named` / `child_at`, `set_scope` /
  `is_scope` / `scope_of`, `set_unique` / `is_unique` / `unique(tree, scope_node, name)`, `resolve_path(tree, anchor,
  path, &bad_grammar)`, `derive_path(tree, from, to, out, size, &unnamed)`, `append_descent`.
- Aspects: `begin_aspect(tree, name, order = aspect_order_t::none)` (`aspect_order_t { none, parent_first, subtree }`,
  `parent_first` kept in place as the tree changes until the upkeep since the last view passes half the
  rows plus `ORDER_REPAIR_SLACK`, `subtree` pre-order rebuilt by a walk after a change of shape), `add_column`,
  `end_aspect`, `find_aspect`, `aspect_count`, `aspect_name`, `aspect_order`, `aspect_column_count` /
  `find_aspect_column` / `aspect_column_name` / `_size` / `_kind`, `has_aspect`, `aspect_field` /
  `aspect_field_const`, `aspect_row`, `aspect_owner`, `count(tree, aspect)`, `order_aspect`, `aspect_view(tree,
  aspect)` -> `aspect_view_t { columns[], strides[], column_count, handles, parents, subtree_ends, owner_types,
  owner_rows, ancestry_ticks, count, rows_version }`; the joins' other way `aspect_rows(tree, type, aspect)`;
  `aspect_statistics(tree, aspect)` -> `aspect_statistics_t { rows, capacity, repacks, repairs, rows_moved }`.
- The lock, the owner, a handle's story, the print: `lock` / `unlock` / `locked` (a locked tree refuses
  every structural call with `set_error`; the first lock repacks every marked aspect, so a view under it writes nothing),
  `adopt(tree)` (the owner's thread, asserted on create, destroy, clone, flush, clear, trim, reserve, registrations, the
  repack, `lock` and `apply`; not on the links - attach and its forms, detach, the moves - nor the mutable doors), `handle_state_t { none, live, stale, foreign }`, `handle_state(tree, node)`, `describe(tree, node, out,
  out_size)`, `dump_options_t { columns, maximum_depth, maximum_nodes }`, `dump(tree, root, &out, options)`.
- Checking: `validate(tree, out_problem, out_size)` - every invariant, false at the first broken one with its sentence
  (O(nodes), a tool's and a test's call).
- The transform aspect: `transform_aspect(tree)`, `add_transform(builder)` / `add_static_transform`, `transform_t`,
  `transform_identity()`, `transform` / `transform_const`, `world_matrix`, `world_pose(tree, node, &position,
  &rotation)`, `set_static` / `is_static`, `update_transforms`, `transform_changed`, `changed_transforms(tree, &count)`;
  `world_transform(tree, node, &out)`, `set_world_transform(tree, node, world)` (refused under a scale of 0),
  `attach_in_place(tree, child, parent)`; `TRANSFORM_DIRTY` / `TRANSFORM_STATIC`, `transform_view_t` and
  `transform_view(tree)` for a bulk writer.
- The transform in the plane: `transform2_t` (position, rotation in radians, scale),
  `transform2_identity()`, `transform2_aspect(tree)`, `add_transform2(builder)`, `transform2` / `transform2_const`,
  `world_matrix2` (a `shapes::transform_t`), `update_transforms2`, `transform2_changed`, `changed_transforms2`.
- Commands a worker fills: `commands_t` (`= {}` records nothing), `commands_init(&commands, allocator)`,
  `commands_free`, `commands_clear`, `count(&commands)`; `create(&commands, type)` and `clone(&commands, root, parent)` /
  `clone(&commands, from, root, parent)` answer a pending node (`handle_type_t::pending_node`); `attach`, `detach`,
  `destroy` (the children become roots), `destroy_subtree`, `set_field(&commands, node, column, bytes, size)`,
  `set_transform`, `set_name`, `set_enabled`; `apply(tree, &commands)` in the order recorded, then emptied;
  `resolved(&commands, pending)` the node it became, until the next record or clear.
- Config: `nodes::MAXIMUM_COLUMNS` (32), `MAXIMUM_ASPECTS_PER_NODE` (4), `MAXIMUM_NAME_LENGTH` (64),
  `COLUMN_NAME_LENGTH` (32), `DEFAULTS_CAPACITY` (2048), `DESCRIPTION_LENGTH` (192), `ORDER_REPAIR_SLACK` (64).

## diagram

A diagram as a value: nodes, ports, joints and wires, the selection, every edit with the events
that undo it, nets, rectangles, copies and a `.pdoc` form, headless. `docs/diagram.md` is the reference.

- Ids: `node_t`, `port_t`, `joint_t`, `wire_t`, `endpoint_t` (`{ id }`, a `uint64_t` from one counter per graph, from
  1, never reused, 0 = none), `endpoint(port)` / `endpoint(joint)`. `element_t { none, node, port, joint, wire }`.
- Words: `side_t { automatic, left, right, top, bottom }`, `placement_t { row, spaced, at }`, `direction_t { both, in,
  out }`, `capacity_t { any, one }`, `shape_t { curve, straight, orthogonal }`, `outline_t { none, rectangle, rounded, pill,
  diamond, parallelogram, hexagon, document, cylinder, subroutine, ellipse }`, `flow_t { across,
  down }`, `wire_end_t { from, to }`, `connection_t { connects, missing, same_end, two_outs, two_ins, already_wired, full }`.
- Records: `node_description_t { id, x, y, width, height, open_width, open_height, frame, turn, mirror, outline, collapsed, is_frame, pinned }`
  (`open_width`, `open_height` the open footprint: written with the size by `write_size` where the node is open),
  `port_description_t { id, node, name, kind, side, placement, offset, written_offset, direction, capacity }` (`offset` the app's at
  `at`, `written_offset` the view's at `row` and `spaced`), `joint_description_t {
  id, x, y, frame }`, `wire_description_t { id, from, to, shape }` (from no in port, to no out port).
  `element_description_t` is every field of the four flat; `edit_t { element, before, after }` is one record's change
  (`before.id` 0 an add, `after.id` 0 a removal).
- The value: `graph_t { allocator, _state }` - `= {}` answers nothing; `graph_free`, `graph_clear` (keeps the counter
  and the names), `version` (the records'; the selection moves none), `next_id` (the counter: 1 never edited, never
  wrapping - a counter at `UINT64_MAX` is spent and every edit that would mint is refused whole), `element(graph, id)`.
- Reads: `describe` (four overloads), `node_list` / `port_list` / `joint_list` / `wire_list` (spans in id order),
  `port(graph, node, name)`, `ports_of`, `wires_of`, `wire_count`, `place(graph, port, flow, &port_place_t { side, x,
  y })` (mirrored, then turned clockwise; on a node's outline where it has one).
- Outlines (`docs/diagram.md`, "Outlines"), a function of the footprint alone: `outline_points(node,
  tolerance, &out)` (a closed polyline), `outline_lines(node, tolerance, &out)` (what it draws inside, runs between
  non-finite points), `outline_holds(node, x, y)`, `outline_inner(node)` (`outline_box_t { x, y, width, height }`, where
  its words stand), `outline_footprint(outline, inner_width, inner_height, &width, &height)` (its inverse, unturned).
  `OUTLINE_PADDING_X`, `OUTLINE_PADDING_Y`, `OUTLINE_CORNER`, `OUTLINE_SLANT`, `OUTLINE_POINT`, `OUTLINE_FOOT`,
  `OUTLINE_CAP`, `OUTLINE_BAR`. `ORTHOGONAL_LEAD`: units a wire runs straight out of a port before it turns -
  a view's orthogonal route and the lead a run's jog stands at; `ui::DIAGRAM_ORTHOGONAL_LEAD` is it.
- Edits, each with a trailing `list_t<edit_t> *edits = nullptr`: `add_node`, `add_port`, `add_joint`, `remove` (node,
  port, `joint, flow` - which closes up with two wires - wire, and a list of `ids, count, flow`), `tidy(graph, ids, count,
  flow)` (the bends named that go on in line, stand on a neighbour or fold, closed up; every
  id reads something - a joint itself and the bends a piece from it, a node and a port the bends a piece from its pins, a
  wire the bends at its ends - and a bend only reached closes where it stands on a neighbour or folds), `move(graph, ids, count,
  dx, dy, flow)` (and `carried(graph, ids, count, flow, &out)`, no edit: what a move of these takes along),
  `move_to(graph, ids, count, anchor, x, y, flow)` (the same records moved so the anchor stands at `x`,
  `y` exactly, what shares its coordinate landing with it; false for an anchor not among them), `align(graph, ids, count,
  alignment, flow)` and `distribute(graph, ids, count, axis, flow)` (`alignment_t`, `axis_t`). **The
  `flow` of every edit that keeps a run square** is the one `place` takes, explicit and with no default:
  a port is read where it stands, and an automatic side is the flow's. Every owned run stays square under them - a line that
  reaches an end it cannot carry jogs there, at a port behind a lead `ORTHOGONAL_LEAD` units out. `set_frame`, `resize` (a frame's rectangle, its members staying),
  `set_collapsed`, `set_turn`, `set_outline` (refused on a frame), `set_pinned`, `set_port`, `set_offset` (an `at` port's), `can_connect`, `connect`,
  `can_reconnect`, `reconnect`, `set_shape`, `split`, `own(graph, wire, points, count)` and `release(graph, wire, shape)`
  (a run of straight wires through bends, and back; `move` keeps a run square). The view's
  write-backs, no edits: `write_size`, `write_offset`.
- Undo: `undo(graph, edits, count)` / `redo(graph, edits, count)` - a group, all or nothing, the version once, an id
  restored past the counter moving the counter past it - and
  `undo(graph, edit)` / `redo(graph, edit)`, a group of one.
- The selection: `select`, `deselect`, `clear_selection`, `set_active`, `selection`, `selected`, `active`.
- The guides' geometry (`docs/diagram.md`, "The guides' geometry"), a pure function:
  `snap_guides(moving, candidates, count, distance, &out)` - `guide_moving_t { box, boxed, points, point_count }`,
  `guide_candidate_t { box, point }`, `guide_box_t { x, y, width, height }`, and `guides_t { dx, dy, snapped_x,
  snapped_y, from_x, at_x, from_y, at_y, lines, gaps }` (`from` / `at`: where the winning line lands) of `guide_line_t { axis, at, from, to }` and `guide_gap_t { axis, from, to, mark }`.
- Walks: `net(graph, start, &out)` (sorted), `within(graph, x, y, width, height, wholly, &out)` (id order),
  `run_of(graph, wire, &wires, &run)` (`run_t { id, from, to }`), `is_bend(graph, joint)`.
- Copies: `copy(from, &to)`, `extract(from, ids, count, &to)`, `merge(&into, from, dx, dy, &map, &edits)`.
- A graph in any format (`docs/diagram.md`, "A graph in any format"): `graph_records_t { next, nodes,
  node_count, ports, port_count, joints, joint_count, wires, wire_count }`, `graph_records(graph)` (spans valid until the
  next edit), `graph_restore(records, &graph)` - all or nothing, the caller's graph kept, `next` 0 just past the highest
  id; every record asked the one rule every add, undo and redo asks, refused naming its kind and id.
- The form: `graph_write(record, graph)`, `graph_read(record, &graph)` - the door's client: all or nothing, refused with its line.
- The router (`docs/diagram.md`, "The router"): `router_t` (`router_free`, `router_copy`),
  `route_obstacle_t { id, x, y, width, height }`, `route_end_t { id, obstacle, x, y, side }`,
  `route_connector_t { id, from, to }`, `router_options_t { flow, grid, margin, spacing, bend_penalty, expansions }`;
  `route(router, obstacles, count, connectors, count, options)`, and with runs `route(router, obstacles, count, connectors,
  count, runs, count, options)` (`route_run_t { id, from, to, points, count }`: fixed, never searched), `route_input(graph,
  options, &obstacles, &connectors, &runs = null, &run_points = null)` (any list may be null), `route(router, graph, options)`, `route_searches(router, obstacles, count,
  connectors, count, options)` (what a `route()` of that input would search); `routed(router, connector, &count)` (`route_point_t { x, y }`),
  `route_marks(router, &count)` (`route_mark_t { kind, connector, x, y }`, `route_mark_kind_t { hop, dot }`),
  `router_statistics(router)` (`router_statistics_t { connectors, searched, unrouted, expansions, nudged,
  largest, orders_exact, orders_heuristic, largest_order, room_repairs, corner_drops, mover_channels, largest_movers,
  movers_unpriced, largest_channel, refused, channel_too_large }`); `route_overlaps(routes, count, obstacles, count, &out)` (`route_polyline_t { id, from, to, points,
  count, from_obstacle, to_obstacle }` - an end's lead inside the obstacle it belongs to no `through`), `overlap_t { kind, first, second }`, `overlap_kind_t { shared, through, nodes }`).
  `ROUTER_GRID`, `ROUTER_EXPANSIONS`, `ROUTER_WORKER_CONNECTORS`, `ROUTER_EXACT_ORDER`, `ROUTER_EXACT_MOVERS`,
  `ROUTER_MAXIMUM_CHANNEL_ELEMENTS` (1,024: a channel past it refused, `channel_too_large` beside `refused`).
  **A refused room**: the three `route`s, `router_copy` and `route_input` answer bool. A refused `route`
  leaves the router as it was or empty, never between, with `router_statistics(router).refused`; it is asked again. A
  refused `router_copy` leaves `to` empty; a refused `route_input` gives each list back to its length. A refused
  `route_searches` answers every connector.
- The separation (`docs/diagram.md`, "The separation"): `separation_options_t { margin, header, flow }` (`flow`
  the graph's door: the runs its places move kept square, ports where they stand),
  `separation_box_t { id, x, y, width, height, fixed }`, `separation_place_t { x, y, trapped_x, trapped_y }`,
  `separation_corner_t { x, y }`; `bool separate(boxes, count, options, out, corner, allocator)` (one level; refused,
  false with `out` each box where it was given);
  `bool separation_plan(graph, held, count, options, &out)` (`separation_move_t { id, x, y, width, height }`, in id
  order) and `bool separate(&graph, held, count, options, &edits)` (the plan applied, one event a record); `bool separation_plan(nodes,
  node_count, joints, joint_count, held, count, options, &out)` - the plan over records, what a worker plans from,
  checked in O(n) and refused whole through `error()` where no graph could hold them; `bool node_overlaps(graph, margin,
  &out)` (`overlap_kind_t::nodes`, siblings nearer than the margin). **A refused room**: each answers
  false with nothing of a plan - `out` at the length it had, no edit made.
- The view (`ui::`; `docs/ui.md`, "The diagram view"): `diagram_view_t { x, y, zoom }` (the caller's;
  `= {}` fits), `diagram_options_t { flow, ground, grid, major, snap, header_zoom, margin, minimum_zoom, maximum_zoom,
  marquee_wholly, overview, overview_corner, interactions, read_only, clipboard_format, meaning, user_data, box, source }`
  (the rest of the fields are below; `ground` a `diagram_ground_t { lines, dots, none }`, `overview_corner` a
  `diagram_corner_t { bottom_right, bottom_left, top_right, top_left }`, and every field `{}` takes the view's own
  number: `DIAGRAM_GRID`, `DIAGRAM_GRID_MAJOR`, `DIAGRAM_HEADER_ZOOM`, `DIAGRAM_MARGIN`, `DIAGRAM_MINIMUM_ZOOM`,
  `DIAGRAM_MAXIMUM_ZOOM`; with `DIAGRAM_ZOOM_NOTCHES`, `DIAGRAM_VIEW_SECONDS`, `DIAGRAM_FIT_PADDING`,
  `DIAGRAM_NUDGE_FACTOR`, `DIAGRAM_FRAME_PADDING`, `DIAGRAM_MINIMUM_FRAME`, `DIAGRAM_RESIZE_GRAB`,
  `DIAGRAM_OVERVIEW_WIDTH` / `HEIGHT` / `CELL`, `DIAGRAM_DUPLICATE_OFFSET`, `DIAGRAM_LINE_SPACING` and
  `DIAGRAM_DOT_SPACING` - `docs/ui.md`, "The view's numbers"; **held**: a `grid` that is not finite is
  `DIAGRAM_GRID`, one too fine for 64 levels of `major` to reach the ground's spacing is drawn at that spacing, and a
  view far past a line index of 2^53 draws its ground at that bound),
  `diagram_event_t` (`edits` / `edit_count` with `committed` - the gesture's net group, two that end in one frame's
  events one group in the order they were made, in frame memory through the next frame - `changed`, `cancelled`, `selection_changed`, `view_changed`, `zoom_changed`, the pointer, `activated`,
  `context_menu` - on a node, on a wire (`wire`: a right press selects it first where it is not,
  as a node's does - a menu is about what it was opened on) or on the ground - `double_clicked`, `renamed`, `pasted`
  with `meaning` and `map`), `begin_diagram`, `diagram_seen`,
  `begin_diagram_node` (`diagram_detail_t { none, header, whole }`; `end_diagram_node` only after `header` or `whole`),
  `end_diagram`; `diagram_fit`, `diagram_reveal`, `diagram_zoom_to`, `diagram_step_zoom`, `diagram_frame_selection`,
  `diagram_rename`, `diagram_to_screen`, `diagram_from_screen`; `DIAGRAM_PAN | ZOOM | WHEEL_ZOOM | SELECT | MOVE | EDIT`
  and `DIAGRAM_INTERACTIVE`. `diagram_options_t::guides` (a drag and the pen line up with what is
  seen, within `DIAGRAM_GUIDE_DISTANCE` points, drawn in `diagram.guide` `DIAGRAM_GUIDE_WIDTH` points wide; Command sets
  the grid and the guides aside),
  and `diagram_align(view, alignment)` / `diagram_distribute(view, axis)` on the view's selection.
- The ports and the wires: `diagram_options_t` grows `kinds` / `kind_count`
  (`diagram_kind_t { name, paint, width, dash, gap }`, copied at begin_diagram), `wire_run`, `arrow`, `hide_unconnected`,
  `accepts` (`diagram_accepts_t`, the app's word beyond `can_connect`), `wire_shape` (a connection the view makes: `{}`
  a curve) and `tool` (`diagram_tool_t { select, wire, app }`: the view as it is, the pen, or the app's - the left's press on anything of the view's own told as `pressed` and acted on by nothing);
  `diagram_event_t` grows `hovered` / `pressed` / `pressed_button` (`diagram_hit_t { element, id, x, y, along,
  length }`) and `wire_dropped` with `dropped_from`, `dropped_wire`. `diagram_port(builder, view, port, { inside })` -
  after a row's control, a `row` port's row; `begin_diagram_marker` / `end_diagram_marker`
  (`diagram_marker_options_t { box, x, y, wire, along, align_x, align_y, item, upright }`, an item of the app's at a point
  or along a wire's route as this frame draws it); `diagram_hit_at(builder, view, x, y, tolerance_points, &hit)` - the one
  answer `hovered` and `pressed` are told, of what the last frame drew - and `diagram_wire_point`, and
  `diagram_wire_route(builder, view, wire, &out)` (a wire's route as the last frame drew it, what
  `diagram::own` takes to keep it). `DIAGRAM_PORT_SIZE`,
  `DIAGRAM_WIRE_WIDTH`, `DIAGRAM_WIRE_GRAB`, `DIAGRAM_CURVE_SHARE`, `DIAGRAM_CURVE_FLOOR`, `DIAGRAM_ORTHOGONAL_LEAD`,
  `DIAGRAM_JOINT_SIZE`, `DIAGRAM_ARROW`.
- A wire's own look, and flow: `diagram_options_t::wire_look` (`diagram_wire_looks_t`, `bool
  (*)(void *user_data, diagram::wire_t, diagram_wire_look_t *out)`, with the options' `user_data`: asked as the view
  draws, once a frame per wire drawn, a run by its id, never a wire culled; it declares nothing) answering
  `diagram_wire_look_t { paint, width, dash, gap, flow }` - field by field over the kind's, then `diagram.wire`'s - and
  `diagram_flow_t { speed, pattern, period, paint }` (`diagram_pattern_t { dashes, dots, arrows }`; `speed` diagram
  units a second from the `from` end, negative back, 0 none; `period` `{}` = `DIAGRAM_FLOW_PERIOD`; `paint` `{}` =
  `diagram.flow`'s look, else the wire's paint halfway to the theme's text); `diagram_wire_drawn(builder, view, wire,
  &out)`, the look the last frame drew a wire in, resolved. `DIAGRAM_FLOW_PERIOD`, `DIAGRAM_FLOW_FLOOR`,
  `DIAGRAM_FLOW_DOT`, `DIAGRAM_FLOW_CHEVRON`.
- The wires routed (`docs/ui.md`, "The diagram view"): `diagram_options_t` grows `overlaps`
  (`diagram_overlaps_t { wires, nodes }`, `{}` neither: the view as it was), `hops`, `dots` and `jobs` (the pool a
  routing too large for a frame goes to, `{}` the main thread always); `diagram_overlaps(builder, view, &out)` -
  `diagram::route_overlaps` over the routes the last frame drew, among the obstacles they were drawn among.
  `DIAGRAM_HOP`.
- The nodes moved apart (`docs/ui.md`, "Nodes moved apart"): `overlaps.nodes` separates where an
  overlap is made, eases what it moves and previews a held move or resize in the named style `diagram.separation`;
  `diagram_separate(builder, view, held, count)` - the app's door, by the next begin_diagram at rest, its own group;
  `diagram_overlaps` appends the node pairs of what the last frame drew at a margin of 0.
- The looks and the symbols (`docs/ui.md`, "The looks and the symbols"): one precedence - the
  app's word (a kind's paint, width and dash, a node's accent) over the look over the flat; `diagram_kind_t` grows
  `figures`, `icon`, `icon_wired` (a port's mark as its kind's figure, hollow then filled); `diagram_node_options_t`
  grows `figures`, `icon` (a symbol: the node drawn as that figure, turned and mirrored with it, no frame or header of
  the view's); `diagram_label(builder, view, text, diagram_label_options_t { side, offset, gap, id, key, source })` - a
  part's words beside it, upright, placed by `diagram::place`'s mapping, hit as its node. Names `diagram.symbol`,
  `diagram.pin`, `diagram.label`, `diagram.ground.minor`, `diagram.frame` hovered (a frame lit), and a header's or a
  frame's `text`.
  `DIAGRAM_SEPARATION_WORKER_NODES`.

## application

The process: SDL, the event pump, time. Windows are handles; input is per window. See
`application.md` for the scaling model, window state and custom titlebars.

- `description_t { allocator, no_gamepads, app_answers_quit, app_answers_close_key }` (`no_gamepads`: the process takes
  no gamepad - the subsystem is not started, none is opened or polled; `app_answers_quit`: the OS's quit -
  Command+Q, the Dock's Quit, a logout, SIGINT and SIGTERM - and a quitting window's close are told as `quit_requested`
  events and end nothing, the app ending the loop with `request_quit` once it has asked what it asks;
  `app_answers_close_key`: Command+W is the app's alone - on macOS the menu bar's Close gives up its key
  equivalent, settled at every init; elsewhere nothing changes); `init(description = {})` /
  `shutdown()` (closes windows still open).
- The app's own menu bar: `menu_bar_t { menus, menu_count }`, `menu_t { title, items, item_count, role }`,
  `menu_item_t { id, label, key, modifiers, role, disabled, checked, separator, items, item_count }`, `menu_role_t`
  (`none`; Edit's `undo`, `redo`, `cut`, `copy`, `paste`, `select_all`; the app menu's `about`, `settings`, `quit`; a
  menu's `window`, `help`); `set_menu_bar(bar)` - every frame is fine: the OS's bar made again only where its shape
  changed, an item's state moved where it stands; a bar of no menus, and `shutdown`, give the platform's back - and
  the event `menu_chosen` (`menu_item`, `menu_role`, `window` the app's key window or none). A key the bar holds is
  answered once: its key down, repeats and up are not told. Edit's roles are the ui's: a role chosen
  is the role's chord to the key window's focused item, through the keys it declared, and the bar shows a role enabled
  where that item declared the chord last frame. macOS only so far; elsewhere nothing is shown or held.
- `window_t`; `window_description_t { title, width, height, fixed_size, fullscreen, no_high_dpi, hidden, no_quit_on_close,
  positioned, x, y, display, borderless, custom_titlebar, maximized, minimized, always_on_top, transparent, utility,
  parent, minimum_width, minimum_height }` (default: centred on the primary display);
  `make_window(description)`, `destroy(window)` (its children go with it, as SDL destroys them, their handles stale;
  what is bound to one is let go first, as for the window), `is_valid(window)`, `window_count()`, `focused_window()`,
  `close_requested(window)` (this frame; the close button also requests quit unless `no_quit_on_close` - the one
  rule, SDL's own quit on the last visible window's close being turned off by `init`).
- **The loop**, in two forms made of one **iteration** - the temporary allocator rewound, the OS pumped, the clock
  moved on, the events the pump left told once, every system's update run (worker results, the mixer, a watcher's
  scan). **A frame follows an iteration**: every one, but under a row of the pacing that waits for a reason
  (`on_demand`), where an iteration that had nothing for the app is followed by none.
  `run(frame, user_data = nullptr)` with `frame_callback_t = void (*)(void *user_data)`: pyco base calls the app's frame
  after each iteration a frame follows and, **while the OS holds the pump** - a window's edge dragged on macOS; a
  window resized or moved, or a menu open, on Windows - on every tick the OS grants, each after a whole iteration of
  its own, so the window is redrawn as it is resized and nothing of the app stands still under the held button. It returns when quit is requested (under `app_answers_quit`, by `request_quit` alone), having called no frame after the iteration that found so; a quit asked
  for while the OS holds the pump is answered when it lets go. Not from inside a frame, and neither are `poll()` and
  `shutdown()` (asserted, refused); a null frame is refused. `poll()` is the same with the app calling its own frame,
  `while (application::poll()) { ... }` - iterations until one a frame follows, the code after it being that frame
  and `events()` that last iteration's: for a test, a headless tool, a program small enough not to care - it cannot
  draw while the OS holds the pump. Returns false once quit was requested. `request_quit()`. What runs
  inside the pump (a hit test, a clipboard provider) keeps nothing in `allocator_temporary()` past its own return.
  `docs/application.md` has the chapter.
- **Pacing**: `activity_t { foreground, background, unseen }` (`ACTIVITY_COUNT` of them) - the process's, decided once an iteration after its
  events. A window is **on show** where the app has it so (made shown or `show()`n, not `hide()`n since; a child goes with its parent, and is not on show under one the app hid). `unseen`
  first: a window on show, and nobody can see any on show - each minimized, occluded, or hidden by the OS with the
  application (Command-H) - whether or not the application is the one in front; then `foreground` (the application
  is the one in front: the platform's word on macOS, a window with the keyboard elsewhere; its own dialogs in front
  of it are still in front), else `background` (a process with no window on show among them). `activity()`;
  `activity_changed` (`event_t::activity`, always told). `pacing_t { maximum_rate, on_demand, uncapped }`,
  `set_pacing(activity, pacing)`, `set_pacing(pacing_table_t { foreground, background, unseen })` - all three rows,
  one left out `{}` - and `pacing(activity)`, the row as the app said it. The three common rows as constexpr
  values: `pacing_capped(rate)`, `pacing_on_demand(rate = 0)`, `pacing_uncapped()`; a tool is
  `set_pacing({.foreground = pacing_on_demand(), .background = pacing_on_demand()})`, a game says nothing.
  **`{}` in a row is nothing said, and the level has the library's own**: none in front; `BACKGROUND_RATE`
  (30) behind another application **with a window on show** - a process with none, a headless tool or a
  selftest, is not held; `UNSEEN_RATE` (30) where nobody can see a window. A rate said is that rate, above the
  level's own or below it; **`uncapped`** is no ceiling at all, the library's neither, wins over a rate said
  beside it (both kept as given) and is how "no cap" is said: a rate that is no rate - negative, not a number,
  or one whose period cannot be counted on the clock, an infinite one or a billion among them - is nothing said.
  `maximum_rate(activity)`: the rate the loop is held to at a level as things stand, the row's or the level's
  own, 0 = not held; it moves with no change of activity when the app shows or hides a window behind another
  application. The slot is laid again only where the rate in force is another, so a row said again unchanged -
  a table said every frame - keeps the grid.
  **`maximum_rate`** (frames a second at most; 0 = the level's own) puts the begins of iterations on a grid of slots
  `1 / maximum_rate` apart, kept by a begin within an eighth of a period after its slot and taken up by a later
  one as though it had begun an eighth late, so while the level stands two frames are never nearer than seven
  eighths of a period (and a cap whose eighth is shorter than the machine is late runs under itself: there is no
  busy wait); the OS is answered while the loop waits, the events are told at the slot, and **a change of activity
  ends the wait**, whatever the slot - its frame, begun before its slot, takes the grid up afresh. A cap is for less than the
  display gives (at its own rate the two beat); through a resize it lands on the OS's sixty ticks a second (30 is
  30, 45 is 30). **`on_demand`** turns the loop only for a reason - an event, `wake()`, a frame asked by a time
  (`request_frame`), a worker's result handed to the main thread, a dialog's answer, a watcher's next look, a
  change of activity, a quit signal, the first turn - and the process sleeps otherwise. **A turn is a frame only
  where it has something for the app**: it told an event (`event_count()` not 0), a `wake()` or a `request_frame`
  come due asked for it, a job ran on the main thread, a dialog's answer was delivered, a watched file was found
  changed, or it is the first; a turn that served a system and found nothing - a watcher's look that saw no
  change, a pump made to look for a pad, a stick's motion - runs its updates and calls no frame. So whatever an
  iteration handed the app, the frame that reads it follows that very iteration. Beside a cap both hold, and the
  grid is of turns: a reason for a frame just after a turn that was none waits what is left of a period. A watcher
  keeps the loop at four turns a second, an open pad at a pump every `PACING_SLICE`, a started gamepad subsystem at
  one every three seconds; `no_gamepads` and no watcher is a process that does not wake. The platform's own wait
  on macOS; elsewhere sleep in slices, a poll at the slice's rate. **`wake()`**: any thread, a turn now and a
  frame after it; many before a turn are one, none is lost, its caller waits on nothing; not for a signal handler.
  **`request_frame(seconds = 0)`**: main thread, after `init` (refused before it) - a frame once that long has
  passed, where none comes sooner; the nearer of several wins, a time below nothing is now, and **a time of no
  end asks nothing** (infinity, or more seconds than the clock can count: what was asked before it stands); it
  stands until a frame is about to be called and is put down there, so it is no timer: asked inside a frame it is the next
  frame's, asked by a callback an iteration delivers (a job on the main thread, a dialog's answer) it is put down
  by the frame that follows that iteration, and a frame that still wants one asks again. How an app at
  `on_demand` draws what no event announces - an animation, a clock, a stick it reads. Under a cap the frame is at
  the slot at or after its time; under a row that does not wait it changes nothing. A `ui::context_t` made
  while the application is up asks for its own (`ui::next_frame`, below).
  **`demand() -> demand_t { frame, turn, gamepad, woken, reasons }`**: main thread, read at a frame's
  end - the seconds to the frame `request_frame` asked for, to a system's asked turn (a watcher's look or settle) and
  to the gamepad search's next pump (infinity for none), whether a wake waits, and `reasons`, the `DEMAND_FIRST /
  EVENT / WAKE / ASKED / DELIVERED` bits of what this frame's iteration had for the app - **worked out as `on_demand`
  would whatever row is in force**, so a walk held to a cap reads it; a turn with no frame counts.
  `next_turn(demand)`: the nearest of the three times, 0 where woken. **One verdict of rest** for every `--rest`
  walk: `rest_t { begun, began, held, next, asker, reasons }`, `rest_begin(&rest)` as a state begins - **its window
  from its first frame judged**, setup before that frame not being the state's rest - `rest_judge(&rest,
  next_ui) -> rest_verdict_t { waiting, at_rest, not_at_rest }` at each frame's end with the minimum of every
  context's `ui::next_frame` - at rest at a frame with `reasons` 0 whose nearest asking is past `REST_WINDOW` (2 s)
  or never, failed where none comes within it, `asker` (`rest_asker_t { none, ui, frame, turn, gamepad, woken }`)
  naming what asked - and `rest_describe(rest, allocator)`, those words for the walk's line.
  **A window nobody can see is not drawn** -
  `graphics::begin_window` false and a software `ui::present` nothing, but for the frame a screenshot was asked
  of - and an unseen process whose row says no rate is held to `UNSEEN_RATE` (30, a ceiling the OS may lower).
  Config: `application::BACKGROUND_RATE`, `UNSEEN_RATE`, `PACING_SLOT_TOLERANCE` (an eighth), `PACING_SLICE` (8 ms),
  `PACING_LAST_STEP` (1 ms), `GAMEPAD_ENUMERATION_INTERVAL` (3 s). `pyco_sdl.h` says what a thread that reaches
  SDL directly owes the loop.
- **The display**: it may sleep where nothing is said, as the OS's settings say - `init` says so to SDL, at every
  init (an environment variable `SDL_VIDEO_ALLOW_SCREENSAVER` outranks it, the person's word).
  `keep_display_awake(bool)`: main thread, after `init` (refused before it) - the process's one word, a game's while
  it is played and a player's while it plays, the app's alone (pyco base takes it for nothing and lets nothing go
  behind it, a program nobody can see included); `shutdown` gives it back. `display_kept_awake()` asks SDL and keeps
  no copy. macOS: a power assertion; Windows: `SetThreadExecutionState`; X11 and Wayland: an inhibit over D-Bus, else
  the X screen saver suspended (its thirty-second nudge made from the pump, so not while an `on_demand` loop rests)
  or Wayland's idle inhibitor (nothing held until a window exists).
- Time: `time()` (seconds since init; an iteration's - it moves every iteration), `delta_time()` (seconds from the
  last frame to this one, whatever turns that were no frame came between) and `frame_index()` (frames called since
  init, this one counted). The last two are a frame's: they move as one is about to be called - before `run`'s
  frame, as `poll()` returns true - and not for the iteration that finds quit, so what an iteration runs before its
  frame (a system's update, a job on the main thread, a dialog's answer) reads the last frame's.
- Size and scale (points everywhere except `pixel_size`): `window_size(window, ...)`, `pixel_size`,
  `pixel_density` (pixels per point), `content_scale` (for sizes in points: the ui's layout), `dpi_scale`
  (= pixel_density * content_scale, for sizes in pixels), `set_title`, `has_focus`.
- Displays: `display_count()`, `display(index) -> display_t { name, bounds, usable_bounds, pixel_width, pixel_height,
  pixel_density, content_scale, refresh_rate, primary }` (index 0 = primary), `window_display(window)`.
  **a window's place**: `window_place_t { rectangle, display[64], display_bounds }`, `place_of(rectangle)`
  (the display holding its centre, else the primary) and `place_on_display(kept)` (the display of its name - of two,
  the one whose bounds match - else the primary; the rectangle moved with the display's origin, no larger than its
  usable bounds and inside them). The dock's floating spaces go through the same two; the platform keeps no window on
  a display itself. **A kept place that is no place** - any of the rectangle's or the kept bounds'
  floats not finite, or a width or height not above 0 - is said and answered as the primary display's usable bounds,
  its name and its bounds. **With no display to ask**, such a place, or one whose edges an int32 cannot hold, is said
  and answered `{}`; a place is answered as kept.
- State: `set_size`, `window_position` / `set_position`, `center`, `set_minimum_size`, `set_maximum_size`, `show`,
  `show_without_activating` (on show, the keyboard left where it is, by SDL's hint around that show alone),
  `hide`, `raise`, `minimize`, `maximize`, `restore`, `set_fullscreen`, `set_bordered`, `set_resizable`,
  `set_always_on_top`, `set_opacity`, `flash`, `set_focusable` (a window not focusable is shown in
  front and never key - `window_description_t::not_focusable` says it at its making, since a window made while a drag
  is held that took the keyboard would end the drag; `raise` makes a focusable one key); `is_visible`, `is_minimized`, `is_maximized`, `is_fullscreen`,
  `is_borderless`, `mouse_inside`; `is_occluded` (the OS says nobody can see it - covered whole, on another desktop;
  of a window on show, never of one the app hid; macOS, X11 and Wayland say, **Windows never does** and answers false).
- Custom titlebar: `set_custom_titlebar(window, bool)`, `set_titlebar_height(window, points)` (a taller bar than the
  system's; macOS centres the system buttons in it, 0 restores), `titlebar_metrics(window) -> titlebar_metrics_t { height,
  left_inset, right_inset, system_buttons }`; hit testing: `set_hit_test(window, callback, user)` (null clears) with a
  `hit_test_callback_t`, `hit_test_t callback(window, vector2_t point, user_data)` -> `normal | draggable | resize_*` -
  the point in points, run on the main thread inside the loop's pump.
- Cursor (process-wide): `cursor_t { arrow, text, wait, crosshair, progress, resize_nwse / nesw / ew / ns, move,
  not_allowed, pointer, resize_nw ... resize_w }` (`CURSOR_COUNT` of them), `set_cursor(cursor)`, `show_cursor(bool)`,
  `cursor_visible()`.
  `show_message_box(window, message_box_t { information, warning, error }, title, message)` (modal).
- The application's icon (process-wide): `set_icon(image)` - one square `image_t`, 512 pixels or more,
  copied; the sizes 16 to 512 made from it by `image_thumbnail`, never enlarged, the 32 the 1x one. macOS's Dock tile
  and Command-Tab, every window's own on Windows and Linux; the later call wins; the process's until it ends, an init
  starting from the platform's own; nothing is written. False, with `set_error`, before init, for an empty or non-square image. See application.md.
- Keyboard: `key_down/pressed/released(window, key_t)` by the key's **position**, `modifiers()` (`MODIFIER_*` flags,
  process-wide). `MODIFIER_COMMAND` is the platform's command key - `MODIFIER_SUPER` on macOS, `MODIFIER_CONTROL`
  elsewhere - the one the editing core, the menu bar's Edit roles and every component's chords are made with. `key_t` values are SDL scancodes / USB HID usage IDs: `key_t::a`, `key_t::digit_1`,
  `key_t::f12`, `key_t::keypad_enter`, `key_t::left_control` ... - below `KEY_COUNT` (256).
  **A chord matches the letter the layout types**: `event_t::chord_key` on a key_down / key_up - the letter
  a letter key types (on macOS with Command held: what the menu bar matches), every other key its position, kept from
  the press to the release; none for a letter's place that types no letter, which matches no chord. The ui's chords,
  the editing core's, the code editor's and the menu bar's all read it. `chord_pressed(window, key)` - pressed this
  frame by it, for an app's own shortcut. `chord_label(key, modifiers, buffer, size) -> size_t` - the chord as the
  person's keyboard types it ("⌘Z" on macOS, "Ctrl+Z" elsewhere), the whole label or an empty one.
  **`event_t::time`** is when the event happened, in seconds on `now()`'s clock: the platform's own stamp (SDL's)
  moved onto it, never after now(), or now() for an event made without one. A tap is measured by it, not by a frame.
- **The leader** (ui): a modifier tapped alone - `MODIFIER_COMMAND`, Command on macOS and Control elsewhere - then a key
  (Space) within `key_seconds`, never the chord. `set_leader(context, leader_t { modifier, key, tap_seconds (0.25),
  key_seconds (0.4), hint_seconds (0.3), place })` and `set_leader_rows(context, rows, count)`, the app's table of
  `leader_row_t { keys[LEADER_DEPTH], shift, command, label }`: a leaf's command is reported once, a row with command 0
  names a group (a prefix a leaf extends). The table is refused whole for a leaf that begins another row, two rows
  alike, a group no leaf extends, a label empty or past LEADER_LABEL_BYTES, more than LEADER_ROWS. `leader(context)`
  after `begin` says what the frame's events did - `{ open, began, ended, typed, typed_count, shift, command, unbound }`
  - and `end_leader` closes it. While open every key is the leader's but the inspector's chord, and none types: Escape
  closes, Backspace steps back a level, a key no row has is swallowed and said; focus lost, a press anywhere (passed on)
  or a preedit end it; no timeout. **The hint panel is the context's own**, drawn at the bottom of its area (center,
  right or left, `LEADER_HINT_MARGIN` in) over the app's layers - the area is the window, or what
  `set_leader_area(context, rectangle)` names in the window's points, so an app keeps it clear of its bars: never on the tap alone, and only after `hint_seconds` with no key - a sequence typed
  from memory shows nothing - but at once for a key no row has. The tap is voided by any key, button, wheel, pinch,
  touch, focus lost or menu item between its down and up, by another modifier held, a preedit open or a drag in play.
  A key the menu bar takes for a **disabled** item is told to nobody and voids nothing - the one way a chord can still
  look like a tap. **Sticky Keys** latches a tapped modifier, so the leader cannot open there: every row's command
  wants a menu item and an ordinary chord too.
- Mouse: `mouse_position/delta/wheel(window)` (points), `mouse_down/pressed/released(window, mouse_button_t)`,
  `set_mouse_relative(window, bool)` (grabs the pointer: hidden, no window edge to stop it, motion keeps arriving as
  `mouse_delta`), `set_mouse_position(window, point)` (points; SDL leaves a released grab wherever the motion took it,
  so a gesture that grabs remembers the press position and writes it back), `capture_mouse(window, bool)` (holds the
  pointer with **no** button down - an eyedropper after a click; a held button already holds it through SDL's auto
  capture, so a drag needs nothing from here; refused, with an error, while no window of the app has the keyboard
  focus; process-wide underneath).
  `mouse_button_t { none, left, middle, right, x1, x2 }`, `MOUSE_BUTTON_COUNT` (6).
- The wheel's source: `wheel_source_t { unknown, notched, continuous }` on every `mouse_wheel` event
  (`event_t::wheel_source`) - what made it, where the platform says. A mouse's wheel is `notched`; a trackpad, a
  Magic Mouse and momentum are `continuous`; and the deltas alone cannot tell them apart, since a Magic Mouse has no
  fingers on a pad and moves whole points often enough. macOS says, from AppKit's own report on the scroll (precise
  deltas, a phase, a momentum phase), which SDL reads and drops - an SDL event watch reads it back while AppKit is
  still dispatching the scroll. Everywhere else, and on every wheel event a program pushed itself, it is `unknown`,
  and a consumer infers: the ui core takes a whole delta with no fingers on a pad for a notch.
  **And how far**: `event_t::wheel_points_x`, `wheel_points_y` and `wheel_has_points`. A delta is notches - or, on
  macOS from a precise device, SDL's tenth of the distance AppKit asked for - so where the platform says the distance
  outright (a scroll with precise deltas: a trackpad's swipe, a Magic Mouse, the glide after either) the event
  carries it as said: window points, the delta's signs, acceleration and momentum in the number. Not on every
  `continuous` event, and on none a program pushed. `mouse_wheel(window)` stays the deltas' sum. The ui scrolls by
  it: `ui::item_t::wheel_points` is a frame's wheel as a distance - each event's own points where the platform said
  them, else its deltas as notches of `WHEEL_SCROLL_POINTS` - in `wheel`'s signs, for an item that scrolls for itself.
- **Where in a swipe**: `wheel_phase_t { unknown, fingers, glide }` on every `mouse_wheel`
  event (`event_t::wheel_phase`) and `event_t::wheel_gesture`, the swipe's number - one for a swipe and the glide
  after it, the next swipe the next, 0 for no swipe (a mouse's notch, a pushed event, every platform but macOS: Windows'
  wheel says no phase, and SDL 3.4 leaves Wayland's axis source and stop unimplemented). `init` asks SDL for the glide
  (`SDL_HINT_MAC_SCROLL_MOMENTUM`, which SDL turns off), so a swipe on macOS coasts after the fingers lift as it does in
  every native view. SDL drops a wheel event that travels nowhere, which is what a swipe's touch, its lift and its
  glide's end are, so there is no began and no ended on the event: the number is kept from AppKit's own report on every
  scroll, through a local event monitor, and a new number is the beginning. `wheel_gesture()` -> `wheel_gesture_t {
  serial, phase }` is the swipe as it stands now, its touch and its two ends included - unknown for a moment between
  the lift and the glide's first event, the serial saying they are one swipe.
- Touch and gestures: `finger_count()` / `finger_count(touch_device_t)` (fingers resting on a touch device **now**,
  process-wide - a trackpad's fingers are on a pad and not on any window), `pinch_scale(window)` (the net of this
  frame's pinch updates, **1 when there was none**, so a zoom multiplies by it) and `pinching(window)` (the gesture is
  in flight, which persists across frames as a held button does). `touch_device_t { none, direct, indirect_absolute,
  indirect_relative }`: a `direct` device is a touchscreen, whose finger has a place in the window; an indirect one is a
  trackpad. pyco base synthesises no press and no wheel from a finger - **a two-finger drag on a macOS trackpad already
  *is* the wheel**, so nothing has to reconstruct a pan - which leaves the count as what these are mostly for: outside
  macOS a wheel event cannot say whether two fingers or a mouse produced it. SDL keeps the finger list, so pyco base does not: it is
  asked, never accumulated, and an event lost to a full queue cannot leave it wrong. macOS needs
  `SDL_HINT_TRACKPAD_IS_TOUCH_ONLY`, which `application::init` sets - without it the backend labels every trackpad
  touch a mouse touch and drops it, and no finger event ever arrives.
- Controllers: `gamepad_count()`, `gamepad_at(index)` -> `gamepad_t`, `gamepad_connected/name(pad)`,
  `gamepad_has_axis/has_button(pad, ...)`, `gamepad_axis(pad, gamepad_axis_t)` ([-1, 1] sticks with **+y down**, [0, 1]
  triggers, the driver's value untouched - a dead zone is the app's decision), `gamepad_button_down/pressed/released(pad,
  gamepad_button_t)`, `gamepad_button_label(pad, button)` (what is printed on *this* pad: "A", "Cross"),
  `gamepad_rumble(pad, low, high, milliseconds)`. `gamepad_axis_t { none, left_stick_x/y, right_stick_x/y,
  left_trigger, right_trigger }` (`GAMEPAD_AXIS_COUNT`, 7); `gamepad_button_t { none, south, east, west, north, back,
  guide, start, left/right_stick, left/right_shoulder, dpad_*, misc, left/right_paddle_1/2, touchpad }`
  (`GAMEPAD_BUTTON_COUNT`, 22) - **face buttons are named by
  position, not by their letter**, since the bottom one is A on an Xbox pad, Cross on a PlayStation one and B on a
  Nintendo one. pyco base opens every pad the OS reports and closes it when it goes: there is no open / close pair and
  nothing to re-open after a cable is pulled. A `gamepad_t` kept across a disconnect goes **stale** rather than naming
  whatever is plugged in next - it answers `false` and 0 - and `gamepad_t{}` answers the same, so a player with no pad
  is not a special case. Index order is not identity: enumerate with it, remember the handle.
- Text input: `start_text_input(window, area)` / `stop_text_input(window)` / `set_text_input_area(window, area)` /
  `text_input_active(window)` - the OS delivers characters and an IME composes only while a session is open; `area`
  (points) is where the candidate window goes. `text_input` events carry committed text, `text_editing` the preedit
  (`text`, `start`, `length`). A ui context runs the session for its focused item.
- Events: `event_count()`, `events()` -> `event_t[]` for this frame (`window`, `type`, ...), `event_type_t`
  (`key_*, text_input, text_editing, mouse_*` (a `mouse_wheel` carries `delta_x`, `delta_y`, `wheel_source` and, where the platform said how far, `wheel_points_x` / `_y` under `wheel_has_points`, and where in a swipe it is, `wheel_phase` and `wheel_gesture`),
  `finger_down / up / move / canceled (`touch_device_id`, `finger_id`,
  `touch_device`, `pressure`, and `x` / `y` in window points on a direct device and [0, 1] on the pad on an indirect
  one), pinch_begin / update / end (`pinch_scale`: the change **since the last update**, and exactly 1 on begin and
  end - SDL sends 0 for both, which is not a scale), gamepad_added / removed / button_down / button_up (no axis event: an axis is
  a value, not an occurrence - poll it), window_resized, window_focus_*, window_close_requested, file_dropped, drop_begin /
  drop_position / text_dropped / drop_complete (a drag from another application: over `window`, at `x`, `y` - the only one
  that says a position - its text once a drop, and over), quit_requested,
  clipboard_updated, window_moved, window_pixel_size_changed, window_scale_changed (scale), window_shown / hidden /
  minimized / maximized / restored, window_mouse_entered / left, window_fullscreen_entered / left,
  window_display_changed, window_exposed (it should be drawn again: uncovered, restored, or after the OS held the loop
  for a resize) / window_occluded (nobody can see it any more) - both as the OS says them, the question being
  `is_occluded` - display_changed, activity_changed (`activity`: the process's level now; no window)`).
  `text` (text_input, text_editing, file_dropped, text_dropped) is temporary-allocated and valid for the frame only.
  **An iteration of the loop keeps `MAXIMUM_EVENTS_PER_FRAME` (512) of what begins or continues something and every event that ends
  something** - a key_up, a mouse_up, a finger up or cancelled, a pinch_end, a pad's button up or the pad gone, the
  pointer leaving a window, a window losing the focus or asked to close, a quit, a drop_complete: what holds something
  on the strength of an end still to come is always told it, and an end may arrive whose beginning was given up. A finger and a
  pinch carry **no window of their own** - the OS names none - so pyco base stamps them with the window the pointer is in,
  the keyboard's when the pointer is over none: that is what makes them route like every other event, since an app and a
  ui context both filter by window and an event carrying none would be seen by neither.
- The system's opener: `application::open_url(string_t url)` hands a link to the browser, the mail client or
  the Finder's opener. **It decides nothing of what may be opened** - which schemes, and whether a file - that is the
  app's, asked before the call. It refuses itself, false + `error()`: empty, past `URL_MAXIMUM` (8192 bytes), a zero
  byte, a control character, bytes that are not UTF-8, and a text that does not begin with a scheme by RFC 3986's
  syntax - so nothing handed over is read as an option. A case takes the call with `_open_url_hook_set` (internal).
- **The file manager's reveal**: `application::reveal_in_file_manager(path)` shows a path selected in the folder that
  holds it - a folder too is selected in its parent, not opened ("Reveal in Finder"). Main thread. Refused before
  anything is handed over, false + `error()`: an empty or relative path, `MAXIMUM_PATH` bytes or more, nothing there
  (asked of the name itself). macOS: NSWorkspace's `activateFileViewerSelectingURLs`. Windows: `SHOpenFolderAndSelectItems`.
  Linux: the folder that holds it opened through the system's opener, nothing selected (FileManager1's `ShowItems`
  needs a D-Bus door pyco base has not). Windows and Linux are written and not compiled here; it shows a window, so
  no case runs it for real.
- Clipboard: `set_clipboard_text(text)`, `clipboard_text()` (temporary copy, valid this frame), `has_clipboard_text()`,
  `clipboard_data(allocator, mime_type, &data, &size)`, `has_clipboard_data(mime_type)`, `clear_clipboard()`.
  **A copy is several flavours of one thing, not one buffer** - tab-separated values *and* `text/html` is what every
  spreadsheet reads on a paste - and the OS replaces the whole clipboard per call, so they are offered together:
  `set_clipboard_data(flavors, count)` copies the bytes now, and `set_clipboard_provider(mime_types, count, provide,
  user_data)` announces the types and produces each one's bytes the first time something asks - which is what a copy of
  a hundred thousand cells wants, since the common case is that nobody pastes it anywhere. The provider is called from
  inside the loop's pump - but on macOS a `text/uri-list` flavour is asked for inside the call itself, SDL writing the
  files to the pasteboard as URLs there and then - and its `user_data` must outlive the copy, the same contract a job's
  has. `clipboard_mime_types(allocator, &out)` is what is on the clipboard now, in the order its owner offered it, so a
  paste walks the list for the first flavour it understands instead of guessing one and testing it. On macOS files
  copied in the Finder answer `text/uri-list` too: SDL makes the list from the pasteboard's file URLs.
- Drag and drop's vocabulary: `DROP_COPY`, `DROP_MOVE`, `DROP_LINK` - what a drop does, a flag set a source
  allows several of and a target performs several of - and the two formats pyco base reads and writes, `FORMAT_TEXT`
  (`text/plain;charset=utf-8`) and `FORMAT_FILES` (`text/uri-list`); the process's own formats,
  `OWN_FORMAT_PREFIX` (config) and a name joined at compile time by `consteval own_format(name)` into a
  `format_name_t<length> { text }`, held in a named constant and read through `.text` - lowercase RFC 6838
  restricted-name characters, a broken prefix or name refused at compile time. A drag's payload is the clipboard's flavours, so a
  source's Copy and its drag are one provider; the ui begins and ends the one drag a process has in flight (ui.md "Drag
  and drop").
- `allocator()` - the allocator given at init (or the default).

## graphics

See `graphics.md` for the model. Every function takes the `context_t` first (shown once here).

- Context: `description_t { debug, driver, frames_in_flight, allocator }`, `create(description = {}) -> context_t`,
  `destroy(context)`, `is_valid(context)`; `swapchain_description_t { depth_format, no_vertical_sync, sample_count, present_mode }`,
  `claim(context, window, swapchain_description = {})` (refuses a window a software `ui` context presents to),
  `release(context, window)`.

- Resources: `make_buffer/texture/sampler/shader/pipeline/compute_pipeline`, `reload(gpu, shader, description)` /
  `reload(gpu, compute_pipeline, description)` (same handle, new code; every shape of every pipeline made from the
  shader is rebuilt, all or nothing, never while another thread records with them), `prepare(gpu, pipeline, pass_info)`
  (builds a pass shape ahead of its first `apply_pipeline`: a pipeline follows the pass it is applied in - a field set
  must agree with it, `error()` naming both and the draws after refused; an unset one follows it - and is built for each
  shape it meets, `MAXIMUM_PIPELINE_SHAPES` at most), `destroy(handle)` (overloaded per
  type), `is_valid(buffer | texture)`, `texture_size`, `texture_info(texture, &texture_info_t)`. `texture_description_t`
  takes `texture_type_t { two_d, two_d_array, cube, three_d }` and `layers`.
- `load_texture(gpu, path, texture_load_description_t{usage, label, allocator})` reads a texture file onto the GPU:
  `.ktx2` with its format, mip levels, array layers and cube faces (the only route for BC1-7 / ASTC, which cannot be
  built from RGBA8 pixels), anything else through `image_load` as rgba8. KTX2 supercompression (Basis Universal,
  zstd) is refused by name rather than half-supported.
- Commands (`commands_t`, the handle every recording call takes; it carries its context): `begin_commands(gpu)` (on the
  calling thread), `submit(commands)` (same thread; the frame's = `end_frame`; false + `error()` when SDL refused it), `is_valid(commands)`, `in_pass(commands)`, `pass_info(commands, &info)` (`pass_info_t { color_formats, color_count,
  depth_format, sample_count, width, height }` of the open render pass - what a pipeline drawing into a pass it did not
  begin has to match; false outside one),
  `in_compute_pass(commands)`, `flush(gpu)` (submits this thread's implicit upload commands; false when SDL refused them). GPU order is submit order.
- Uploads: `update(commands, buffer, data, size, offset)`, `update(commands, texture, data, size)`,
  `update(commands, texture, data, size, texture_region_t)`; the `(gpu, ...)` overloads record into the implicit
  commands (this thread's open frame, else its upload commands - flushed by `flush`, `begin_frame`, or when a jobs
  worker finishes a top-level job). Per-thread staging, any thread.
- Texture operations (outside passes): `copy_texture(commands, from, to, texture_copy_t = {})`,
  `blit_texture(commands, from, to, texture_blit_t = {})`, `generate_mipmaps(commands, texture)`; `(gpu, ...)` overloads
  as for uploads.
- Readback: `read_texture(gpu, texture, allocator, &image, region = {})` (RGBA8 conversion, one 2D plane),
  `read_texture(gpu, texture, allocator, &data, &size, region = {})` (raw bytes, any non-depth format); the region is
  `update`'s `texture_region_t` - zero sizes mean the whole level, one texel is a 1x1 region (GPU picking),
  `read_buffer(gpu, buffer, allocator, &data, &size, offset = 0, length = 0)` (flush this thread's uploads, wait for the
  GPU), `screenshot(gpu, path)` (recorded into the frame, saved after its submit). Without a wait:
  `request_read(commands | gpu, texture, region = {})` / `request_read(commands | gpu, buffer, offset = 0, length = 0)`
  -> `read_request_t` (the download joins those commands' copy pass, or the implicit commands'), `read_ready(gpu,
  request)` (never waits), `read_wait(gpu, request)` (flushes this thread's implicit upload commands; refuses other
  commands not yet submitted), `read_take(gpu, request, allocator, &data, &size)` / `read_take(gpu, request, allocator,
  &image)` (refused until ready; frees the request), `destroy(gpu, request)`, `is_valid(gpu, request)`;
  `MAXIMUM_READ_REQUESTS` untaken a context, the rest freed at `destroy(gpu)` and said.
- Frame: `begin_frame(gpu) -> commands_t frame` (invalid handle = skip the frame), `begin_window(frame, window)` /
  `end_window(frame)` per claimed window, `current_window(frame)`, `end_frame(frame)` (false + `error()` when SDL refused the submit). Pass: `begin_pass(commands,
  description)` (`pass_description_t::depth_only`: a pass of depth alone, no color target at all - `pass_info` says
  `color_count` 0 and the depth target's size), `end_pass(commands)`.
- Draw state (all `(commands, ...)`): `apply_pipeline`, `apply_bindings`, `apply_uniforms(stage, slot, data, size)`,
  `viewport` (refused, `error()` saying so, past the level drawn into), `scissor` (cut to it; one that holds nothing draws nothing until the next), `draw(first, count, instances, first_instance)`, `draw_indexed(first_index, count, vertex_offset, instances, first_instance)`,
  `draw_indirect(buffer, offset, draw_count)` / `draw_indexed_indirect` (`indirect_draw_t` / `indirect_indexed_draw_t`
  records, `BUFFER_USAGE_INDIRECT`), `apply_stencil_reference(value)`. `pipeline_description_t` carries the stencil
  state (`stencil_test`, `stencil_front` / `stencil_back` as `stencil_face_t { compare, fail, depth_fail, pass }`, each
  operation a `stencil_operation_t { keep, zero, replace, increment_clamp, decrement_clamp, invert, increment_wrap,
  decrement_wrap }` - `replace` writes the reference value -
  `stencil_two_sided`, read / write masks) and the depth bias (`depth_bias_constant` / `depth_bias_slope` /
  `depth_bias_clamp`, enabled by a non-zero constant or slope; `depth_clamp` clamps instead of clipping at the
  near / far planes).
- Frame captures: `push_debug_group(commands, name)` / `pop_debug_group(commands)` / `insert_debug_label(commands, text)`.
  A pass with a `label` pushes and pops one around itself, so its name shows in Xcode / RenderDoc / PIX; these group
  anything coarser or finer. Push and pop must balance, on the thread that began the commands.
- Compute (all `(commands, ...)`): `begin_compute_pass(description)`, `end_compute_pass`, `apply_compute_pipeline`,
  `apply_compute_bindings(stage_bindings_t)`, `dispatch(groups_x, groups_y, groups_z)`, `dispatch_indirect(buffer, offset)`
  (an `indirect_dispatch_t` record); uniforms via
  `apply_uniforms(shader_stage_t::compute, ...)`. `compute_pipeline_description_t` carries code, six counts and
  `threadgroup_size[3]`; `compute_pass_description_t` the read-write textures / buffers, consecutive from slot 0 and
  fixed for the whole pass - `compute_texture_binding_t { texture, mipmap_level, layer, cycle }` (the texture needs
  `TEXTURE_USAGE_STORAGE_WRITE`) and `compute_buffer_binding_t { buffer, cycle }` (`BUFFER_USAGE_STORAGE_WRITE`).
- Records (per-draw data, `records_t`): `make_records(gpu, {stride, capacity, label})`, `destroy`, `is_valid`,
  `append(gpu, records, data, size)` -> the first record's index (`RECORD_NONE` on failure; main thread, between passes),
  `records_buffer(gpu, records)` (bind as a storage buffer; stable across growth), `records_count`; the shader reads
  `@record_index`, draws pass it as `first_instance`; reset at `end_frame`, uploaded at the next pass.
- Queries: `swapchain_format(gpu, window)`, `swapchain_size(frame, ...)` / `backbuffer(frame)` / `swapchain_depth(frame)`
  (the frame's current window), `swapchain_depth_format(gpu, window)`, `shader_formats` (`SHADER_FORMAT_*` flags),
  `device_info(gpu)` (`device_info_t { name, driver, driver_version, driver_info }`, the context's strings, "" where the
  backend says nothing; `description_t::low_power` asks for the low-power device), `statistics(gpu)` (`statistics_t`:
  the last ended frame's passes, draws, instances, dispatches, pipelines and bindings applied, bytes uploaded, ring
  cycles, dedicated transfers and commands submitted - every commands submitted since the frame before, on any thread -
  and alive now each pool's `pool_usage_t { count, capacity }` and the live buffers', textures' and rings' bytes; any
  thread),
  `texture_format_supported(format, usage)`, `sample_count_supported(format, count)`, `texture_format_is_depth`,
  `texture_format_is_compressed`, `texture_format_is_integer` (no filtering / blending / `generate_mipmaps`),
  `texture_format_block(format)` (`texture_block_t { width, height, bytes }`),
  `texture_format_level_size(format, width, height)`, `texture_format_bytes_per_pixel` (0 for depth and compressed).
  `swapchain_description_t { depth_format, no_vertical_sync, sample_count, present_mode, composition }`;
  present mode: `present_mode_t { vsync, mailbox, immediate }`, `set_present_mode(gpu, window, mode)` (outside
  begin_frame / end_frame; false and unchanged when unsupported), `present_mode(gpu, window)` (in effect),
  `present_mode_supported(gpu, window, mode)`; `no_vertical_sync` = mailbox, else immediate;
  composition: `composition_t { sdr, sdr_linear, hdr_extended_linear, hdr10_st2084 }` (decides the swapchain format),
  `set_composition(gpu, window, composition)` (between frames; rebuilds the backbuffer and the window-following
  pipelines), `composition(gpu, window)`, `composition_supported(gpu, window, composition)`;
  `pass_color_target_t` carries `resolve` / `resolve_mipmap_level` / `resolve_layer` / `discard`, both pass targets
  `mipmap_level` / `layer`.
- Enums: `texture_format_t` (`none` = unused/auto; 8 / 16 / 32-bit unorm, snorm, float, sRGB, the integer
  families `r8u` .. `rgba32u` / `r8i` .. `rgba32i`, `rgb10a2`,
  `r11g11b10f`, depth / stencil, BC1-7, ASTC 4x4..12x12 in unorm / sRGB / float), `filter_t`, `wrap_t`,
  `compare_t` (`unset` = context default), `shader_stage_t`, `vertex_format_t`, `primitive_t`,
  `cull_t`, `face_t`, `blend_factor_t` (`unset`), `blend_operation_t` (with `blend_t::write_mask` and the
  `COLOR_WRITE_*` flags - 0 is all four channels, `COLOR_WRITE_NONE` is none), `load_action_t`
  (`clear`, `clear_exact`, `load`, `discard`), `index_type_t`.
- Flags: `BUFFER_USAGE_VERTEX | INDEX | STORAGE | STORAGE_WRITE | INDIRECT`,
  `TEXTURE_USAGE_SAMPLED | COLOR_TARGET | DEPTH_TARGET | STORAGE_READ | STORAGE_WRITE`, `SHADER_FORMAT_SPIRV | DXIL | MSL | DXBC`.
- `shader_stage_description_t` takes `spirv`, `dxil`, `msl`, `hlsl` code, each a `shader_code_t { data, size }`; `msl`
  and `hlsl` are source text (HLSL is compiled to DXBC on Windows by `d3dcompiler_47`).
- Vertex input: `pipeline_description_t::vertex_buffers` are `vertex_buffer_layout_t { pitch, per_instance }` (a pitch of
  0 leaves the slot unused) and `vertex_attributes` are `vertex_attribute_t { location, buffer_slot, format, offset }`
  (`vertex_format_t::none` leaves the attribute unused).

## ui

pyco base's own immediate-mode engine and the component library on it, in one namespace. One context
per window, drawn by one of two backends: `gpu` (signed-distance quads inside the caller's frame, on
a window claimed by a `graphics` context) or `software` (the `shapes` rasteriser straight into the
window - no graphics context at all: machines without a usable GPU device, pure-UI tools). A window
is either claimed by `graphics` or presented by a software `ui` context, never both; `create` and
`graphics::claim` refuse the other.

The engine's own surface is under "The engine" below; what follows here is what an app sets up once
and what every component reads - the backends, the theme and its file format.

- `backend_t { automatic, gpu, software }`; `automatic` picks `gpu` when `description.graphics` is
  valid, else `software`.

- Themes are token structs (see `ui.md`): `theme_t` carries colors by role (`background`, `surface`,
  `button_surface`, `accent`, `danger`, `text_muted`, `text_on_accent` / `text_on_danger`, `focus_ring`, `guide` - a view's
  guides while a gesture is held, translucent in every preset, unset `danger`, ...), metrics in points at 100 % (`control_height` -
  the one value that resizes every control, `corner_radius`, `padding_x`, ...) and typography
  (`font_size`, `heading_size`; 0 -> derived), and `light` (a light theme or, false, a dark one - each preset
  says it, zero is dark, the theme file's `light: true` / `false`, a file without it keeping the base it loads over).
  `theme_preset_t { default_theme ("Default" - preset 0, what a zero-initialised description_t gets;
  `default` itself is a keyword), dark (monochrome greys), light ("Light Modern"),
  one_dark (Atom One Dark, via Obsidian's "Border"), tiniri_dark / tiniri_light (from Obsidian's "Baseline") }`;
  `theme_tokens(preset) -> theme_t`, `description_t::theme` takes a preset, `set_theme(panel, theme_t)` /
  `set_theme(panel, preset)` rebuild the style from the tokens scaled to the window's content scale
  (the font size base is kept unless the theme sets `font_size`), `theme(panel)` returns the tokens as set.
  `theme_save(theme, path)` / `theme_load(path, &theme)` round-trip a `.pdoc` `theme` record (one attribute
  per token; keys present override, missing ones keep the caller's values; a file is schema-validated
  before any token is taken from it).
  Code is two groups of the same struct, written as their own records: `theme.syntax` - one color per
  `text::token_kind_t` a theme distinguishes (`keyword`, `type`, `function`, `variable`, `field`, `constant`,
  `number`, `string`, `escape`, `comment`, `operator_token` (the file's key is `operator`), `punctuation`,
  `preprocessor`, `attribute`, `error`, and markup's `heading`, `emphasis`, `strong`, `link`, `link_target`, `code`,
  `quote` (every preset sets each to its role's value - keyword, type, constant, function, escape, string,
  comment - and one left unset draws in that role's color); every other kind falls back to `text`), set whole by
  **every** preset - and
  `theme.editor` - `background`, `gutter`, `line_number`, `line_number_active`, `current_line`, `indent_guide`,
  `whitespace`, `bracket_match`, `find_match`, `find_current`, `word_highlight`, `hint`, the ones with a natural fallback left unset.
- App tokens (see `ui.md`): a tool's own components declare tokens as a struct plus a table of
  `theme_field_t { group, key, kind, offset }` (`theme_field_kind_t { color, number, flag }` - `flag` a `bool`,
  written `true` / `false`; a kind outside the enum is refused) -
  `theme_color_field(group, key, offset)` /
  `theme_number_field(...)` / `theme_flag_field(...)` - registered once with
  `set_theme_fields(panel, storage, size, fields, count, reset = nullptr, user_data = nullptr)`.
  A group is the `.pdoc` record's name (`theme graph`), shared with pyco base's own groups when the name is one of
  theirs: a field may not shadow a pyco base key in the same group (`set_theme_fields` refuses the table), and a
  record naming a group nobody has declared fails the load with the nearest name, so an app registers its fields
  before it loads a theme. The context overloads
  `theme_load(panel, path)` / `theme_save(panel, path)` carry them; validation covers both sets.
  `theme_reset_t (void *user_data, theme_preset_t preset)` fires once at registration for the
  current preset and on every `set_theme(panel, preset)`, never on a load.
- Fonts: `font_t` (`text::font_t`) `{ inter (Inter Regular, 18pt optical size - the default UI face), jetbrains_mono
  (JetBrains Mono Regular, no ligatures - code and columns of numbers), karla (Karla Regular, a lighter humanist
  sans) }` compiled into the library from `thirdparty/fonts`; `description_t::font` is
  the default face and `text::builtin_face(text_context(context), font)` turns one into a face a `style_t` takes.

### The engine (the tree, layout, style, drawing, text, interaction, the inspector)

Exercised by `pyco-base-tests` (headless) and `pyco-ui-tests` (golden images on both backends). See ui.md
"The engine".

- `context_t`, `builder_t` (a tree under construction: the frame's or a part's), `element_t { index }` (0 = none, 1 = the
  builder's root), `source_t { file, line }`; `here()` - the caller's file and line as a default argument, `{}` in
  release builds (NDEBUG). An options struct's `source`, where set, is what the component's elements record;
  the call's own place stands where the options name none - one rule for every struct with the member.
- `description_t { allocator }`; `create(description = {}) -> context_t`, `destroy(context)`, `is_valid(context)`.
- `scope_t { disabled, forced_state, control_size }` (the inherited properties; the text face, size,
  paint, opacity and zoom are added below), `scope(builder)` - what an element declared now inherits.
- `box_t { id, key, disabled, forced_state, control_size, source }` - the box's identity and inherited state (layout adds its own, below);
  `begin_box(builder, box, source = here()) -> element_t` ... `end_box(builder)`, `box(builder, box, source = here())`
  (a leaf); `push_forced_state(builder, state)` / `pop_forced_state(builder)`, `push_control_size(builder, size)`
  (`control_size_t { normal, small }` - `small` the compact variant, `theme_t::control_height_small`) /
  `pop_control_size(builder)` - scope elements: a container with no layout of its own, so a pushed value cannot leak
  past its subtree.
- `id(builder, label)` / `id(builder, key)` / `id(builder, pointer)` - the id an element declared now would get:
  `hash_combine(parent, hash_text(label))` or `hash_combine(parent, hash_key(key))`, the parent being the nearest
  named ancestor's id (an anonymous box does not break the path; the frame's root seeds with `frame_seed(builder)` - 0
  in a context in no share group - a part's root with its mount id). A box with both a string and a key hashes the key
  after the string. `box_t::id_root` (nonzero) is the element's own id whatever its path and the seed of its children's,
  `id` and `key` then only naming it.
- `begin(context) -> builder_t` (main thread) ... `end(frame)` (main thread: closes what was left open as a diagnostic,
  derives the walks, applies the state writes); `begin_subtree(context, mount_id, scope, source = here()) -> builder_t`
  (any thread: a detached tree whose root takes `mount_id`'s place and inherits `scope`) ... `end_subtree(part)`;
  `splice(into, part)` (main thread, inside begin / end: the part becomes the next child of the current element, its
  indices rebased, its ids untouched; once, same context, ended - else an error and a no-op; a part never spliced by
  the begin after its frame is dropped there with a diagnostic); `current(builder)` (the innermost open container),
  `last(builder)` (the element most recently declared, closed or spliced). **A builder carries the clock it was
  begun under** - `time(builder)`, `delta(builder)`, `scale(builder)` and the motion's scale, taken once where it is
  begun - so a part on a worker reads nothing of the context; one begun between two frames is for the next and has
  the last frame's time and delta. **A frame reads one theme from begin to end, its parts with it**: `theme(builder)`
  and `frame_size(builder)` are the builder's, a part's copied where it is begun - for a part begun between two frames,
  the theme a `set_theme` requested, which the next `begin` applies. **A part begun ahead of its frame** (between two
  frames, or inside `begin` before its input is resolved) **declares nothing that reads input**: an item's results,
  `interaction` and `element_result` answer nothing there, said once a part as `part_read_ahead`.
- **A share group**: `description_t::share` names a context whose group the new one joins - one
  state store, one set of registries (named styles, images, gradients, faces, sheets), one text context (another
  `text` is refused), one theme and one motion scale, set through any member; each context keeps its frame, scale,
  events, focus, layers, inspector and render, and its own resolution of the named styles' sprite fills at its own
  scale. A group lives until its last context. In a group **one frame is open at a time** (`begin` while another
  member's frame is open is refused) and **a part is begun inside its own context's frame** (between two frames it is
  refused). A store entry belongs to the context whose frame last declared its id; an entry its window stops
  declaring is kept until every other member has ended a frame and then goes; an id declared by two windows is said
  as a `duplicate_id`; an orphan is an entry whose id no member ever declared; a member destroyed hands what it owns
  to the group's oldest. `frame_seed(builder) -> uint64_t`: what the frame's top level is folded from - 0 for a context
  in no group and for a group's maker, a seed of its own for every other member - which the modals and the game
  family's dialogs fold into their namespaces. **A payload drag crosses between the group's windows**:
  in flight in every member's frame, `source` 0 off the window it began in; a held one is resolved, lit, drawn and
  dropped by the window it is over - the window under the pointer by the platform's answer - and its source told by
  the window it began in; a carried one is put down where its input arrives; the hand and asleep are the group's,
  ordered by the input's place among every window's events; Escape and `drag_cancel` from any member. A window whose
  frame ran before input in another moved the hand across shows the old place for that frame; the other windows know
  a held drag's place from the iteration after its threshold; a member left out of the app's frames is asked for one
  (`next_frame`) wherever the drag moves under it; and a window whose member has gone, or was made mid-drag, is none
  of the drag's windows (ui.md "Between the windows of a share group"). A context in no group, and a group shrunk to
  one, is none of this.
- The store: `state_lifetime_t { persistent, while_declared }`, `state_kind_t { value }` (0 = none);
  `register_state(context, name, size, alignment, lifetime, release = nullptr, user_data = nullptr) -> state_kind_t`
  (main thread; **a kind is its name** - registering one that already exists returns it, so a component registers on
  every call and the first one wins, and a second registration must agree on size, alignment, lifetime and hook);
  `state(builder, id, kind) -> const void *` (the snapshot as of `begin`, valid until `end`; null when absent;
  **Changed**: a pair the builder wrote this frame answers the builder's own copy, one it released
  null - a copy owns what the entry owns, so after a write the snapshot may name a block the copy freed; a `frame`
  kind answers the snapshot always, and a part's writes are not seen by its frame's reads),
  `write_state(builder, id, kind) -> void *` (a copy to fill in, applied at `end` in submission order: the frame's
  writes, then each spliced part's; **null when its room is refused**, said, and the frame abandoned - the
  caller writes nothing, and still closes what it opened; **Changed**: a second write of one id and kind in a
  builder is handed the first's copy - one copy a frame, its last bytes landing - where it was a fresh copy of the
  snapshot, so a value the first made was made twice and one lost, or freed twice; a part's builder keeps its own),
  `release_state(builder, id, kind)` (applied at `end`; a write of the pair after it in the frame **starts zeroed**,
  never from the entry, whose hook runs over what it holds before that write lands). A
  `while_declared` entry is released by `end` when no element with its id was declared that frame - **unless the frame
  was refused** (a text not laid out, or `mark_refused`), which releases none: what a refusal kept it from
  declaring is kept, and the next frame refused nothing releases it as before. A `frame` entry goes either way, its
  memory being the old arena's.
- Diagnostics: `diagnostic_kind_t` - the enum in `pyco_base.h` is the list, each kind with what it means, and the
  inspector's Warnings pane names every one; `diagnostic_t { kind, element, message }`; `diagnostics(context,
  &count)` - the most recently ended frame's, valid until the next `end`; each is logged through `set_error` once
  (by kind and element name), not every frame.
- Config: `ui::MAXIMUM_SUBTREES_PER_FRAME` (64; the context keeps twice that many part arenas),
  `FRAME_ARENA_BLOCK_SIZE`, `SUBTREE_ARENA_BLOCK_SIZE`, `ABANDONED_DEPTH` (256: the containers an abandoned frame keeps
  the seeds of; deeper, `id` answers 0 and a state written there is dropped and said). `ui::MAXIMUM_CONTEXTS` is 15:
  builders are handles stamped with their context.

Layout (see ui.md "Layout"; points in, pixels out, edges snapped at placement):

- `description_t` gains `size` (the frame's root in points for a context without a window; 0 -> 1280 x 720) and `scale`
  (0 -> the window's, 1 without one); `set_scale(context, scale)` takes effect at the next `begin`.
- `extent_kind_t { fit, fixed, grow, percent }`, `extent_t { kind, value, minimum, maximum, device_pixels,
  shrinks_first }` (`shrinks_first`, a `fit` child of an overflowing run that gives way first - to its floor,
  in proportion among the children so marked - the rest shrinking only for what is left, and one gone whole taking no
  gap) with `fit(minimum = 0,
  maximum = 0)`, `fixed(points)`, `grow(weight = 1, minimum = 0, maximum = 0)`, `percent(fraction, minimum = 0,
  maximum = 0)`; `length_t { value, set, device_pixels }` with `points(value)` / `pixels(value)`, `edges_t` with
  `edges(all)` / `edges(horizontal, vertical)`, `corners_t` with `corners(all)`; `direction_t { column, row }`,
  `alignment_t { start, center, end, stretch, space_between, space_around, space_evenly }`, `position_t { flow,
  absolute }`, `overflow_t { visible, clip, scroll_x, scroll_y, scroll }`, `axis_t { x, y }`, `transform_t { scale,
  translation, rotation }` ({} = identity).
- `box_t { id, key, width, height, direction, gap, padding, align_x, align_y, wrap, position, offset, overflow,
  scrollbars, transform, collapse_with_parent, collapse, priority, never_collapse, focus_scope, window_drag, disabled, forced_state,
  control_size, measure, source, no_hit }` - the whole box; **New**: `no_hit`, drawn and never under the pointer -
  the hit walk passes it with its whole subtree, for a press, the wheel and a drag's place alike, so what is beneath it
  is reached as if it were not there (an item declared inside one is unreachable by the pointer); `scroll_while_declared` makes a scroll container's offset
  entry go with the element rather than live for the context's life, for a container whose owner keeps its position; `style` joins it with the render stage. `smooth_wheel` eases a
  notched wheel; `free_pan` lets the wheel pan a container in two dimensions at once. Elsewhere
  the wheel keeps to one axis, the gesture's and not the container's: a swipe to the axis it began along
  (`WHEEL_AXIS_LOCK_ANGLE`, decided after `WHEEL_AXIS_LOCK_TRAVEL` points, kept through its glide) and a wheel that is
  no swipe's - on every platform but macOS, every wheel - to each event's larger axis; a container that takes nothing
  of that axis is walked past, so a sideways swipe over a list that scrolls down goes on to what scrolls sideways
  around it. The canvas and the grid's panes ask for it.
- `spacer(builder)` (grows along the parent's direction, fits across it), `spacer(builder, points)` (a fixed gap).
- `measure_request_t { axis, known_width, scale }`, `measure_t { measure, user_data }` - a custom intrinsic size,
  asked for its width (axis x) then its height at that width (axis y), main thread, in pixels.
- `viewport_t { offset_x, offset_y, size, scale }`, `virtual_t { content_width, content_height, declare, user_data }`,
  `virtual_box(builder, box, content, source = here())` - a scroll container whose visible content is declared by
  `declare` during the solve, as absolute children relative to the viewport's origin, solved as a nested root.
- `box_t::zoom`, `scope_t::zoom` (ui.md "A zoom") - a subtree solved, recorded, drawn and its
  text shaped at the context's scale times its zoom, the box's own numbers at its zoom too; `scope_t::zoom` is the
  product of every zoom above, outer first, and an element's scale the context's times its scope's. 0 = none; a
  negative, infinite or NaN zoom is `diagnostic_kind_t::invalid_zoom` and read as 1. A zoom box's origin is snapped
  (but at 1 and inside a transform root); a layer begins again at the context's scale unless its root says a zoom.
  `scale(builder)` is the context's scale times the open scope's zoom, and `measure_request_t::scale` the leaf's.
  What is read back across a zoom: a number handed across one is in the points of the scope it is asked or
  handed in, measured from the window's origin - `pointer(builder)`, `drag_place(builder).point`, a bare
  `anchor_point` - an item's `pointer` and `rectangle` and `element_result` are pixels with the scale they were solved
  at beside them (`item_t::scale`, `element_result_t::scale`), `item_t::wheel_points` is the item's points, and the
  hand's distances and `frame_size` are the window's. A paint says its rule and the emission applies it at the scale
  it draws at, so a checkerboard, a sprite and a sheet's named styles are drawn at the zoom's scale.
- `placed_t { draw, user_data }`, `box_t::placed` (ui.md "Drawing") - drawing after placement:
  `draw(user_data, builder, element)` is called once a frame after the whole solve and before the emission, each box
  that asked in declaration order, in the box's own scope, drawing into `element_render(builder, element)` under the
  box's children; `element_result` answers this frame inside the call and the frame before everywhere else. It
  declares nothing - every declaring door, `open` among them, and closing a box (`end_box` and the pops) is refused
  inside it, said once a frame as `declared_after_placement`; `close`, `drag_pick_up`, `drag_cancel`, `write_state`,
  `request_frame` and `focus` name their target by id and land after the emission. A part's box is
  called at `end` with the frame's builder; `user_data` lives until `end` returns.
- `anchor_t` (`vector2_t (*)(user_data, builder, element)`), `box_anchor_t { function, user_data }`, `box_t::anchor`
  (ui.md "Placing against this frame's rectangles") - an absolute box placed in the solve: the
  function answers its offset in its parent's points, called once a frame after its root's own pass and its virtual
  containers' content, before that root's floating roots, in declaration order, each box placed with its subtree
  before the next; `element_result` answers this frame inside it for what of the root is placed - an anchored box
  declared after it, another root's element and a hidden one not present. It declares nothing (the `placed`
  refusals), counts in no content extent, and its clip is its parent's; `motion` on it and an answer that is no
  number are `invalid_anchor`, an anchor on a box in a flow `anchor_not_absolute`.
- `side_t { below, above, right, left }`, `placement_t { side, align, gap }` - how a floating root is placed against
  its anchor (flip, clamp, cap); a layer opens one. **A negative `gap` is
  overlap**: the root stands over the anchor's edge by that much, and the room, the flip and the clamp read it so -
  `{above, end, -8}` is a thing lifted off its anchor, its foot 8 points inside the anchor's top edge.
- Diagnostics gain `meaningless_alignment` and `scroll_without_id`. The solved `rectangle`, `clip` and `hidden` are on
  the element record; the interaction stage reads them back as `element_result`.

Style and drawing (see ui.md "Style" and "Drawing"):

- `description_t` gains `graphics` (the gpu backend's device), `window` (invalid = headless), `backend` (`ui::backend_t`:
  gpu, software, or automatic = gpu when `graphics` is valid), `theme` (a preset) and `text` (a `text::context_t` whose
  atlas the renderers sample; invalid -> a private one); `backend(context)`; `set_theme(context, theme_t)` /
  `set_theme(context, preset)` / `theme(context)`. With a window the frame's root is the window's pixels over the scale
  (`scale` 0 -> the window's dpi scale).
- The theme's `.pdoc` round trip, as `ui::` has it: `set_theme_fields(context, storage, size, fields, count, reset = nullptr,
  user_data = nullptr)` registers an app's own tokens beside pyco base's, `theme_load(context, path)` / `theme_save(context, path)`
  round-trip both sets (the context-free `ui::theme_load(path, &theme)` / `ui::theme_save(theme, path)` are pyco base's alone).
  A theme is deferred here, so a load lands through `set_theme` and takes effect at the next `begin` - and so does
  `theme_reset_t`, which fires at that begin rather than at the call, keeping the app's tokens and pyco base's on one frame.
  `set_theme(context, theme_t)` cancels a reset a preset asked for and no begin has fired yet, which is what a load needs.
- `paint_kind_t { unset, solid, gradient, image }`, `image_fit_t { unset, stretch, tile }`, `paint_t { kind, color,
  color_end, gradient, geometry, texture, surface, source, slices, edge_fit, center_fit, pixel_scale, texel_points,
  density, rotation, sampling }` - an image's pixel scale a rule applied at the scale it is drawn at:
  `pixel_scale` device pixels where said, else a pattern's `texel_points` times the scale exactly, else the scale over
  `density` (0 read as 1) rounded down to a whole number, never below 1 - with
  `solid(color)`, `gradient(from, to, start = {0, 0}, end = {0, 1})` and `gradient(run, geometry = {})` (
  a run of stops, linear, radial or angular), `none()` (solid transparent: set, not unset),
  `image(texture | surface, source = {}, tint = white)`, `sliced(texture | surface, source, slices, edge_fit = stretch,
  center_fit = stretch)`; `shadow_t { blur, offset, spread, color }`; `style_t { fill, border, border_width,
  corner_radius, shadow, text, face, font_size, opacity }` (zero is unset in every field); `merge_paint(base, over)`,
  `merge_style(base, over)` - a set field wins, image paints merge one level down.
- `named_style_t { normal, hovered, active, focused, disabled }`; `set_style(context, name, style)` (replaces),
  `theme_style(context, name, state = normal) -> style_t` (`{}` for an unknown name); `image_size(context, paint,
  &size)` (how big the picture an image paint draws is, in source pixels: the region it names, else the whole of
  what this context's backend draws it from, the two swapped under a quarter turn; false with `{}` for a paint that
  is no image or names nothing alive on this backend - with `rectangle_fit`, how a picture stands in a square with
  its aspect kept); `register_image(context, name,
  texture | surface)`.
- Sprite sheets: `sprite_t { name, region, slices, edge_fit, center_fit }`, `sheet_t { allocator, name, image,
  image_path, width, height, pixel_scale, sprites }` (`image` is what the document says and round-trips, `image_path` is
  where it resolved to and is what opens); `sheet_init(sheet, allocator, width, height, pixel_scale)`,
  `sheet_set_source(sheet, name, image)`, `sheet_add(sheet, sprite)` (copies the name; refuses a duplicate, an empty
  region, a region outside the image and insets that do not fit), `sheet_load(path, sheet, allocator = nullptr)` /
  `sheet_save(sheet, path)` (the `.pdoc` round trip; nothing is written into the caller's sheet until the whole document
  reads), `sheet_free(sheet)`, `sheet_find(sheet, name) -> const sprite_t *` (binary search; null on a miss, never
  `error()`).
- `sprite_paint(sheet, sprite, texture | surface) -> paint_t` - sliced when the sprite has insets, a plain image
  otherwise, the tint white, and the sheet's `density` (its `pixel_scale`, 0 read as 1): a sheet is pixel art, so the
  emission draws it at the scale it draws at over that density, a whole number rounded **down** - in any zoom and at
  any scale. `register_sheet(context, name, sheet, texture | surface)` registers the image and
  remembers the sheet (it must outlive the context); `sprite_paint(context, "sheet/sprite")` answers through the
  registered sheets, and `paint_t{}` with **no `error()`** when either half is unknown - the same "no skin for this"
  answer `theme_style` gives.
- `scope_t` gains `text`, `face`, `font_size`, `opacity` (the product down the tree; unset = 1); `box_t` gains `style`.
  **A size is a size**: a set `font_size` or `icon_size` that is NaN, infinite, 0 or negative is refused
  where it comes in - a box's style folded into its scope, a text's own style - as an `invalid_size` diagnostic, and the
  inherited size stands; a style sheet's length (`font_size`, `icon_size`, `opacity`, `border_width`) and a theme file's
  number that is `nan` or `inf` are refused at their doors, said with the record or the key; `set_theme` reads an
  infinite or NaN `font_size` as unset (the default face's natural size), said.
- `render_buffer_t { builder, local }` ({} = none); `element_render(builder, element)` (the element's own space, points
  from its top-left after the solve), `overlay_render(builder)` (above every layer, window points); `stroke_t { width,
  cap, join, miter_limit, paint, closed }`; `add_rect(buffer, rectangle, style)`, `add_stroke(buffer, points, count,
  stroke)`, `add_path(buffer, path, paint, rule = nonzero)`, `add_convex(buffer, points, count, paint)` (a convex
  polygon as a fan of quad records), `add_mesh(buffer, points, colors, count, mesh_options_t { feathered })`
  (independent flat-colored triangles, three points each; `feathered` off by default, right for faces that tile),
  `clip_push(buffer, rectangle, radius = {})` /
  `clip_pop(buffer)`, `transform_push(buffer, transform)` / `transform_pop(buffer)`; `BAND_FRAME`, `BAND_FLOATING`,
  `BAND_OVERLAY`, `BAND_INSPECTOR`.
- `draw_options_t { bands, transform, depth_test, primitive_limit }`; `upload(context, commands)` (outside a pass, main
  thread; **a room it is refused** - an atlas page's mirror, the record chunks, the staging, the draw runs - is said and
  leaves the frame not uploaded, so `draw` draws nothing and says so; the next frame asks again),
  `draw(context, commands, options = {})` (inside the caller's pass; a refused pipeline's room draws that pass nothing), `render(context, frame)` (upload, a load
  pass over the frame's current window's backbuffer, draw); `present(context, clear = {})` and `screenshot(context,
  path)` for the software backend.
- The buffer's records - `_primitive_t`, `_clip_t`, `_transform_t`, `_image_slot_t` in `pyco_base/src/internal.h`, read
  back with `_frame_primitives` / `_frame_clips` / `_frame_transforms` / `_frame_images` - are what `pyco-base-tests`
  checks and both renderers consume.

Text (see ui.md "Layout" and "Drawing", `text.md`):

- `description_t` gains `font` (the default face, `text::font_t`; inter) and `jobs` (a `jobs::context_t` the measure
  pass shapes text leaves on); `text_context(context)` hands out the context's text context; `scale(builder)` is the
  points-to-pixels scale a paragraph for `add_text` is laid out at.
- `text_options_t { wrap, truncate, align, maximum_lines, width, height, padding, style, reveal, reveal_fade,
  highlights, highlight_count, highlight, id, key, source, line_height }` (`line_height`: each line's box a multiple
  of the leaf's size, `text::layout_options_t::line_height`; 0 = the face's own, a bad value 0, said once) (`highlights` lights bytes of the text in `highlight`, the
  theme's accent by default: a fuzzy match's spans as they come, each widened to whole graphemes; a glyph is lit when
  any byte it stands for is, so a truncation's mark is lit when it hides a match; spans out of order are said as
  `invalid_text_runs` and drawn unlit - `docs/ui.md`, "Lit runs")
  (`maximum_lines` holds a leaf to that many lines, the last carrying `truncate`'s mark where text follows it - a
  name in two lines and an ellipsis; 0 = no limit; a leaf with no width of its own is then as wide as the lines it
  keeps and their mark, never as the lines it drops); `text(builder, "label",
  options = {}, source = here())` and the `string_t` overload - a leaf shaped at the measure pass with the face, size
  and paint it inherits from the scope (the options' style fields override them), measured unwrapped for its fit
  width, wrapped or truncated against the width the solve produced, drawn as glyph records. Its floor is the widest
  unbreakable piece when it wraps, nothing when it truncates, its width otherwise.
- `text_decoration_t { none, underline, strikethrough, squiggle, box }`; `add_text(buffer, paragraph, position, paint,
  decoration = none)` (a paragraph laid out at the builder's scale; one glyph record per glyph plus the decoration
  per line), `text_run_t { byte_begin, byte_end, paint, decoration, decoration_paint }` and `add_text(buffer,
  paragraph, position, paint, runs, run_count, decoration = none)` (byte ranges of one paragraph in their
  own paints and decorations - syntax coloring, a squiggle under one word - a run's decoration drawn on every line
  it crosses; runs are sorted and do not overlap, and unsorted or overlapping ones are an `invalid_text_runs`
  diagnostic drawn in the base paint), `add_icon(buffer, figure_set, index, position, size, paint)` (a baked figure
  through the atlas, tinted) and `add_icon(buffer, figure_set, index, box, turn, mirror, paint)` (in `box` as drawn,
  the outline fitted into the box as unturned, mirrored, then turned clockwise before it is rasterised;
  past one atlas entry it is cut into tiles, as a path is). **A path's and an icon's mask is made at
  emission, where the record is placed**: only the tiles the window and the record's clip show are
  made, so a mask a hundred thousand pixels across costs the tiles on screen, and a scroll makes only the tiles that
  come into view. Under a transform that shrinks a mask below a half along an axis, it is made at a coarser level along
  that axis - about a texel to a screen pixel - so its cost is the screen's at any transform. A squiggle's and a dotted
  line's points are made the same way, for the stretch the window shows, on the line's own grid; where one screen pixel
  spans a period, the line is drawn as its average (a rule of the thickness; a dotted one at half its paint's alpha).
  `add_path` copies the path into the frame, so the caller's may be freed when it returns; **an icon set's data lives
  as long as the context does** - its tiles are kept under a key that holds the data's address - and the
  `figure_set_t` view itself may be a value on the caller's stack.
- `begin` holds a text frame on the atlas that `upload` / `present` give back, and calls `text::compact` before it.
- Config: `ui::PARALLEL_MEASURE_MINIMUM` (32 leaves in a root before the workers are used), `PARALLEL_MEASURE_BATCH`
  (16).

Interaction (see ui.md "Interaction"):

- `description_t` gains `no_blur_on_click_outside`, `spatial_navigation`, `no_cursor_changes`.
- `chord_t { key, modifiers }` (`MODIFIER_ANY`), `POINTER_BUTTON_LEFT / RIGHT / MIDDLE`, `role_t`, `item_options_t {
  focusable, tab_stop, no_activation_keys, buttons, drag, drag_threshold, drag_buttons (`POINTER_BUTTON_*`, of the ones
  it takes: the buttons whose press may become its gesture - bare, re-keyed or a payload's; 0 = the left alone. Another
  button it takes presses and clicks however far it travels), enclosed_buttons (`POINTER_BUTTON_*` it takes for a press on an item inside it that does not take them - the
  middle pan of a canvas over a control on it; opt-in, 0 = none), drag_source, drop_target, drop_onto,
  drag_hover, no_drop_highlight, edge_scroll (a bare drag of this item scrolls the scroll container it is in when it is
  rested at that container's edge **or carried past it** - a marquee: the payload drag's edge scroll opened to a gesture
  that asks, the container the gesture's own and the points past the edge raising its rate over `DRAG_SCROLL_REACH`),
  repeat, wheel, wheel_modifiers (the wheel reaches it only while one of these is held), wheel_overflow (... and what no
  scroll container inside it could use reaches it anyway), wheel_notched (... and a mouse's notch reaches it anyway -
  never a trackpad's travel, which walks on to the containers; what the five `*_WHEEL_ZOOM` flags are), text_input,
  keys, key_count (routed innermost first from the focused item out through its ancestors, a popup's to its declarer -
  and never past a modal: nothing beneath one hears a key, hot keys included; also a top item's while nothing is focused), focus_keys, focus_key_count (routed only to the
  focused item itself, never an ancestor or a top item; declared every frame, since the frame a focus arrives in is
  routed by the frame before's), hot_keys, hot_key_count,
  drag_target, cursor, hit_outset (the pointer is the item's this far past its box in points, x either side
  and y above and below, lying over everything its parent holds - a scrollbar track's rule with the parent as the
  container; what the dock's and a pane's divider are grabbed by), hit_polygon, hit_polygon_count (a
  closed polygon in the item's own points from its rectangle's corner, even-odd - its hot and its press only inside it,
  what lies under the point still its rectangle; fewer than 3 points its rectangle (`degenerate_polygon`); with an
  outset the polygon wins, said (`hit_polygon_with_outset`)), relative_pointer, no_focus_ring, no_blur, hover_only
  (hovered and hot, its tooltip's dwell running, and for a press as if it were not hit - a press and its release are
  resolved from the nearest enabled item round it that is not hover-only, as on that item's own ground, and nobody's
  where there is none; the options only a press or the keyboard reach are dropped and said, `hover_only_takes_input`),
  role, label }`, `key_event_t { key, modifiers, repeat }`, `item_t { element, id, hovered, hot (the innermost item
  under the pointer, where `hovered` is true of every item round it too), pressed, held, released,
  button (the `POINTER_BUTTON_*` of the gesture the item holds: on the frame of its press, on every frame it is held and
  on the frame that reports its release, 0 on every other - a gesture the core lets go of with no release reports none
  from that frame on, and a press by a key has none), clicked, double_clicked, click_count (the run of presses: 1, 2, 3
  ... while each follows the last inside the interval and the distance, counted press to press and reported on the press
  as well as on the release, so a code editor's second press takes the word before the button is let go and a triple
  click selects a line; `double_clicked` is the release's `click_count == 2`), right_clicked, middle_clicked, focused,
  focus_gained, focus_lost, show_focus, activated, drag_started, dragging, drag_ended, drag_over, dropped, drop,
  drop_operation, drag_put_back, drag_hovered, drag_hover_time, pointer, drag_delta, drag_total, wheel, wheel_points,
  hover_time, typed, editing, editing_start, editing_length, state, rectangle, scale, keys, key_count }`,
  `element_result_t { rectangle, clip, viewport, hidden, present, content_extent, scale, refused }`. **`refused`**:
  the frame these pixels were solved in met a refusal - a text not laid out, or another room refused and said - so
  they may be short of what the next frame solves. **State that outlives the frame is never derived from them**: a size
  written back, a scroll kept, an anchor, a ratio. The core's own write-backs ask it (the scroll clamp's put-back, the
  diagram's node sizes, a pane's size and drag anchor, a popup's and a tree's reveal) and an app's may; a person's
  gesture mapped through them is the person's, as every immediate-mode hit test maps through the frame before.
  **`mark_refused(builder)`** is a component's word that a room it was refused - said with `set_error` - kept
  it from declaring part of its tree (a code view's rows, a section, a list): the frame is then refused as a text not
  laid out makes it, and the store releases nothing it did not declare. Any thread a builder may be used on; a part's is
  its frame's once spliced. **A frame whose own room is refused is abandoned** (ui.md "The abandoned frame"):
  from `begin`'s call to `end`'s, a refused record of the tree, the resolve, a layer, a primitive or a part's sentinels;
  said once, the last whole frame's tree and buffer stand, declarations after it answer nothing under the ids they would
  have had, `end` applies the store's operations and sweeps nothing, and a frame is asked for at once. `scale`
  is the element's pixels per point in the frame its rectangle was solved in - this frame's inside a `placed`
  call - what last frame's pixels are turned into points by; where nothing was solved, the scale it is asked at.
  `item_t::pointer` and `rectangle` are pixels; `pointer` is reported while the item is hot **and** while it holds the
  pointer, in its own space, so a gesture that leaves the item's edge (a text selection dragged out of a field) keeps
  tracking.
- `item(builder, box, options = {})`, `begin_item(...)` (closed by `end_box`),
  `virtual_item(builder, box, options, content)` (a `virtual_box` that is itself the item: the keyboard, the text
  input session and the pointer belong to the container while its rows are declared inside the solve, and the pointer
  arrives in the *viewport's* space - the code editor's view), `interaction(builder, element)`,
  `element_result(builder, id)`, `modifiers(builder)`, `pointer(builder)` (window points, as this frame's resolve saw
  it), `scroll_offset(builder, id)` / `set_scroll_offset(builder, id, scroll_offset_t)` (a
  scroll container's offset in points, from the store the wheel and the thumbs move; written, this frame's solve places
  the children with it), `key(item, chord)`, `key_repeat(item, chord)`, `dragging(builder)`, `focus(builder,
  id)` (a request; 0 blurs), `wants_mouse(context)`, `wants_keyboard(context)`, `set_cursor(context, cursor)`,
  `cursor(context)` (what the last end resolved: this frame's set_cursor - which overrides by being called, so the
  arrow overrides too - else the hot item's, else the arrow -
  resolved whether or not it is applied, so `no_cursor_changes` and a host window of one's own can still ask. A
  scrollbar track answers the arrow for itself: the tracks lie over the far edge of the content, so the item beneath
  one is not the answer).
- Gamepad (`description_t::gamepad_navigation`, which **implies** `spatial_navigation`): **a pad press is a
  keystroke** - south is Enter, east is Escape, the d-pad and the left stick are the four arrows, all through the key
  path, so no component learns a pad exists. `item_options_t { pad_buttons, pad_button_count }` is the pad twin of
  `keys` (consumed while focused, innermost first, copied at declaration) and `item_t { pad_button, pad_pressed }`
  reports one; south or east in that list is a `reserved_pad_button` diagnostic and is dropped. `input_source_t {
  none, pointer, keyboard, gamepad }` and `last_input(context)` say which device the most recent input came from.
  The context that takes a pad is the one whose window has the keyboard focus - a pad's events name no window - the
  stick's direction is a threshold crossing with hysteresis (`GAMEPAD_STICK_ENTER` / `_LEAVE` on the latched side,
  polled at `begin`), and a held direction repeats on `REPEAT_DELAY` / `REPEAT_RATE` (the routed chord says `repeat`)
  and is dropped when the window loses focus. `wants_gamepad(context)` - the UI took the pad this frame - and
  `set_gamepad_navigation(context, enabled)` - on for a menu, off for play, in one context - are the game's two doors.
- A press on a scrollbar's track beside the thumb: `set_scrollbar_press(context, press)` /
  `scrollbar_press(context)`, `scrollbar_press_t { page, jump }`. `page` (the default) moves a viewport toward the
  press, once; `jump` puts the thumb's middle under the pointer and holds the thumb, so the press is a drag from
  there (at an end of the track the thumb stops and is held where the pointer is in it). A press on the thumb picks
  it up either way. A person's setting: on the context, a share group's contexts having one between them, never a
  theme token; read by the press. ui.md "What a press on a track beside the thumb does".
- Drag and drop (ui.md "Drag and drop"): **a drag is a copy carried by the pointer**, its payload the
  clipboard's flavours. `drag_image_t { picture, figures, icon, label, count, label_color, face }`, `drag_source_t { flavors,
  flavor_count, formats, format_count, provide, user_data, operations, image, put_back }` (flavours copied at declaration;
  formats announced and `provide` - `application::clipboard_provide_t` - asked once each when the press crosses the
  threshold, into the frame's arena; **`user_data` is read then, in the input of the frame after the one that declared
  it**, so it must still be there whatever the app did in between - something that lives as long as the app does, or
  `frame_allocator` memory; 0 operations is copy), `drop_target_t { formats, format_count, operations }`
  (patterns in order of preference), `drop_t { format, data, size, operation, source, on_focus }` (`data` is the drag's own
  bytes, never a copy), `drag_payload_t { formats, format_count, operations, count, source, external, began, ended,
  operation, carried, released, serial }` (`began` on the first frame that sees a drag as `ended` on the last, both where it began
  and ended inside one frame's events - the frame's word, where `item_t::drag_started` is the gesture's and is said
  in the frame of its events whatever drag that frame shows; `external` for a drag from another application - held by
  the OS, no `source`, `FORMAT_FILES` or `FORMAT_TEXT`, a copy and a link allowed, no image of the core's, and where
  nothing of it is known before its drop, published for a frame before the drop is reported:
  `released` is a drag let go or put down against one cancelled or ended by input lost - with `operation` 0, a drop over
  nothing against a drag called off, which a source whose element is gone by the end cannot read off its item - and
  `serial` which drag, the same in every window of a share group and never again, what a record kept beside a drag
  names it by). `item_options_t::drag_source` (implies `drag`) and `drop_target` (a pointer, copied at
  declaration); `item_t::drag_over` / `dropped` with `drop` on the nearest item that takes the drag, walked from the
  innermost element under the pointer out to its layer's root, whose `pointer` is answered in its own space - at
  `dropped`, where the drag was let go; `item_t::drop_operation` on the source the frame its drag ends (0 when
  nothing took it: with `released` it was let go over nothing, without it the drag was cancelled), and
  `item_t::drag_put_back` beside it where it was let go or put down over the source itself, for a
  source that says `put_back` - the walk's own answer, of the event that ended it, which `hot` at the end of the
  frame's events is not.
  **`item_options_t::drop_onto`** (an id) is the walk's one step that is not outward: a drag an item on the way does
  not take itself is offered to the item it names, as if the pointer were over that one - a field's frame naming its
  value, so the field is one target from its border in. The named item's own target is what is asked (one hop), it
  must be in the same layer, and everything the drag then is - `drag_over`, `drop`, the highlight, `pointer` in its
  own space, outside its rectangle - is the named item's; a name that is nothing, disabled, the drag's source or in
  another layer offers nothing and the walk goes on.
  `drag_payload(builder)` - **a drag is visible from the frame it begins in through the frame it ends in**, where the
  payload says `ended` and what became of it, so an element declared only under a drag reads its own drop; null when
  there is none to see, and in a context that did not begin the drag - `drag_data(builder, format, &data, &size)` (a
  concrete name, case-insensitive), `drag_offers(builder, pattern)`, `format_matches(pattern, format)` (HTTP
  `Accept`'s rule: no parameters take any, `type/*` stops at the `/`, `*/*` takes anything that has a name - but a
  format under `OWN_FORMAT_PREFIX`, the process's own, is taken by a pattern of its own name alone).
  `diagnostic_kind_t::invalid_drag_source` for a flavour with no bytes or formats with no `provide`, and
  `drop_target_gone` for a drop reported to an item its frame did not declare. Escape (and a navigating pad's east),
  input lost and `destroy` each end a drag in flight; **its source going does not** - a payload drag outlives the
  item it began on, which is told the outcome only if it is declared when the drag ends. A frame's declarations
  answer one drag - the one in view when they were made, or the first to begin after them - so a second drag inside
  one frame's events reaches no target that frame. **What a person sees is the core's**: the image that follows the
  pointer (the source's `drag_image_t`: a picture or an icon, the label, the count above 1, and a plus or a link
  badge for what letting go would do - `DRAG_IMAGE_OFFSET` / `_WIDTH` / `_PICTURE` / `_OPACITY`), a root of the core's
  own over every app layer, never hit; and the highlight on the item that takes the drag - an `accent` border inside
  its rectangle and a wash at `DROP_HIGHLIGHT_WASH` - unless it asks for `no_drop_highlight`. **New**:
  `item_options_t::drop_highlight`, an element's id, lights that element - its rectangle and corners - in the item's
  place (0 the item itself; a name no element has lights nothing; `no_drop_highlight` wins), what a row handing its drop
  to its container asks. `drag_hover` tells an
  item how long a drag has been held over it, whether it takes it or not (`drag_hovered`, `drag_hover_time`; a
  component opens at `DRAG_SPRING_DELAY`) - only the drag the frame's declarations answer, so an item is never
  `dropped` and `drag_hovered` at once. `drag_sprung(builder, item, seconds = DRAG_SPRING_DELAY, source = here())
  -> bool` is that comparison **and the one place the dwell asks for its frame**: not yet, with the dwell's clock
  running, asks for the frame at that time, so a drag resting over a shut folder opens it on time in a tool that
  waits for a reason to draw; the two fields read off the item answer the same and ask for nothing. And a drag
  that **rests** at a scroll container's edge scrolls it (within
  `DRAG_SCROLL_TOLERANCE` of the edge for `DRAG_SCROLL_DELAY` arms it, so a drag that crosses an edge or begins at
  one scrolls nothing; `_BAND` steers it, `_SLOWEST` / `_EDGE` / `_FASTEST` / `_DWELL` are its rates; a container at
  its end hands the edge to the one around it after that one's own wait). All five ask one "is the pointer in this
  window".
- Drag and drop, **held or carried** (ui.md "Held, or carried"): a payload a button holds ends when
  the button comes up; one **picked up** is carried with nothing down and ends when it is **put down** - what a pad
  needs, what a game does with a click, and a drag for a person who uses no pointer. Everything between the two ends
  is the same drag, and a target cannot tell which it was. `drag_pick_up(builder, id)` - a request carried out at this
  frame's `end`: the item's `drag_source` is built as a threshold crossing builds it, and from the next `begin` the
  drag is in flight, `drag_payload_t::carried` (the item declared this frame with a source that carries something,
  else `diagnostic_kind_t::invalid_pick_up`; refused and silent with a drag already in flight anywhere, a disabled
  item or a payload that came to nothing; the first of two calls stands; a press still held is over).
  `drag_cancel(builder)` - the drag in flight now, held or carried, ended with nothing taking it in the next frame's
  input, as Escape ends it. `drag_place_t { in_flight, inside, on_focus, point, element, over, operation, window,
  desktop, located }` and
  `drag_place(builder)` - **where the drag is and what is under it**, the one answer the core's walk, dwell and image
  ask: at the pointer, or - carried, a key or the pad having last moved the cursor - on the focused item; `{}` when
  the frame's `drag_payload` shows none in flight. **Put down** by the next left press at the pointer (the press is
  the drag's whole: nothing pressed, nothing clicked, the run of clicks broken) or by Enter, keypad Enter, Space or the
  pad's south on the focused item: taken (`dropped`, the source `drag_ended` + `released`), **put back** over the item
  it came from where the source says `drag_source_t::put_back` (ended with operation 0 and `released`, whatever lies
  behind; nothing is lit over its own source), or **refused** - still carried, same session, and the source reads
  `item_t::drag_refused` that frame. `drop_t::on_focus`: the drag is on the item by the focus, and `item_t::pointer`
  is the item's middle and names no place in it. `drag_place_t::window` is the window of the share
  group the drag is over - never the one the drag moves, under which it is asked; invalid over the desktop or another
  application's window - and `desktop` where, in desktop points, as `application` makes the point (the holding
  window's origin in the order its moves are queued plus the event; `window_position` beside the pointer is not it),
  `located` false where the drag has said nowhere; `set_drag_window(builder, window, picture)` names the window the
  drag in flight moves (a torn-out panel's) - asked below it, and with `picture` the core draws no image of its own.
  `item_options_t::type_ahead` (with `text_input`): what is typed
  *finds* something and is no value, so under a carry Enter and Space put down and nothing typed arrives - where an
  item whose typed text is its value keeps the keyboard's Enter, Space and text (the pad's south still puts down).
  **A press the core spends is no put-down** - on a scrollbar, or one that closes a popup - and at the pointer a
  carried drag is over nothing there (`over` 0, nothing lit, no badge): one predicate answers the press and the place.
  The other buttons press what they would have pressed, a gesture beside the carry; while one is held a left press is
  nothing. Escape, a navigating pad's east and `drag_cancel` end it; **lost input does not** - it sleeps (no dwell, no
  edge armed) until input returns. A frame that began carried answers `wants_mouse` and `wants_keyboard` (and
  `wants_gamepad` where the context takes a pad), and nothing is hot. The core's image on the focus stands beside the
  focused element - right, else left, else inside its far corner. `dragging(builder)` answers the payload's source
  while a frame shows one in flight, held or carried.
- Layers: `layer_kind_t { popup, menu, tooltip, modal, overlay }`, `layer_focus_t { automatic, take, leave }`,
  `floating_options_t { kind, anchor_id, anchor_point, at_point, placement, keep_on_outside_press, keep_on_escape,
  keep_without_anchor, focus, arrow, no_narrower_than_anchor }` (`at_point`: `anchor_point` is an anchor wherever it
  is - a point at the window's origin is the zeroed struct, which otherwise reads as no anchor and centres the layer;
  every layer that follows a point sets it, `open_popup_at` and `begin_context_menu` among them.
  With `anchor_id` it makes `anchor_point` a point in that element's own points from its top-left, placed from the
  element of the same frame, so it rides a zoom, a scroll and a placement - a context menu at the press on its item, a
  code view's completion at its caret; bare, the caller's points from the window's origin, landing there and then
  standing where it opened. `no_narrower_than_anchor`: at least as wide as the anchor along the edge it hangs from, in
  pixels - a dropdown's, a combo's and a reference picker's list); `open(builder, id, options)` (a request: open
  next frame; owns the rules), `begin_floating(builder, id, box = {}, options = {})` (true while open; refreshes the
  geometry, `at_point` with it) / `end_floating`,
  `close(builder, id)`, `is_open(builder, id)`, `current_layer(builder)` (the innermost layer being declared into).
  A `modal` dims through the theme's `shadow`; the focus ring is drawn
  from `focus_ring` / `focus_ring_width` for keyboard focus only.
- Overlays, **declared and not opened**: `overlay_options_t { anchor_id, anchor_point, at_point, placement }` (an
  anchor point as `floating_options_t`'s: beside `anchor_id` with `at_point` the element's own points, bare the
  caller's from the window's origin),
  `begin_overlay(builder, box = {}, options = {})` -> the root's `element_t` (`element_render` into it) /
  `end_overlay(builder)` - a floating root there in exactly the frames that declare it, the first included: nothing to
  open, close or dismiss, never hit, never focused (an item inside is dead), over every layer an app can open and under
  the core's drag image and the inspector, several in declaration order. `anchor_id` is that element's rectangle of
  this frame wherever it is declared - before the overlay or after it, in a layer too - and **an overlay whose element
  is not in the frame, or is hidden, is not placed and not drawn**, with nothing said. What an app draws beside the
  pointer or an element while something is going on: a carried thing in its own skin, from `drag_place`. **It is the
  one door**: `open(..., {.kind = layer_kind_t::overlay})` is refused with `error()` and opens
  nothing, an open landing at `end` a frame late; `layer_kind_t::overlay` is what a declared overlay's root reports.
- Diagnostics: `anonymous_item`, `layer_without_id`, `layer_never_declared` (a layer was opened and no
  `begin_floating` ever asked for its id - in the frame it was opened in, before it was open, or since - so the
  core closed it: the two calls named different ids; a layer opened and declared in one call and wanted no more in
  its frame of grace, as a tooltip is, is closed and not said),
  `invalid_text_runs` (`add_text` was given runs that overlap or are not sorted by `byte_begin`),
  `invalid_pick_up` (`drag_pick_up` named an item its frame did not declare, or one that carries nothing),
  `drag_button_not_taken` (an item that drags is to drag by a button outside `buttons` and `enclosed_buttons` - `drag_buttons` names one,
  or says nothing where the item does not take the left: that button never presses it, so it never drags),
  `part_read_ahead` (a part begun ahead of its frame's input asked an item's results, `interaction` or
  `element_result`, which would be the last frame's while the next `begin` writes them: they answer nothing),
  `hover_only_takes_input` (a `hover_only` item given `focusable`, `tab_stop`, `buttons`, `drag_buttons`,
  `enclosed_buttons`, `drag`, `drag_source`, `drag_target`, `repeat`, `relative_pointer`, `keys`, `text_input`,
  `type_ahead` or `pad_buttons`: none of them does anything on it, named once),
  `collapse_with_parent_alone` (a box given `collapse_with_parent` where it or its parent does not collapse, or out
  of the flow: it folds with nothing), `invalid_size` (a style's `font_size` or `icon_size` that is not
  finite or not above 0 - a box's, which its scope would pass down, or a text's own: refused, the inherited size
  stands, logged once by element).
- Config: `ui::MAXIMUM_LAYERS` (32), `MAXIMUM_EVENTS_QUEUED` (1024), `DRAG_THRESHOLD` (4 points),
  `DOUBLE_CLICK_INTERVAL` (0.3 s), `DOUBLE_CLICK_DISTANCE` (6), `REPEAT_DELAY` (0.4 s), `REPEAT_RATE` (0.05 s),
  `SUBMENU_DELAY` (0.25 s, for the menu component), `WHEEL_SCROLL_POINTS` (48 per notch; a wheel event that carries its own points scrolls by those),
  `DIVIDER_GRAB_WIDTH` (8 points across the dock's and a pane's divider, centred on its band),
  `DOCK_TAB_UNFOCUSED_FADE` (0.5: how far an open tab that does not hold the keyboard fades its accent line and an app's
  label color toward its fill).
- **New**: **input for a context with no window** - `queue_event(context, event) -> bool` puts a record in
  the context's own queue, resolved at its next `begin` as a window's are, and `set_time(context, seconds) -> bool` is
  its clock from then on (never backwards). A context with a window refuses both, said: its input and its clock are
  application's. What is taken is the list a window's context takes - the keys, text and preedit, the mouse's four, the
  pinch's, `window_mouse_left` (the pointer left), `window_focus_lost` (the keyboard lost), a pad's button down and up,
  and `menu_chosen` with an Edit role - one function for both, and every other record is refused, said (a drop's, the
  system's, a window's, a finger's); a context with no window walks by a pad's buttons, never its stick; a key, a
  button, a pad's button, a role, a wheel's source or phase that is no enumerator, a modifier bit that is none, a position or delta not finite, a text
  missing or past `MAXIMUM_EVENT_TEXT_BYTES` (4096) is refused, said, nothing queued. A pointer record's `x`, `y` are
  the context's points from its origin - `description_t::size`'s space, what `pointer(builder)` answers at the root.
  What an app's own suite drives its views with, and an in-world panel's pointer; pyco base's suite drives every
  windowless context through them. A context with a window is driven in the suite through the private seams
  (`_queue_event`, `_set_time`, `pyco_base/src/internal.h`), and a drop's records through `_queue_drop`.

**ui, the inspector**

- `show_inspector(context, shown)`, `inspector_shown(context)`; `description_t::inspector_shortcut` (a `chord_t`;
  `{}` -> F12) and `description_t::no_inspector_shortcut`. The chord toggles the inspector, the chord with Shift
  toggles pick mode. `end` declares it over the app's tree, reading the previous frame; seven panes (tree, element,
  state, render, input, timing, warnings) built from boxes, text, items and `element_render` alone.
- `chord_t` and `MODIFIER_ANY` moved above `description_t`, which needs them; nothing about them changed.
- Everything the inspector draws is in `BAND_INSPECTOR` and its roots take the topmost layer numbers, so an app that
  draws bands separately can leave it out or draw only it. `draw_options_t::primitive_limit` (and the Render pane's
  step track, which sets it on the context) never limits that band.
- The selection survives the tree being rebuilt: it is the id of the nearest ancestor that has one plus the child
  ordinals down to the element, so an anonymous box - which is what a pick usually lands on - stays selected.
- Config: `ui::INSPECTOR_TIMING_FRAMES` (120), `INSPECTOR_KEY_LOG` (16), `INSPECTOR_ROWS` (4096, the State pane's
  cap), `INSPECTOR_PATH_DEPTH` (24), `INSPECTOR_FILTER_CAPACITY` (48), `INSPECTOR_WIDTH` (380 points),
  `INSPECTOR_ROW_HEIGHT` (16), `INSPECTOR_FONT_SIZE` (11).

**ui, the components**

The library's controls, built on the *public* engine above and nothing else - there is no private hook behind which
pyco base's own components are built. See ui.md "The components".

- Reading the context from a builder: `context(builder)`, `theme(builder)` (a `const theme_t &` - declaration reads a
  frozen snapshot, so the reference is valid for the frame), `allocator(context)`, `direction(builder)` (the innermost
  open container's), `font_size(builder)` (the scope's, resolved), `icon_size(builder)` (what an icon with no size of its own is drawn at: the scope's `icon_size`, else `font_size`), `format(builder, "...")` (printf into the frame's
  arena: labels, ids, lines of text - so no component takes a format string), `frame_allocator(builder)` (that arena as an
  `allocator_t *`: memory with the frame's own lifetime - addressable through the whole of the next frame, never freed
  by the caller - for what the core reads later than the call that hands it over, a `drag_source_t::user_data` above all).
- `control_height(builder)` / `control_height(builder, size)` - the theme's height for the scope's control size, both
  of the theme's "0 means the default" rules applied. `scrollbar_width(builder)` is the points a scroll container's
  tracks take, which are drawn over the container's own far edges - outside its padding - rather than beside it.
  **New**: `scroll_track_shows(content, room) -> bool` - pixels at the element's scale, as
  `element_result_t`'s `content_extent` and `viewport` say them: whether the solver shows that axis's track, its own
  rule and the one place its tolerance is read; each axis its own question (a track takes nothing from the room); a
  value not finite answers false. What a box that sizes itself for a bar asks (`code_block`, the text area).
- Text: `text_muted`, `text_disabled`, `text_colored`, `text_wrapped`, `heading`, `separator` - one `text` element with
  a style over the core's primitive, and a `fixed(pixels(1))` rule across the parent's direction.
- Icons: `builtin_icons() -> const shapes::figure_set_t &`, `icon_index(set, name, &index)`, `icon_count(set)`,
  `icon_name(set, index)`, `icon(builder, set, index | name, icon_options_t { size, width, height, turn, mirror, paint,
  id, key, source })`. There is no icon set to register and no `icon_set_t`: an icon is rasterised into the text atlas
  keyed by set, index and pixel size - and its height, turn and mirror where they are not a square's unturned, so a
  square icon keeps its entry. `width` and `height` are the figure's box as unturned (0 = `size`); the element is that
  box turned, height by width under a quarter or three quarters, and the outline is mirrored, then turned, before it is
  rasterised - `diagram::place`'s order. An icon with no `size` of its own takes the scope's `icon_size`, which is unset almost everywhere and falls back
  to `font_size` - so an icon beside a word matches the word, and a strip that is all pictures (an actionbar rail, whose
  width is what scales its glyphs) sets `style_t::icon_size` and leaves the text around it alone.
- Buttons: `button_options_t { kind, width, key, id, disabled, tooltip, source }`; `button`, `icon_button`, `split_button`,
  `button_group`, `checkbox`, `radio`, `toggle`, `link`, `badge`, `avatar`. A label carries the control's id:
  everything before `##` is drawn and the whole string names it (`"Save##2"`, `"##close"`).
  **`id` given** - on every options struct that carries `key`, and on `toolbar_button_t`,
  `actionbar_item_options_t`, `statusbar_item_options_t`, `menu_item_options_t`, `dropdown_options_t` and the game
  family's: the control is `id(builder, id, key)` and its label is a person's text, shown whole, never cut at `##`
  (a leading `##` shown), its accessible name and tooltip the whole of it; every door that asks about a control
  afterwards is given that id and key. `button_group` given one names each segment by its place; its overload `button_group(builder, set, icons, labels, count, &selected, options)` draws `icons[index]` of a figure set before each label, in the segment's text color. With an `id`, no
  label is `""`, never `"##..."`. `checkbox`, `radio`, `toggle`, `link`, `badge`, the date fields and `begin_property` /
  `begin_property_group` keep the programmer's form.
- Fields: `field_event_t { changed, committed, submitted, cancelled, activated, deactivated, toggled }` and
  `field_message_kind_t` ; `text_field_options_t { placeholder, width,
  leading_set, leading_icon, leading_text, trailing_set, trailing_icon, trailing_text, clear_button, read_only,
  password, mixed, invalid, select_all_on_focus, passed, passed_count, toggles, toggle_count, auto_focus, disabled,
  accent_line, maximum_length, key, source }`; **`toggles`**: up to `ui::FIELD_TOGGLES` (4) `field_toggle_t { id,
  letters, tooltip, chord, on }` in the trailing edge - a search's match case, whole word and pattern, drawn as the
  code view's find strip draws its own (one door); a press, or the `chord` typed while the field has the keyboard
  (never an edit; a chord also in `passed` is passed), sets its bit in `field_event_t::toggled` for that frame, and
  **the app flips `on`**; the tooltip names the chord; **`passed`** (on `text_field_options_t` and `text_area_options_t`, at most `ui::EDIT_PASSED_CHORDS`,
  16): chords the field never declares, so they go on to the ancestors' `keys` - no edit, no revert, no `cancelled`, no
  `committed` from them; exact chords; past the bound, `diagnostic_kind_t::too_many_passed_chords`;
  `text_field(builder, label, text, capacity, options = {})`, `search_field(...)` (the same field with the search
  icon, a clear button and a "Search" placeholder filled in), `field_message(builder, kind, text)` (a plain string:
  format(builder, ...) is what prints one). Every icon slot takes a `const shapes::figure_set_t *`: an icon set is the
  baked figure set itself, with nothing to register. **`auto_focus`** - on `text_field`, `text_area`, `combo_field`,
  `color_field`, `date_field`, `date_range_field` and `time_field` - takes the keyboard on the first frame the field
  is drawn, again when it has gone away and comes back, and never after (a press elsewhere is not undone); it arrives
  as by Tab; a disabled field takes nothing, a read-only one takes it, and of two that ask in one frame the last
  declared has it. What takes it is the field's value: a color field's hex slot or, under a channel model, its
  first channel; a date or time field's run of parts. **New**: **`focus`** beside it on the same seven - the keyboard
  this frame, on the app's word, by the same rule and to the same element; set for one frame; a disabled field takes
  nothing; of two set in one frame the last declared has it. **Every element that takes typing takes dropped text** - a field
  and its presets, a text area, a combo field, the tag input's entry, a color field's hex, the find strip's fields, the
  grid's cell editor, the code editor's view and `code_field` - as a paste at the point it is let go: an insertion caret
  in place of the element's own while the drag is held and the frame's focused border round it, `changed` in the frame
  of the drop, the keyboard the frame after, one undo step. A copy only; `read_only`, disabled and number fields take
  nothing. What is taken is `application::FORMAT_TEXT` by name - UTF-8 and no other charset, nor text that names none -
  and what is inserted ends at its first NUL, as the clipboard's text does. **A field takes it from its border in**:
  its frame hands the drag to its value (`drop_onto`), so the padding, the clear mark and a chevron are the value's
  too, as the tag input's frame is its entry's. `changed` can therefore come a frame before `activated`.
- The path field: `path_field_kind_t { open_file, folder, save_file }`, `path_field_options_t { kind, extensions,
  placeholder, width, no_browse, read_only, invalid, disabled, key, source }`, `path_field(builder, label, path,
  capacity, options = {})` -> `field_event_t`. A text field holding a path - a preset, not a second editor - whose
  **frame takes one dropped file** (`application::FORMAT_FILES` with exactly one local path that passes `extensions`,
  or is a directory for `folder`; as a copy or a link; the core's highlight on the frame, the value replaced whole)
  while its value takes dropped text like any field's, and whose trailing folder opens the platform's dialog for the
  kind. The dialog's answer arrives some frames later and is held by the dialog and the field both, freed by whichever
  goes last - a field gone by then is never written to. A path that does not fit the caller's array is not taken, and
  the path the field already holds, from a drop or from Browse, is no edit and reports nothing.
- The reference field (an asset slot): `reference_t { name, detail, picture, figures, icon }` - the name is the last
  thing to give way: where the two words do not fit the detail is not drawn at all, and only then is the name cut at
  its end, to a floor of three ems - `reference_describe_t(user_data, value, &out)` (false = a value the app no
  longer knows, drawn as **missing**),
  `reference_field_options_t { describe, candidate_count, candidate, formats, format_count, resolve, operations,
  user_data, no_clear, read_only, invalid, mixed, disabled, width, key, source }`, `reference_event_t { field, dropped,
  picked, cleared, located, opened }`, `reference_field(builder, label, &value, options)`. The value is the app's
  `uint64_t`, 0 = none, and the field asks for everything about it. **A drop is decided by content**: while a drag
  that offers one of `formats` is in flight `resolve(user_data, format, data, size, &value)` is asked with its bytes -
  on every frame, for every such field, so it must be a lookup - and the frame takes the drag only when it answers a
  value; asked again at the drop, it may answer no, and nothing changes - and the value it already holds, dropped or
  picked again, reports nothing either (a `mixed` field aside). `operations` 0 is `DROP_LINK`. **The picker**
  (`candidate_count(user_data, filter)` / `candidate(user_data, filter, index)`, pulled a screenful at a time) opens
  from the picture and from Enter, Space and Alt+Down, takes the keyboard for its search, and hands it back. Delete,
  Backspace and the x clear unless `no_clear`; a click on the value is `located`, a double click `opened`.
- The text area: `text_area_options_t { placeholder, width, rows (0 -> 3), maximum_rows, wrap, read_only, invalid,
  auto_focus, tab_indents, disabled, maximum_length, key, source }`, `text_area(builder, label, text, capacity,
  options = {})` -> `field_event_t`. The same frame with rows instead of a row: Enter is a newline rather than a
  commit, and the command key with Enter (`application::MODIFIER_COMMAND`, keypad Enter too) is `submitted` - a
  message's send, a commit box's commit - with no newline; `maximum_rows` grows it with its content (keeping one empty row past the text) and scrolls at the cap, and
  the scrolling is the core's - the value element is a scroll container whose one child is the whole content, so the
  wheel, the thumbs and the offset are every scroll container's and an unfocused area still scrolls.
- The tag input: `tag_input_t`, `add_tag`, `remove_tag`, `clear_tags` (the caller's data and the rules over it, so they take no builder) and
  `tag_input(builder, label, &tags, tag_input_options_t { width, placeholder, disabled, key, source })` -> true when
  the tags changed. Enter or a comma commits, Backspace in an empty entry takes the last chip back, the x removes one,
  and leaving the field commits what is left in the entry. The frame is a wrapping row; the entry is a grow child with
  a floor, so the solver decides where the line breaks.
- Core additions the components needed: `interaction(builder, box)` - the resolve's results for the box about to be
  declared (its id as `item()` will name it, its state with the box's own `disabled` / `forced_state` folded as `item()`
  folds them), so a control picks the style of the box it is about to hand over instead of learning its state a frame
  late; `interaction(builder, id)` is the raw form for a caller with an id and no box; `id(builder, label, key)` - both
  combined exactly as `box_t::id` and `box_t::key` are; `set_theme` takes effect at the next `begin` (as `set_scale`
  does), so `theme(builder)` is fixed for a frame and `theme(context)` reports what was set;
  `extent_t::device_pixels` with `fixed(length_t)`, so `fixed(pixels(1))` is a hairline at any scale, and
  `FULLY_ROUNDED` / `pill()` for a box whose height is not known at declaration;
  an element's own `box_t::disabled` and `forced_state` now describe the element as well as its descendants, so
  `item(builder, {.disabled = true}, ...)` takes no press;
  `register_state(..., release, user_data)` - a hook for a value that owns something (a field's `text::editor_t`);
  `color_from_hsv` / `color_to_hsv` in the core module.
- Frame statistics: `core::frame_statistics_t { number, input, declaration, inspector, measure, layout, emit, upload, draw,
  elements, primitives, texts, parallel_texts, shaded_pixels, clipped_pixels, culled }` (the last three: what the
  gpu backend's `upload` asked of the gpu, counted, 0 on software) and `core::statistics(context)` - the phases in microseconds, disjoint, and
  the frame's size. The core measures them whether or not the inspector is shown (its Timing pane draws exactly these), so a
  tool can put a frame budget on screen and a benchmark can compare two engines drawing the same page. Read it **after
  `render` / `present`**: `upload` and `draw` happen after `end` and are charged to the frame they belong to.
- **While a gesture is in flight the pointer belongs to the item holding it**: `hot` is that item or nothing, so no
  other item hovers and the cursor stays the active item's for the whole gesture. What must still work through a drag
  asks the hit instead - `drag_over` / `dropped`, the release that decides a click, the wheel, the scrollbar tracks.
- What group 5 added: `item_t::hovered` is the pointer being *inside* an item, so every item on the hot one's ancestry
  is hovered (a field's frame while the pointer is on the value in it); hot, and with it `hover_time`, key routing and
  what a press activates, stays the innermost item - said of an item by `item_t::hot`, where a
  canvas asks whether the pointer is on its own ground and not on something in it.
- What group 4 added: `face(builder)` - the face a text element declared now would be measured with, so a control that
  lays a paragraph out itself shapes it as the solver would, and `default_face(context)` / `default_font_size(context)`
  the same **without a frame** (the context's default face, and its size in points resolved - the theme's, else the
  face's natural size), for a measurement made where only a `context_t` is to hand; `time(builder)` - the frame's
  time as the resolve read it,
  which a caret's blink is measured against and a headless run drives; `child_id(parent, label, key)` - the id a box
  would get one level under an id the caller already holds, which is what a composite control needs when its frame is
  declared before the focusable element inside it; `register_state` idempotent by name (above), without which the store
  is unusable from a component at all; `item_t::pointer` while an item holds the pointer (above); and an element with
  `overflow` other than `visible` now clips **its own** render buffer as well as its children.
- The numbers: `number_field_options_t { minimum, maximum, step, decimals, unit, width, text_only, steppers, read_only,
  mixed, invalid, disabled, leading_set / leading_icon / leading_text, accent_line, key, source }` with four overloads
  (`float64_t`, `float32_t`, `int32_t`, `int64_t`); `vector_field_options_t { minimum, maximum, step, decimals, width,
  names, colors, uniform, text_only, read_only, mixed, invalid, disabled, key, source }` over `float32_t *` + count,
  `vector2_t`, `vector3_t`, `vector4_t`; `input_group_options_t { id, width, disabled, key, source }` with
  `begin_input_group` / `end_input_group`; and `slider_options_t { minimum, maximum, step, decimals, unit, width,
  value_width, show_value, read_only, invalid, disabled, key, source }` with `slider` (float32 / float64 / int32) and
  `range_slider`. The scrub is `drag` + `relative_pointer` and reads `item_t::drag_total`; the modifiers that make it
  fine or coarse are `modifiers(builder)`. A typed number's text is the person's until the keyboard leaves: taking the
  keyboard changes nothing, the value follows every key that reads as a number (settled by the field's bounds), a
  number the app keeps as another - a narrower type, a percent of a fraction, its own clamp or refusal - leaves the
  text as typed until the keyboard leaves, `changed` is said of the number the caller holds, a value set from
  elsewhere is followed, and Escape puts back the number the keyboard found and not the places shown of it. **A
  number past a type's range is held to its end**: a decimal past a double's, which reads as an
  infinity, is ±`DBL_MAX`, and the field's bounds and type hold it from there - `FLT_MAX` for a float32, the ends of
  an int32 or int64; a NaN is not a number yet, and the value stands (no key types one: the field takes digits, a
  sign and, in a real field, `.` `e` `E`). **A field writes only what it changed**: drawn over an app's NaN or
  infinity with nobody typing, scrubbing or stepping, the value is left as given, to the bit, and no `changed` is
  said; it prints what `%.*f` prints of it.
- What the numbers added: `modifiers(builder)` - the modifier keys as this frame's resolve saw them, so a gesture reads
  its sensitivity from the frame rather than from the OS and a headless run drives it; and `box_t::joined` /
  `scope_t::joined` - the elements inside are segments of one run, which a control honours by squaring its corners and
  leaving the outline to the run. The core only carries the flag down the tree, as it carries `control_size`.
- Popups, menus and dropdowns: `open_popup(builder, id)` / `open_popup_at(builder, id, point)`, `begin_popup(builder,
  id, kind = popup_kind_t::menu)` / `end_popup`, `is_popup_open`, `close_popup`, `begin_context_menu` (on the previous
  **item**'s right-click), `menu_item` (plain and with an icon, and each with `menu_item_options_t { shortcut, selected, key, id, keep_open }`,
  a row built from a person's text, named by `id` and `key`, shown whole; `keep_open`: a row that toggles,
  answering true and leaving its menu open, its check the caller's `selected` - a filter's set ticked in one visit), `menu_separator` (plain or a titled
  group heading), `dropdown(builder, label, items, count, &selected, width = 0)` and `begin_dropdown` / `end_dropdown`,
  each also with `dropdown_options_t { width, key, id, item_id }` (`item_id`: each item named by it and its index, every
  item and the preview shown whole). A popup is a
  `menu`-kind layer: the core places it, caps it, scrolls it, closes it and gives it the keyboard; the component
  contributes the sheet and the rows. A row is a `fit` column's stretched child - "size by content, hit the full row"
  said once - and choosing one closes the popup, so a row that opens something is an ordinary control in a `panel`
  popup instead. **Every menu-kind sheet is the small control size** wherever it is declared - menus, context menus,
  the dropdown, combo and time lists, the toolbar's and the dock's overflow, the code editor's actions; a `panel`
  sheet keeps its place's. `theme_t::large_menus` (false in every preset and in `{}`; the theme file's `large_menus`)
  opts a whole interface into large menus: a menu then takes its place's control size, as a panel does.
- The pickers: `combo_field_options_t { placeholder, width, read_only, invalid, auto_focus,
  select_all_on_focus, leading_set / leading_icon / leading_text, accent_line, key, source }` with
  `combo_field(builder, label, text, capacity, items, count, options)`; `color_model_t { hex, rgb, hsl, hsv }`,
  `color_picker_options_t { alpha, read_only, model, previous, swatches / swatch_count, width, key, source }` with
  `color_picker(builder, label, &color, options)` (`COLOR_PICKER_WIDTH` is its default width; true on a frame the
  color's bytes changed - not for a hue moved at a grey, which moves the kept place and leaves the color. What a
  color cannot say - a grey its hue, black either saturation, white an hsl row's - is the person's and is kept,
  through black, white and grey, in both models and by every door that sets the color, the caller's among them); and
  `color_field_options_t { width, alpha, read_only, invalid, mixed, auto_focus, no_popup, model, swatches /
  swatch_count, key, source }` with `color_field`. `mixed` is the other fields': an em dash until the first edit
  replaces the whole value (an edit there is `changed` whatever it leaves, in every field that has a `mixed` - the value
  held is a stand-in for several), and a swatch that claims no color - its frame alone, neither black nor the checkerboard. A picker's layer is `layer_focus_t::leave`, so the field keeps the keyboard
  while its list narrows. A color field has **no chevron**: the swatch is the door - a zone the control's full height
  running from its leading edge, lit under the pointer - because the color is what a person aims at to change a
  color, and a second mark beside it would only take width from the value. `no_popup` leaves the swatch a plain
  sample that opens nothing, in the room it has as a door, so the value stands where every other color field's does.
  `model` shapes the field too: `hex` is one text slot (and what a narrow row asks for) - its text the person's while
  it has the keyboard, a text that is no color yet kept and changing nothing, Escape putting back the color the
  keyboard found, a color set from elsewhere followed, and the picker's own hex row the same slot;
  the field and the picker in its layer one control over one kept place, `changed` the color's whichever half moved it
  (a `mixed` field's every edit, the color it holds being a stand-in);
  anything else draws the **picker's own channel run** with the swatch as its first segment, so a channel is scrubbed
  and typed in the field exactly as in the layer.
- Dates and times: `calendar_options_t { minimum, maximum, day / user_data, week_start, months, initial_view,
  range_start / range_end / range_preview, week_numbers, adjacent_days, today_button, no_today_marker, today, width,
  read_only, names, source }` - `day` a `calendar_day_callback_t`, `void (*)(user_data, date, calendar_day_t *)`, asked
  for the days drawn and filling `calendar_day_t { disabled, mark, tooltip }` (a dot under the number, a reason on
  hover), and `initial_view` a `calendar_view_t { days, months, years, decades }` - with
  `calendar(builder, label, &value, options)` (true on the frame a day is picked;
  the time of day is preserved); `date_field_options_t`, `date_range_field_options_t` (with `date_range_preset_t`
  spans the app supplies), `time_field_options_t` and `datetime_field_options_t` with their four fields - each with a `today` of its own,
  forwarded to the field's calendar and to what an empty value starts from. The segment
  run is one focusable item holding one item per part - the run takes the keyboard and the chords, the parts take the
  presses and ask for `no_blur` - and Alt + arrow opens the picker so the plain arrows can step a part. The door is
  the **leading glyph**, never a chevron, exactly as a color field's is its swatch: a calendar on a date field and a
  clock on a time field, each a zone the frame's full height from its leading edge and lit under the pointer. A mark
  that opens nothing is not drawn, so `no_calendar` and a time field without `list` carry none and keep the width;
  `leading_set` / `leading_icon` put the app's own picture on that door (or leave a plain decoration where there is no
  layer). A **range** field marks each of its two ends instead - one calendar per date, inside the run, both doors into
  the one picker - because a single zone at the frame's edge can only stand before the first of two dates.
- Panes: `split_axis_t { none, columns, rows }` and `pane_options_t { split, size, minimum_first, minimum_second,
  track_second, proportional, width, height }` with
  `begin_pane(builder, id, options)` / `split_next(builder, options)` / `end_pane(builder)`
  (`split_next` is handed the same options again because it is the call that declares the second region, and that
  region's floor and - under `track_second` - its size have to be this frame's: read back from what `begin_pane`
  recorded they were a frame old, which put a right sidebar at half the window on the frame its pane first appeared
  and a frame behind its divider while it was dragged). A pane is a scroll container; a
  split is two of them with a divider item between. The clamping is the solver's - the regions are grow children
  with weights and floors, and `proportional` is a `percent` of the shell - so nothing measures an extent to work
  it out. The drag is absolute travel from the press and is answered by the next `begin_pane`. **Group 10 added no
  core surface.**
- Chrome: `toolbar_height(builder)`, `statusbar_height`, `actionbar_width`, `titlebar_height`; `begin_titlebar` /
  `end_titlebar` / `titlebar_right`; `toolbar_variant_t { normal, compact }`, `begin_toolbar` (both overloads) /
  `end_toolbar` / `toolbar_right` / `toolbar_separator`; `toolbar_button_t { label, shortcut, set, icon, show_label,
  menu, badge, tint }` with `toolbar_button` / `toolbar_toggle_button` / `toolbar_toggle`; `begin_toolbar_group` /
  `end_toolbar_group` (`box_t::joined`, nothing else); `toolbar_item_t { button, selected, disabled, separator }`
  with `toolbar_items` (the solver's collapsing row plus an overflow menu built from `element_result(...).hidden`);
  `begin_actionbar` / `end_actionbar` / `actionbar_bottom` / `actionbar_item` with
  `actionbar_item_options_t { badge, icon_color, tile, key, id }` (the icon's own color, a tree row's rule;
  **the item keeps the `##` rule** - its tooltip and accessible name are what is before `##`, the whole label
  its id, a change from saying the label whole - and `id` given names it with `key` and says a person's text whole, a
  rail of spaces' form); and
  `actionbar_item(builder, letters, label, selected, options = {})`: the same item with a short text in its
  figure's place - one or two letters, a space's initials - in the figure's color by the same rule, at the figure's
  size, on one line, never cut: made smaller where wider than 1.8 figures, a longer text drawn smaller to stay whole;
  read up to `MAXIMUM_ACTIONBAR_LETTERS_BYTES` (8) and cut back to a codepoint's start, borrowed for the call; null or
  empty draws nothing in the figure's place. The app gives the letters;
  `actionbar_item_options_t::tile` (`actionbar_tile_t { none, tinted, solid, outlined }`): what stands in the
  figure's place - figure or letters - on a rounded square a little larger than the figure, in the mark's color by
  the same rule, the mark drawn smaller inside it; `tinted` a low alpha deeper lit, `solid` the color with the mark black
  or white by its luminance, `outlined` an edge at the figure's line weight; lit is selected or under the pointer;
  `begin_statusbar` / `end_statusbar` /
  `statusbar_right` / `statusbar_item` (two, each taking a `key` for an item with no label to name it, and a
  `statusbar_item_kind_t { normal, accent, warning, error }` - `accent` a filled block, the other two text in their
  token; and two with `statusbar_item_options_t { kind, width, key, id }`: a desk's or a branch's name named
  by `id` and `key`, never the element of another item of its text, shown whole; an item's accessible name is its
  drawn half, or the whole of a person's text) /
  `statusbar_separator`. Every trailing group is a growing `spacer`.
- `last(builder)` skips a **floating root and a scope element**: closing a layer puts back what `last` was before it
  opened, and a scope push leaves it alone. Without that a control that declares its own tooltip anchors the popup its
  click opens to the tooltip, and a control inside a push_forced_state pair is lost behind the scope's own element.
  `splice` leaves `last` at the part's own last element for the same reason.
- What the chrome added: `window(context)` - the window create() was given, which `titlebar_height` reads
  `application::titlebar_metrics` from; `box_t::window_drag` implemented, with `titlebar_drag_at(context, x, y)`
  answering a window's hit test from the last solve's geometry between frames, latched at the press; and
  `application::mouse_button_held(button)` - the OS's live button state, which is the only answer a hit test can use.
  A collapsing container's **floor** became the floor of what may not collapse, so a folding command set gives way
  before the trailing group beside it is squeezed.
- Modals and dialogs: `dialog_result_t { none, accepted, cancelled }`, `modal_t { title, width, dismiss_on_backdrop, bare }` (the title shown whole, never cut at `##` - it names nothing; `bare` is the sheet as a frame alone - no padding but its edge's width, no gap, the window's `background`, no title drawn, its edge `chrome_border` or, where the theme's chrome is flush, `border` at about a third of its strength - for a pane that is a small window of its own)
  and `dialog_t { title, message, accept_label, cancel_label, accept_kind, width, dismiss_on_backdrop }`;
  `open_modal(builder, id)`, `is_modal_open`, `close_modal(builder)` (the modal
  being declared into), `begin_modal(builder, id, modal)` / `end_modal`, `dialog_buttons(builder, accept, cancel,
  accept_kind)`, `confirm_dialog(builder, id, dialog)` and `prompt_dialog(builder, id, dialog, text, capacity)`. The
  layer's root is the **window** - the sheet is centred in it and the dimmed page behind it is an item, so
  `dismiss_on_backdrop` is an ordinary press. Escape and Enter are declared on the sheet and only while nothing is
  open on top of it, so a dropdown or a nested modal inside a dialog takes them first. A modal's name is hashed
  against a namespace of its own rather than the id path: a modal is anchored to nothing, and the button that opens
  one is written inside whatever row or bar it belongs to while the dialog is declared outside all of them.
- What the modals added: `focus_default(builder, id)` - a **weak** focus request, applied only when nothing asked
  outright this frame and nothing holds the keyboard (the first of the frame wins, where `focus()`'s last does). A
  dialog's primary action must answer Return in a dialog that has only buttons and must give way to a field in one
  that has a field, whatever order the two were declared in - and the row comes last, which is the only order a
  caller can write. `frame_size(builder)` - the frame's root in points, which is what a floating root that
  covers the window is sized with; `is_innermost_layer(builder, id)` - is nothing open on top of this layer, which is
  what a control that owns Escape or Enter *inside* a layer has to ask before declaring them; `layer_takes_focus(builder,
  id)` - did this layer take the keyboard, which is what a control asks before making itself a tab stop; and
  `focused(builder)` - what has the keyboard, the read beside `focus()`'s write; and `focus_within(builder, id)` - is the
  keyboard inside that element, a layer opened from inside it included, by its declarer. **New** (B8):
  `layer_withheld_by_menu(builder)` - would an open menu keep back a layer opened where the builder declares now, the
  rule a tooltip is held to; what a component asks of a popup of its own no menu may have over it (the code view's
  hover and signature help).
- **A press that would take the keyboard away gives it to the nearest item round the pressed one that takes it**:
a press on something that takes none inside something that does - a chart in a dock's panel - gives the
  keyboard to the latter. A focusable item, a `no_blur` one, a press inside a layer, `no_blur_on_click_outside` and a
  scrollbar's track are what they were, and a press on no item at all still blurs.
- Tooltips: `tooltip(builder, value, tooltip_options_t { side, gap, maximum_width })` (a plain string, on the element
  before it) and `begin_tooltip(builder, options)` / `end_tooltip(builder)` for more than a line - `end_tooltip` only when
  begin returned true. A `tooltip`-kind layer centred under its anchor, flipping above when there is no room and wrapping
  at 22 em, or at `maximum_width` points where one is given (a card shown both pressed and rested, as wide either way).
  The sheet stays a fit either way - a short line keeps its own width - and a width past the window is held to it as
  every floating root is; 0, below it, not a number or past every finite one is the measure.
  `side` is a **preference** (the flip still applies) and is what a control on a strip down an edge needs: a rail's
  items place theirs to the `right`, since below would put the sheet over the next item down. There is no `align`:
  a tooltip is centred on its anchor's edge, which is what makes a row of them line up. `button_options_t::tooltip`
  has no side of its own - a side is rare enough to be worth the explicit call after the control. An **arrow** at the
  anchor is `theme_t::tooltip_arrow` (points, 0 = none, which is every preset): a look decision for a whole interface
  like `focus_ring_width`, not a per-call one. The core draws it - see `floating_options_t::arrow`.
  - **On an element named by its id:** `begin_tooltip_anchored(builder, anchor_id, options)` / `end_tooltip`, and
    `tooltip_anchored(builder, anchor_id, value, options)`. They are for an element a component declares inside its own
    solve, which the app knows only by its id - a code gutter's zone through `code_gutter_id`.
    - They share `begin_tooltip`'s one body: the same dwell, put away by a press, the same layer, placement and arrow.
    - The layer and the dwell are the anchor's, so an element has one tooltip in whichever form: declare it in one form
      a frame.
    - They answer false, and say nothing, for 0 or an id the last solve did not hold.
  The delay is measured against `hovered` rather than `hot`, so it belongs to the control the call follows and not
  only to whatever part of it the pointer is over; the dwell is the component's, in the state store under the
  anchor's id, and it is put back to nothing while the anchor is held or anything is dragging. A forced `hovered`
  scope shows one without a pointer (headless screenshots); a `disabled` control is never hovered, so its
  explanation belongs beside it. **Group 7 added no core surface.**
- What the pickers added: `color_from_hsl` / `color_to_hsl` in core (the same cone HSV describes, read from the other
  end - what CSS writes a color down in and what a lightness channel edits), and nothing else. The chords a picker
  owns are declared on the editing element and handed back rather than taken from it.
- What the popups added: `element_id(builder, element)` - the id an element is known by (its own, or the nearest named
  ancestor's, the rule an id path already follows), which is what `open_popup` anchors to; `pointer(builder)` - the
  pointer in window points, `modifiers(builder)`'s sibling, since `item_t::pointer` is pixels in an item's own space
  and only while it is hot; and `current_layer(builder)` - the innermost layer being declared into, so a menu row can
  close the popup it is a row of without being told which one it is.
- The tree view: `tree_t`, `tree_node_t` (with `icon_color`: the row's icon alone in a color of its own,
  `{}` (alpha 0) = the core's own - the text's, muted where dimmed; dimmed, the color at half its alpha; kept on a row
  being renamed; a drag's image stays the core's own; and `label_color` / `badge_color`, the label's and the badge's
  own colors by the same rule - `{}` the core's own, `text` and `text_muted` - an editor's tree marking a file's change
  in its name and its status letter; and `highlights` / `highlight_count`, the label's lit runs as
  `text_options_t::highlights` takes them - a query's matched letters, in the theme's `accent`), `tree_event_t`,
  `clear_tree`, `tree_selected` / `tree_select` / `tree_deselect` / `tree_deselect_all`, `tree_expanded` /
  `tree_expand`, `tree_reveal`, `tree_rename` (all in `ui::`, since they are the caller's state and touch no context)
  plus `core::tree_row_t { id, node_index, depth, item, drop_source, content_x, indent, selected, expanded }` and
  `core::tree_options_t { filter, height, multiple_selection, hide_guides, drag_rows, drag_formats, drag_format_count, drag_provide,
  drag_operations, drop_target, drop_block, row_cursor, row_callback, user_data }` with
  `row_cursor` the pointer over a row - `arrow` by default, `pointer` where a click on a row *acts* rather than only selecting -,
  **`drag_formats` / `drag_provide`** (`drag_ids_provide_t(user_data, ids, count, mime_type, allocator, &data, &size)`, the one provider type the tree, the table and the tile view share: a drag
  from a row carries the app's own formats, and the provider is handed the nodes that are dragged in tree order - the selection
  when the pressed row is in it, the pressed row alone when not; a drag that begins on an unselected row selects that row alone,
  whatever modifiers are held - what is carried is what is selected, in every order of events; `drag_operations` 0 = a copy, and with
  `drag_rows` the one drag allows a move as well; **a row among those dragged takes nothing of its own drag**, decided from the
  drag's own bytes and never from the selection, which a key or the app may move under a held drag - every drag a row sources also
  carries `own_format("list-item")`, naming the tree, the row it began on and every row it carries), **`drop_target`**
  (what a row takes from a drag that is not its own tree's reorder: the core's highlight on the row, the drop on `tree_row_t::item`;
  `tree_node_t::no_drop` takes none of it), **`drop_block`** (**New**: a `no_drop` row hands a drag the target
  takes to its parent's row, never further and nothing at depth 0; the aim and every shown row under it light as one
  block, a `no_hit` box the hovered row names through `drop_highlight`, clipped by the view and lit where the aim is
  scrolled out; nothing lights where this tree's own drag would do nothing - every carried row already a child of the
  aim, or the aim among those dragged or under one - by the drag's bytes, the drop still taken and told, unlit;
  `tree_row_t::drop_into`, last in the struct, says the node aimed at, with the option off as well; a reorder is
  untouched; a refused room for the rows declares none that frame, said and the frame marked refused), a **shut folder that springs open** under a drag the tree's rows take, held over it for
  `DRAG_SPRING_DELAY` (`tree_event_t::toggled` says so) - and
  `core::tree_view(builder, &tree, nodes, count, options = {})`. The tree is one item carrying the keyboard for every
  row - the arrows, Home / End, Page Up / Down, Enter and F2 are its chords, no row is focusable and Tab leaves the
  whole control - and the type-ahead reads `item_t::typed`, so letters arrive as typed under any keyboard layout. Rows
  virtualise through spacers rather than a virtual container, whose `declare` runs during the solve and so could not
  report a press on the frame it happened. The row callback runs **inside** the row, before its trailing inset, and
  takes a builder: what the caller declares there is a nested item at the row's trailing edge. `drag_rows` makes rows
  drag sources and drop targets on the core's drag and drop - a row carries its node in a format of the tree's own and
  takes one only while the drag in flight is a row of this tree, read out of its bytes as it declares - and
  `tree_row_t::drop_source` is the node id out of those bytes, with the target row's `item.pointer` in its own space;
  `content_x` and `indent` are what map a pointer's x to a target depth, which is how an edge drop lands at a level
  other than the target's own. **The tree view adds no core surface** but `focus_reason_t`.
- The tile view: `tile_t { label, detail, picture, figures, icon, badge, dimmed, no_drop }` (what a tile shows,
  pulled for the tiles on screen), `tile_view_t { allocator, selected, active, anchor, rename_id, rename_text }` (the
  caller's), `clear_tile_view`, `tile_view_selected`, `tile_view_select(&view, id, add)`, `tile_view_deselect_all`,
  `tile_view_reveal`, `tile_view_rename(&view, id, text)`, `tile_view_id(builder, view, tile = 0)` (a tile's
  element, or the view's own for 0 - what `element_result`, `scroll_offset` and `open_popup_anchored` are asked
  with; it folds the scope it is called in), `tile_view_options_t { tile, label, user_data, tile_size,
  details, zoom, multiple_selection, marquee, drag_formats, drag_format_count, drag_provide, drag_operations,
  drop_target, height, tile_cursor }`, `tile_view_event_t { selection_changed, activated, renamed, context_requested,
  context_tile, context_element, dropped, dropped_on, drop, drag_over, drag_over_tile, tile_size, hovered }` and
  `tile_view(builder, &view, ids, count, options)` - a virtualised, wrapping grid of tiles, a picture and a name
  each. The ids are an array in display order (copied at the call) and the content is pulled, so a tile's place is
  arithmetic and a hundred thousand tiles cost a screenful; it is a **virtual item**, its columns this frame's
  width's. The selection is the **press's** (a press on a selected tile waits for its release); one tab stop with
  the arrows, Home / End, Page Up / Down, Enter, F2 and type-ahead through `label`; a **marquee** in the content's
  space that selects what it crosses by arithmetic and scrolls the view by `edge_scroll`; rename in place; a drag
  from a tile carrying the app's formats through `drag_ids_provide_t` - **what the press left selected is what is
  carried** - with the tiles dragged dimmed and taking nothing of their own drag, both asked of the drag's own bytes; `dropped` / `drag_over` with the
  tile beside the flag or 0 for the background; and a zoom (Control / Command + wheel, a pinch) answered in
  `tile_size` for the caller to keep. `TILE_SIZE`, `TILE_GAP`, `TILE_SIZE_MINIMUM`, `TILE_SIZE_MAXIMUM`,
  `TILE_ZOOM_STEP`.
- The table view: `table_t` (with `anchor` beside `active`), `table_column_t`,
  `table_cell_t` , `table_column_width_t`,
  `table_event_t` (with `reordered` / `reordered_to`), `clear_table`, `table_selected` /
  `table_select` / `table_deselect` / `table_deselect_all`, `table_reveal` (all in `ui::`) plus
  `core::table_row_t { id, row_index, item, selected }` and `core::table_options_t { filter, height,
  multiple_selection, no_header, striped, gridlines, reorder_columns, cell, row_callback, user_data, drag_formats,
  drag_format_count, drag_provide, drag_operations, drop_target, row_takes }` (**a drag from a row carries the app's
  formats** as a tree's row does and through the same `drag_ids_provide_t`, handed the rows dragged in display order
  - the selection when the pressed row is in it, that row alone when not, and then selected alone; `drop_target` is
  what a row takes, with the drop on `table_row_t::item`; **`row_takes(user_data, row_index, row_id)`** is the table's
  `no_drop`, asked as each row on screen is declared; a row among those dragged takes nothing of its own drag) with
  `core::table_view(builder, &table, columns, column_count, rows, row_count, options = {})`. Cells
  are pulled through `cell`, so only the visible screenful is asked for; sorting is an event the
  caller answers by reordering its own array. The resolved column widths are prefix-summed once and
  the header and the body both declare from that array. `reorder_columns` makes a heading a drag
  source: a press that stays put sorts, one that travels reorders, and the drop is reported once as
  the column plus the index it belongs at. `gridlines` draws a `border` rule on every column border
  and under every row - the one part of a grid an app cannot draw for itself, since the column
  geometry is the table's own state; each row draws its own, so they follow the horizontal scroll
  and cost what the visible screenful costs. **The table added no core surface.**
- The property grid: `properties_t` (with `_frame`, this frame's columns, open row and group stack),
  `properties_options_t`, `property_options_t` and `property_group_options_t`,
  `property_event_t { reset, context_menu, activated }`, `MAXIMUM_PROPERTY_GROUPS`,
  `property_group_collapsed`, `collapse_property_group`, `clear_properties` (all in `ui::`) plus
  `core::begin_properties(builder, &properties, options = {})` / `end_properties(builder, &properties)`,
  `begin_property(builder, &properties, label, options = {})` / `end_property(builder, &properties)` and
  `begin_property_group(builder, &properties, label, options = {})` / `end_property_group(builder, &properties)`.
  **Every call takes the grid**: there is no ambient current grid here, as there is no ambient current tree or table,
  and the frame's own bookkeeping lives in the caller's struct because there is nothing else for `begin_property` to
  find its columns by. A row is a `fit` over its value with the grid's row height as its floor, so a taller control
  makes a taller row in the frame it appears; the divider is one absolute item over the whole grid, declared last, and
  its drag is answered at `begin_properties` where the columns are decided. **The property grid added no core
  surface**: the label scrub is `item_options_t::drag_target`.
- A node tree's outline and a node's properties (`ui/components/nodes.cpp`): `nodes_outline_t { tree,
  _rows, ... }` (the tree view's state, ids node handles' values; the rows kept against the tree's versions),
  `nodes_outline_options_t { root, filter, type, height, multiple_selection, move, rename, statistics }`,
  `nodes_outline_event_t { activated, context_menu, moved, moved_from, moved_before, renamed, renamed_from,
  selection_changed }`, `nodes_outline(builder, tree, &outline, options = {})`, `clear_nodes_outline`,
  `nodes_outline_selected` / `nodes_outline_select` / `nodes_outline_reveal`; `nodes_properties_options_t { filter,
  hidden, transient, raw, rename, small }`, `nodes_properties_event_t { changed, committed, followed, renamed,
  enabled_changed }`, `nodes_properties(builder, tree, node, &properties, options = {})`; the seam
  `_nodes_outline_build(tree, &outline, options)` in `ui/components/internal.h` (the suite's and the benchmark's). On the core and the nodes module's
  public doors; what they needed of nodes became public there: `column_at`, `labels_version`, `serial`,
  `value_kind_size`.
- The code editor's **minimap**: `code_minimap_t { enabled, width, line_height, column_width, no_slider }` on
  `code_editor_options_t::minimap`, off until asked for like the change bar and beside the scrollbar rather than
  instead of it. Blocks rather than text (one rect per token run), lines rather than rows, and a bounded window of
  `strip height / line height` lines whatever the file is - a line no thinner than a device pixel (`1 / scale` points),
  so at most the strip's pixel rows. The box is placed first and the window derived from it, so
  the two agree; a press on the track goes to the line pressed and a press on the box picks it up where it was
  grabbed. Changes, diagnostics, find matches and **where the person is** - a selection's lines and every bare
  caret's - are marked on it. `opacity` below 1 makes it
  **float**: no width out of the text, the code under it, drawn over at that alpha. **Strip or no strip** the same marks but the selection's are drawn on the view's vertical scrollbar
  track where the view scrolls (`scroll_track_shows`; a code field that fits shows none), each line at its place along the content the thumb is a ratio of, a hidden line's on its fold, the document
  folded into rows of `ui::CODE_TRACK_MARK` (2 points) so the track holds at most its height's worth of marks
  whatever is marked. The track's press, page and grab are unchanged. No signature changed. **The scrollbar's column is
  opaque**: the editor's ground at full alpha over whatever the view draws there, under the marks and the
  thumb, strip or no strip - an unwrapped line no longer shows through the track; full sideways scroll still brings a
  line's end clear of it.
- Docking: `dock_t` (with `_frame_index` and `_frame`), `dock_node_t`, `dock_panel_t`, `dock_tab_bar_t`, `dock_tab_shape_t`, `dock_event_t`, `dock_layout_node_t`,
  `panel_options_t` (with `figures`: a tab draws an icon before its label, and `tab_text_color` /
  `tab_face`: what it draws the label and that icon *in*, cached with the label since a tab is drawn a frame before
  its panel is begun - the color wins over the selection's, and the face is what an editor marks a preview tab with,
  over a `text::oblique_face` of the one the bar inherits), `dock_event_t::selected` (a tab was clicked - the one already
  open too, since a click gives its panel the keyboard and an app that wants it on its own control asks here - or **a payload
  drag was held over it for `DRAG_SPRING_DELAY`**, which brings its panel forward so the drag can be let go in it; a tab's
  own drag brings none forward), `dock_event_t::sprung` (`selected` came from such a spring and not
  from a click, a drop or the overflow menu - a spring moves nothing of the keyboard's, so an app gives a tab's view the
  keyboard on `selected && !sprung`), `focused_panel(builder, dock)` (the panel the keyboard is in, 0 where
  none, the window's focus no part of it - the dock draws every other leaf's open tab faded by it),
  `dock_panel_id(dock, panel)` (a panel's own element - what an app focuses, reads the rectangle of
  or scrolls - by the dock and the panel, the same id in whichever window shows it, so it takes no builder and folds no
  scope; the dock declares its panels by it),
  `dock_event_t::activated` (a tab was double-clicked; the dock has
  no opinion about what that means, and a tab's element is the dockspace's own so an app cannot ask about it itself),
  `clear_dock` / `close_panel` / `show_panel` / `panel_shown` / `select_panel` / `keep_panel` (a close the
  app answers - `panel_options_t::asks_close`, under which a tab's close mark and middle click and its floating
  window's close close nothing, `dock_event_t::close_asked` and `dock_panel_t::close_asked` say so, and the app
  answers with `close_panel` or `keep_panel`: `panel_options_t::hidden`, a panel the app hides - no tab, no
  content, its leaf's selection kept and nothing written, a leaf of only hidden panels collapsed with its ratio kept, a
  floating window of only hidden ones hidden (`dock_window_t::hidden`) and shown again by
  `application::show_without_activating`: `panel_options_t::tab_detail` and `tab_tooltip`, a tab's second
  text - drawn dimmer after the label, giving way first - and its tooltip on the core's dwell, cached in
  `dock_panel_t::detail` and `tooltip` with the label, every text cut at its room (`DOCK_TAB_LABEL_CAPACITY` 256,
  `DOCK_TAB_DETAIL_CAPACITY` 128, `DOCK_TAB_TOOLTIP_CAPACITY` 4096 bytes) at a codepoint with an ellipsis, and the panel
  known everywhere else - its window's title, its tab's and its panel's accessible name, its drag image - by
  "label — detail") / `request_close_panel` (a panel's close asked by a call - a
  Command+W - by the very rule of its tab's close mark, which goes through it; the answer a `panel_close_t`, `unknown`
  / `not_docked` / `no_close` changing nothing, `closed` as `close_panel`, `asked` marked for the app to answer) /
  `move_panel_beside` (a tab placed immediately after another rather than at the end of the bar: what a tabbed editor
  does when a file is opened from the tab it was opened from) / `dock_layout` / `set_dock_layout` (a leaf the layout
  gives no tab goes as one emptied at run time does: its split collapses, a floating space with it, the main root stays;
  **a split's ratio, or a floating space's rectangle or display bounds, that is not finite refuses the layout whole**,
  said, the dock unchanged) plus `dockspace_options_t` with a
  `builder_t` on its two tab-bar callbacks - and `core::dockspace(builder, id, &dock, options = {})` /
  `end_dockspace(builder, &dock)` / `begin_panel(builder, &dock, id, label, options = {})` / `end_panel(builder,
  &dock)`; `dockspace_options_t` gained `tab_gap`, the points between one tab and the next (0 = they touch, and a
  hairline separates two unselected neighbours), and `lower_tab_bar_height`: the height of every bar that
  does not stand along the dockspace's top edge - a leaf below another in a split into rows, at any depth - 0 being
  the top bar's as `tab_bar_height` resolves, so nothing moves where it is not said. An app whose top bar is as tall
  as a titlebar sets it to its tab height, since a bar below another is no titlebar; the tabs in each bar follow that
  bar's height (`tab_height` where it is less, else they fill it, the angled shape's slant and the corners from that).
  The selected tab's outline is the theme's rather than an option:
  where the preset sets `chrome_border`, the silhouette is stroked in it and left open at the bottom, which is what
  the token has always documented and what separates a selected tab from the bar at all on a light preset.
  **`end_dockspace` is the one call the imgui version did not need**: a panel is a child of the leaf it is
  docked in, and in the core an element is declared inside its parent, so the dockspace is a container - which is
  also where the drop preview goes, since it must draw over the panels. `end_panel` follows the
  popup rule (called only when `begin_panel` returned true), not the imgui engine's "either way". **Docking added no
  core surface**: the bar is `box_t::collapse` with `priority`, the window drag is `box_t::window_drag` - and
  **a tab's drag is a payload**: the tab a `drag_source` of `own_format("dock")` (the dock's
  address and the panel's id, a move; taken by no pattern but its own name), the dockspace's shell an item whose
  `drop_target` takes it with `no_drop_highlight`, the drop applied at the drop's own pointer by the next `dockspace`,
  `dock_t::drag_panel` read off the drag in flight, the image the core's (`drag_image_t::label_color` and `face` for
  the tab's paint) and the preview a declared overlay (`begin_overlay`) under it, easing between zones in the theme's
  fast duration (`dockspace_options_t::no_preview_motion` snaps it; motion at 0 does too). Escape cancels a tab's drag. A point
  in a bar is an insertion in it at any height and beside any edge; the root's band is the dockspace's outer
  `DOCK_ROOT_BAND` on the left, right and bottom, and at the top the band under the bars along the top edge.
  **A dockspace takes an app's drags** - `dockspace_options_t::drop_target` (the formats it takes besides
  its tabs, copied at declaration; null = the tabs alone), shown as a tab's drag is and reported as
  `dock_event_t::dropped` / `drop` (the `drop_t`, moved up the header beside the dock's event with `drop_target_t`) /
  `place` before any panel of the frame is declared - and **a place is said by a panel**: `dock_zone_t` (`none`,
  `centre`, `tab`, `left`, `right`, `top`, `bottom`) and `dock_place_t { leaf_of, zone, before }` (`leaf_of` 0 = the
  dockspace's own: an edge splits the whole, `centre` is where a panel with nothing said goes); `place_panel(dock, id,
  place)` docks a panel there as a tab dropped there would be and selects nothing - a docked panel moves now unless
  what its place names is still on its way, when it waits and moves the moment that one is placed; one not docked yet
  is remembered for its first `begin_panel`; a place may name a panel on its way, which is placed first; any other
  move or a close spends a request; and a place whose `leaf_of` is neither docked nor on its way changes nothing; `move_panel_beside` is "a tab right after that one",
  resolved when applied. Every point of a dockspace is in a zone - a divider's gap is the nearer leaf's - and an empty
  dockspace is one, its own centre. The shell is one target by what is in flight: an app's drag gets the app's
  operations, a tab a move. **One dock, several spaces, a window each** - `dock_space_t`
  (`dock_t::spaces`, the main space first), `dock_t::floating` (off: a dock asks for no window and writes what it
  wrote), `dock_zone_t::floating` with `dock_place_t::rectangle`, `dock_place_t::space_of` (a place in a floating
  space, said by a panel in it), `dock_layout_node_t::rectangle` / `display` / `display_bounds` (a floating space's
  root, one tree after another), `dock_window_t` with `dock_window_count` / `dock_window` / `dock_wants_window` /
  `set_dock_window` / `close_dock_window`, and the helper `dock_windows_t` with `dock_windows_update` /
  `dock_windows_count` / `dock_windows_window` / `dock_windows_context` / `clear_dock_windows`. Every window declares
  the same dockspace and every panel; `begin_panel` answers true in the window whose space holds it, and a panel is
  declared under `box_t::id_root` (the dock's address and the panel's id).
  **a tab is torn out and docked back** in a dock that floats - dragged past every dockspace of the
  dock (`DOCK_TEAR_SLACK` points inside a dockspace's edge before it is over it, and over it to the edge) its panel goes
  into a floating space of its own whose window follows the pointer, made hidden and not focusable
  (`dock_window_t::torn`) and shown once it has laid the panel out, its tab under the grab point; its place is held in
  its leaf until the release - its tab faded with no close mark, and where it was in front a placeholder of its icon
  and name in the muted text color inside a dashed outline in `border` - and let go over nothing the window stays,
  focusable, raised, the panel given the keyboard there; cancelled, everything is as it was. The last panel of a
  floating space moves its own window instead. `panel_options_t::no_float`: the panel never leaves its window.
  `dock_event_t::context_menu` (a tab right-clicked, in the frame of the click: the app's menu for the
  panel, opened at the pointer - it selects nothing and moves no keyboard, and nothing drags by the right button);
  `dock_event_t::closed` is a tab's own close alone, **whether a panel is closed being `panel_shown`'s to say**, whatever
  closed it - a floating window's close closes its panels and tells no event; in a `titlebar` dockspace the one bar at
  its window's top-left corner keeps `titlebar_metrics().left_inset` clear before anything on it (its tabs at the
  larger of that and `tabs_offset` where it has no leading content) and the one at the top-right `right_inset` after,
  as `begin_titlebar` keeps its own clear; and `dock_windows_t::swapchain` - **the helper claims each window it makes
  for `context.graphics`** with it, before it makes the context, and gives the claim back after the context and
  before the window, so `made` and `gone` claim and release nothing. And `select_panel` of a panel on its way - never
  declared, closed and shown again, or docked with a place still to apply - stands until it lands, one request for a
  dock, the last said winning and a request whose panel closes first dropped (`dock_t::_select`).
  `dock_tear_out_t` (`dockspace_edge` = 0, today's road; `window_edge`) and `dock_t::tear_out` -
  under `window_edge` a tab tears out only past every window of the share group, `DOCK_TEAR_SLACK` inward at a window's
  edge; inside one and over no dockspace it is the core's image, and let go there it is where it was, put back exactly
  where it had been torn out and brought back in. The last tab of a floating window moves its window under either.
  **A tab over its own pane stays** - the leaf it is docked in, or the leaf of its
  held place while it is torn out. Where it is that pane's only tab every point of the pane, and the dockspace's outer
  bands where the pane is the whole dockspace, previews the pane whole and moves nothing, reporting nothing; with
  other tabs its sides split and its bar reorders, and its centre stays. Torn out, it is put back exactly where it
  stays - in its slot, its space and window gone.
- The code editor's document: `code_anchor_t { index, generation }` (`= {}` is no anchor; a pool
  handle, so a stale one is refused), `code_document_t { editor, highlighter, language, line_ending, encoding, bom,
  indentation, indentation_source, saved_mark, _state }` (`= {}` is empty; the first use gives it the default allocator; its views' carets are caret sets
  of its editor); `set_code_text(&document, text,
  allocator = nullptr)` (copies: a caller's array may change behind the buffer; false + `error()`, the document as it
  was, for a text past `text::BUFFER_MAXIMUM_LENGTH`, asked before any of it is read, and for its
  copy refused, the old text, line ending, indentation and options kept), `load_code(&document, path,
  allocator = nullptr, options = {}, &result = nullptr)` (the file's bytes borrowed, and the language taken from the
  extension while the document is still plain; its encoding and mark told from its bytes),
  `save_code(&document, path, options = {}, &result = nullptr)` (streamed through a `filesystem::file_t` piece by
  piece, the buffer's own endings, in the document's encoding), `code_document_bytes(document, &list, options = {},
  &unencodable = nullptr)` (the bytes `save_code` would write now, by its own encoder, appended to the caller's
  `list_t<uint8_t>` - what `git::blame` takes as `contents` for unsaved text; `code_bytes_options_t { replace_invalid }`;
  the room had first, the length and the mark, twice the length for UTF-16, so all or nothing: false + error() and
  nothing appended for a room refused, past `UINT32_MAX - 1` bytes, or an unencodable byte without `replace_invalid`),
  `code_text(document, allocator)`, `free_code`, `code_modified`,
  `set_code_language -> bool`, `synchronise_code(&document)`. **A document's state is made by the first door that
  can say no**: `set_code_text`, `load_code`, `reload_code`, `begin_code_reload`, `save_code`,
  `set_code_indentation`, `attach_code_view`, `set_code_language`, `set_code_token_bound` and `set_code_provider` -
  the last three **now `bool`** - answer false and `add_code_anchor` / `add_code_source` `{}` when its room is
  refused, said, the document as it was; a door that only reads (`code_fold_at`, `code_fold_starts_at`,
  `analyse_code`, `take_code_version`) never makes it and answers that there is nothing; `code_editor`'s frame over a
  refused state declares nothing of the editor, is marked refused and asks for the next; `add_code_anchor(&document, offset, side = before)` / `code_anchor_offset` /
  `code_anchor_line` / `remove_code_anchor`; `fold_code(&document, line, folded) -> there was a range there` /
  `code_folded` / `code_line_hidden` / `code_fold_at(&document, line, &last_line)` / `unfold_all_code`;
  `code_fold_starts_at(&document, line)` (whether a fold range begins there: what a gutter asks of every visible line,
  without `code_fold_at`'s walk to the block's end); and the folds in effect, for a view that gives their lines no rows -
  `code_fold_count(document)`, `code_fold_bounds(document, index, &head, &last)` (the visible head line and the last
  hidden one) and `code_fold_version(document)`, which moves whenever the set changes, so one comparison says whether
  what a view applied is still the answer. An anchor is
  a **position and the byte it was placed on**, mapped by `map_offset` under its own side and by `map_range`
  respectively: the position stays in front of what is typed at it, and the anchor is removed when the byte goes.
  A fold is a **range** with its ends mapped the same way, so "a fold whose text was deleted is dropped" is
  `map_range` and not a rule of its own, and its head and last lines are derived from the ends - which is what carries
  a fold onto the line below when a newline is typed in front of its brace. `code_folded` and `code_line_hidden` are
  asked once per visible line by a view, so they are answered from an index in lines derived from those ranges
  (each fold's head, and the **union** of the lines they hide) rather than from a walk of the set: both are binary
  searches over integers and neither costs a piece-table lookup at all. The mapping is lazy
  and every call does it first; a loop editing straight through `document.editor` past `text::EDIT_JOURNAL_ENTRIES`
  calls `synchronise_code` between batches, or its anchors are dropped (and said so, once, in the log).
- The code editor's view: `code_command_t` (folding, the toggles, find, go-to and the
  intelligence commands; `app`, an app's own key, reported as `code_editor_event_t::app_command`
  and nothing else), `code_binding_t { key, modifiers, command, app_command }`, `code_keymap_t`, `code_default_keymap()`;
  `code_marker_kind_t`, `code_marker_t { kind, line, anchor, figures, icon, paint }` (declared per frame by the app:
  a breakpoint list is the debugger's); `code_editor_options_t { read_only, wrap, no_line_numbers, no_gutter,
  no_current_line, indent_guides, whitespace, no_scroll_past_end, folding, highlight_budget, keymap, markers,
  marker_count, marker_column, change_sources, change_source_count, lanes, lane_count, width, height, disabled, key, source }`, `code_editor_event_t { changed, caret_moved,
  activated, deactivated, gutter_clicked, gutter_right_clicked, gutter_hovered, line, column, caret_count, item }`;
  the gutter has two zones: the marker column (and the padding left of it) is the app's, and a press on a **line
  number** right of it selects the line and drags on by lines, with the arrow cursor over those. The app's zone is an
  **item per visible line**, which is what makes a mark in it a control rather than a picture - a mark is drawn into a
  row's own buffer and has no element of its own - so the zone carries the hover (`gutter_hovered`, the line the
  pointer is in *now*), the two buttons apart, the cursor, and an id: `code_gutter_id(builder, id, line, key = 0)`,
  which `open_popup_anchored` hangs a menu of actions off. All three report in the frame the press or the move
  happened, read back through `interaction` from the resolve rather than out of the solve they are declared in.
  `marker_column` keeps the column there with nothing in it **and** says the zone is a control of the app's, which is
  what puts the hand over it - a column there only for a provider's diagnostics is a display, and a hand over one
  would promise an action nobody wrote. The gutter is a **row of lanes** - `PADDING | markers | leading | numbers | folds |
  trailing | change bar | PADDING | text` - and one walk places every one of them, so the width, the drawing and the
  press zones cannot disagree. `code_lane_side_t::text` is the side outside the trailing padding, hard against the
  code: a column meant to read as a margin of the text rather than as one of the gutter, which moves the change bar
  off the text by exactly that column. `code_change_t { none, added, modified, removed }` and `code_change_range_t { begin,
  end, kind, paint }`, published by a source with `publish_code_changes`, feed the view's own **change bar** against the
  text, from the sources `change_sources` lists, the first winning a line; a range's paint, or its kind's
  `theme_t::editor.change_added / change_modified / change_removed` (a green, a blue and a red of each preset's own
  palette; drawn only while a listed source is alive, so no source of changes, no column of color); a removal is an empty range at a line's start, drawn as a wedge at its top edge, since what is
  gone sits between two lines. `numbers_interactive` makes each line number a zone (hover, hand, underline,
  right button, `code_gutter_id(builder, id, line, CODE_NUMBERS_LANE)`); a left press on the number, or in the gutter's
  padding right of it on that row where no lane stands between, let go before the drag
  threshold, is a click on the **pressed** line - `gutter_clicked` with `gutter_lane == CODE_NUMBERS_LANE`, nothing
  selected, wherever the pointer was let go - and dragged past it selects lines as before; a modifier keeps the
  old press. An interactive lane's words are underlined under the pointer. `changes_interactive` makes the bar's marks presses, reported as
  `gutter_lane == CODE_CHANGES_LANE`, and `code_change_at(document, sources, count, line, &at)` ->
  `code_change_at_t { first_line, last_line, kind, paint, source }` says which change a line is in, as the bar draws it. `code_gutter_lane_t { id, width, side,
  draw, text, user_data, interactive, text_alignment, text_paint, fill, characters, run }` is an app's own lane - a blame
  column, a coverage strip - sized `width` points or, with `characters`, that many digits of the view's face and its
  inset either side (at most `CODE_LANE_MAXIMUM_CHARACTERS`), where `text` is laid out in the **view's** face, inset from both edges of the lane and truncated to what is left, so
  the app touches no text API, `fill` is the column's own ground under it - data, so nothing of the app's has to outlive the frame, and painted as
  the whole column where everything else about a lane is per line - and
  `interactive` gives it the marker column's whole machinery. `run(user_data, line)` - an earlier line of the run a
  line is in (the line above will do), or the line itself exactly where a run begins - makes the lane's words a **run's** (blame: a commit's lines): `text` is asked of a run's first line
  alone, and while a run covers the view's top its words **stand at the lane's top**, one row tall, until the next
  run's first row pushes them up - the pinned band's rule, at its cover. `run` is asked once a visible line a frame and
  a few times more, so it is answered in bounded time, never by walking a run - and `text` of any line of a run gives
  the run's words, since the standing words are the answered line's. A press or a hover on the standing words
  is the line under them, not the run's first line. Only one lane can report, since only one item can be
  hot: `gutter_lane` says which the three fields are about. `code_line_wash_t { line, anchor, lines, paint }` in `code_editor_options_t::washes` is the app pointing at **where**
  in the file something is - the line a hint is about, a diff hunk's body, a conflict's half, the statement a debugger
  stopped on. Lines and not bytes on purpose: coloring *text* is the language seam's (semantic tokens paint runs,
  diagnostics underline them), and what no seam covers is the row as a place. `lines` 0 is one line, so a hint names
  only its line and a hunk needs one entry; it is drawn over the current-line wash and **under** the selection and the
  find fills, covers every visual row of a wrapped line and none of a section's, and several on one line compose in
  declaration order. A paint rather than a theme token, because what a tint means here is the app's.
  `code_section_t { id, line, anchor, side, height, declare, user_data }` (`side` a `code_section_side_t { below,
  above }` - `above` is anchored to the line below the gap, which is where a deletion sits) in
  `code_editor_options_t::sections` is a **section**: rows between two lines that the app declares into - a peek, a
  deleted hunk, a suggestion with Accept and Cancel. A line's rows become `above + text + below`, so the file below it
  moves down and everything that already speaks rows (scrolling, folds, the caret's y, the viewport's cost) is
  unchanged; the rows are **not lines of the buffer** (no caret, no find, no selection of their own), but what is in
  one may edit the document like any app code. `height` is points **rounded up to whole rows** and there is no `fit` -
  rows are placed before anything in them is measured; `side` is `below` or `above` (a deletion hangs above, because
  what is gone sits between two lines); `declare` runs inside the view's solve, is handed the section with its `line`
  resolved, and anything acted on outside it is answered next frame.
  `reveal_code_section(&view, section)` scrolls one into view and `code_row_height(builder)` is the unit a pane
  is sized in. `code_editor_options_t::pinned`, a `code_pinned_t { heads, head_count, height, declare, user_data }`
  with `code_pinned_declare_t (user_data, builder, pinned, head, area)`, is **a band pinned at the view's top** naming
  the part (`heads`, ascending lines) the top lines are of, while its head line has begun to leave the top - none at
  the top of the file; chosen in the solve; pushed up by the next head, the band ending at that head's row; the top
  `height` points counted as covered by every reveal, a page and a centred jump whenever `height` > 0; over the gutter
  and the text, under find's widget; a press on its bare ground places no caret. **New** (B8):
  `code_editor_options_t::popup` and `popup_user_data` (last), a `code_popup_declare_t (user_data, builder, popup)`
  declaring a hover's or a signature's provider answer into the popup with `code_popup_t { kind (code_popup_kind_t
  hover, signature), hover, signature, width, maximum_height }`, false = nothing declared and the plain paragraphs
  drawn; hover and signature help are `popup` layers that leave focus - entered by the pointer, kept
  `CODE_HOVER_LEAVE_SECONDS` on the way, at most `CODE_POPUP_MAXIMUM_HEIGHT_EM` ems and half the window tall and
  scrolled past it, the provider's text cut at `CODE_POPUP_DOCUMENTATION_BYTES` back to a sequence's start. A double click on the "…" a folded block leaves behind opens it again;
  **A code block**: `code_block(builder, text, options = {}, source = here())` and
  `code_block_size(builder, text, options = {})` (points: the widest line's cells across, the lines down, no
  scrollbar - or, **given a `width`**, the outer box's whole size); `code_block_options_t { language (null plain),
  font_size (0 the scope's), face ({} JetBrains Mono, one not monospace said once and refused), tab_width (0 4), id
  (null "code block"), key, version (0 = hashed each frame), width (0 = grows) }`. **New**: `width`, the
  points the block stands in - its outer box that wide and the scrollbar's room decided now by `scroll_track_shows`,
  so `code_block_size` with the same options is what is drawn, from the first frame and for a row measured ahead; a
  width negative or not finite is refused, said where it first differs, and it grows - display only, on the grid, its own copy of the text (never read after the call), the lines inside the
  clip alone laid out through `box_t::placed`; `CODE_BLOCK_MAXIMUM_LINES` and `CODE_BLOCK_MAXIMUM_BYTES` bound what is
  kept, the rest one muted "N more lines". **New**: **a selection the app owns** -
  `selected_begin`, `selected_end` (bytes, half open; equal = none) and `selection_inactive` - drawn in the theme's
  selection fill (or its inactive one) under the range by the grid's rule, inside the block's clip, for the lines seen,
  never trusted (clamped, a reversed range none, an offset inside a code point moved to its start; over a cut line's
  mark and the "N more lines" row where it reaches them); and **`code_block_offset_at(builder, id, key, point,
  &offset) -> bool`**, the byte under a point in `pointer(builder)`'s space as of the last solve - clamped outside the
  box, a cut line's true end on its mark, the text's end on the lines mark - false where the block was not solved
  the frame before. A press on a block's text is the item's beneath it: the block's own are its scrollbar and the wheel.
  **New**: `marks` / `mark_count`, a `code_block_mark_t { begin, end, paint, lines }` each - a row's ground across the
  block's shown width (`lines`) or a band under the bytes - in the order given, under the selection, never trusted.
  **New**: `padding` (`edges_t`, points; {} none), the block's own room round its lines - the lines stand in
  it and scroll through it to the block's edge, a line mark's ground runs through it to the edges, the sideways track
  sits on the bottom edge over the bottom padding (the block grows only by what the track is taller),
  `code_block_offset_at` steps over it, and `code_block_size` holds it (given a width, the lines fitted inside its
  sides; grown, added round them); an edge negative or not finite is 0, said where it first differs.
  `code_editor(builder, id, &document, &view, options = {})`. The view is a `virtual_item` - the container **is** the item,
  and its rows are declared inside the solve - so every per-frame cost is the viewport's: the visible lines are laid
  out, the visible lines are colored, the highlighter's frontier moves by `highlight_budget`, and the line map that
  turns a line into a row is a Fenwick tree the edit journal moves. The keys are two tables looked up in order (the
  text keymap first: a chord that edits is an edit), declared only while the view has the keyboard and only for what
  the options leave something to do - which is how Tab leaves a read-only view. **The code editor added two things to
  the core**: `virtual_item` and `item_t::click_count` (a triple click selects a line, and counting clicks is the
  resolve's job because the interval, the distance and the clock are).
- Views of a document: `code_view_t { carets, find, wrap, wrap_toggled, whitespace, whitespace_toggled, seen_wrap, seen_whitespace, navigation,
  navigation_index, ... }` (`= {}` is a view not yet drawn; the app's, as the document is) and `code_find_t { query,
  replacement, replaced, open, replace_mode, match_case, whole_word, in_selection, go_to_open, go_to_line }`
  (**new** `in_selection`: find in selection, scoped to the primary selection's range as it was turned on, a mark the
  view owns; opening find over more than one line turns it on; `code_command_t::toggle_find_in_selection`, Alt+Cmd+L /
  Alt+L); `code_editor(builder,
  id, &document, &view, options)` draws it; `attach_code_view(&document, &view) -> attached` (what its first frame
  does, for an app that places its carets or restores it before it is drawn; false + `error()` for a view of another
  document, which `code_editor` refuses too); `free_code_view(&document, &view)` (its carets detached and every mark it
  owns removed; `document` null once `free_code` has freed it). The scroll is a line and a place in it, never points
  (behind two doors, below). The six doors take the view (`open_code_find`, `open_code_go_to_line`, `reveal_code_section`,
  `trigger_code_completion`, `trigger_code_signature`, `show_code_hover`) and need no frame. `code_editor_event_t`
  gained `jumped` with `code_jump_t { from, to, location }` (every jump the view made; `location.path` set for another
  file, replacing `open_location`) and `navigate_past` (`code_navigate_past_t { none, back, forward }`: Back or
  Forward with nothing left in the view's stack). The find strip's current match is derived from the selection.
- Marks, and folds per view: `text::mark_t { index, generation }`, `text::mark_kind_t { anchor,
  range }`, `text::mark_description_t { kind, offset, side, begin, end, owner }`; `add_mark(&editor, description) ->
  mark`, `mark_where(editor, mark, &offset, &begin = nullptr, &end = nullptr) -> live`, `remove_mark(&editor, mark)`.
  Every command moves every mark, the acting set's own included; a mark goes with the set that owns it and with
  `editor_set_text`. `code_anchor_t` keeps its shape and calls, now a mark of the document's editor: never dropped for
  edits outrunning the journal, and the warning that said so is gone; `synchronise_code` now brings only a provider's
  answers up. The folds are the view's: `fold_code(&document, &view, line, folded)` (attaches a view that is not yet),
  `code_folded(&document, &view, line)`, `code_line_hidden(&document, &view, line)`, `unfold_all_code(&document,
  &view)`, `code_fold_count(&document, &view)`, `code_fold_bounds(&document, &view, index, &head, &last)`,
  `code_fold_version(&document, &view)` - the questions take the document by pointer, since answering one lets go of a
  fold an edit left on one line; `code_fold_at` and `code_fold_starts_at` stay the document's. `code_view_t::navigation`
  is a list of marks; the view's top line is a mark (`_top`).
- A save over a file changed on disk: `ui::code_save_options_t::overwrite_changed`,
  `ui::code_save_conflict_t { none, changed, deleted }` in `ui::code_save_t::conflict`; `filesystem::commit_check_t {
  unchanged(user_data, target), user_data }` and `filesystem::commit(file, &stamp, &check)` - the question asked of the
  file a save replaces after the staging file is written and synced and just before it takes the path. Behaviour:
  `save_code` to the place the document last read or wrote refuses over other bytes, or no file, than it read or wrote
  there (false + `error()`, `result->conflict`, the file as it was) unless `overwrite_changed`.
- A document's file moved: `ui::code_file_moved(document, path) -> ui::code_moved_t { none, followed,
  other_file, missing, refused }` - the remembered place moved to `path`, and what is remembered of the file followed
  only where the file there is the one remembered (its stamp, else its bytes); otherwise kept as the old file's, so the
  next save refuses and asks. Main thread. Behaviour: `load_code`, `reload_code`, an applied `code_reload` and
  `save_code` have the rooms of what they remember before they touch anything, so a refused one answers false (a
  reload `refused`) with the document and the file as they were.
- A line of any length, graphemes and words: `text::buffer_previous_grapheme(buffer, offset)`,
  `text::buffer_grapheme_count(buffer, begin, end)`, `text::buffer_word_at(buffer, offset, &begin, &end)`,
  `text::buffer_previous_word(buffer, offset)`, `text::buffer_next_word(buffer, offset)` - the boundaries read in
  place over the line holding `offset`, never a copy of it. **Changed**: `text::previous_grapheme` is exact through a
  run of any length (it backed up a fixed 64 codepoints, and a longer cluster or run of regional indicators answered
  wrongly); every caret command of the editing core reads its line through a window and allocates nothing; the code
  view's event column is kept and moved by the distance the caret went.
- A line of any length, the tokenizer's bound: `text::TOKENIZE_LINE_BYTES` (20 000), `text::highlighter_set_bound(&highlighter,
  bytes)` (0 = the default, UINT32_MAX = none; drops the states), `text::highlighter_bound(highlighter)`,
  `text::highlighter_text(highlighter, buffer, line, allocator)` (the line's bytes to the bound), `token_provider_t::bound`;
  `ui::set_code_token_bound(&document, bytes) -> bool`, `ui::code_token_bound(document)`, `ui::COMPLETION_WORD_BYTES` (65 536).
  **Breaking**: `text::MAXIMUM_LINE_TOKENS` is gone - a token array is a token a byte of what the bound reads.
  **Changed**: a line longer than the bound is colored over its first bound bytes and drawn plain after, a hairline
  where the color stops and the hover there saying so; its exit state is its entry state. A line of more than 1 024
  tokens is colored whole (it was plain past them). The word highlight searches the bytes shown and a margin;
  completion's document words come from at most `COMPLETION_WORD_BYTES` either side of the caret.
- A line of any length, the scroll inside a line: `code_scroll_t::offset` - the byte of its line the top row begins at,
  what a wrapped line longer than `CODE_ROW_BYTES` is held by; it wins over `row` for such a line unless it is 0 and
  `row` is not the line's first text row. `ui::CODE_WRAP_TREES` (8). **Changed**: where the view wraps, a long line is
  wrapped a byte-row at a time and its rows counted in a tree - seeded, corrected as seen - and the minimap shows it a
  row a byte-row as unwrapped; the view's top mark stands at the top row's byte, not its line's start. **Record**: the
  `scroll` entry has a fifth value, `offset`; a record of four - written before - reads with it 0, placed by its row.
- A line of any length, reads within a limit: `text::buffer_previous_grapheme_within(buffer, offset, limit, &start)`,
  `text::buffer_word_within(buffer, offset, limit, &begin, &end)` (false, having read no further, past `limit`),
  `text::buffer_next_boundary(buffer, from, at)` (forward from a cluster's start, nothing before it read);
  `ui::CODE_ROW_STARTS` (2 048), `ui::CODE_ROW_START_WINDOW` (1 024), `ui::CODE_POINTED_WORD_BYTES` (1 024). A code view
  keeps the row starts of its long lines. **Changed**: a word longer than `CODE_POINTED_WORD_BYTES` gets no hover and no
  Command-held link.
- A line of any length, the long lines found: `text::buffer_next_grapheme(buffer, offset)`,
  `text::buffer_long_lines(buffer, length, &lines, &pushed) -> bool` (false, said, when a push is refused, what it
  pushed kept and counted), `text::line_cache_kind_t` (line, row, tokens) and
  `line_cache_entry_t::kind` / `row_begin`, `text::cached_row(&cache, context, editor, set, line, begin, end, last,
  style, options, tokens = {})`, `text::cached_row_tokens(cache, line, begin, &count)`,
  `text::cached_long_line_tokens(cache, line, version, &count)`; `ui::CODE_ROW_BYTES` (1 024). **Changed**: where a
  code view does not wrap, a line longer than `CODE_ROW_BYTES` is drawn as rows of that many bytes, each an element
  (`"row"`, key `line + 1 + (row << 32)`) with a wrap mark in the gutter beside the later ones (`"wrap"`); the map,
  `code_offset_rectangle`, the reveal and the minimap count and place by rows. A short line is unchanged.
- Stamps: `filesystem::file_identity_t`, `filesystem::file_stamp_t`, `filesystem::stamp(path, &out)`,
  `filesystem::stamp(file, &out)`, `filesystem::stamps_equal(first, second)`; `read`, `read_text` and `commit` take a
  last `file_stamp_t *stamp`. **Changed**: `path_info_t` gains `changed_time`, and `created_time` is the birth where the
  platform keeps one and 0 where it does not - it was POSIX's change time (SDL's `create_time`). `info` asks the OS
  itself, once, and no longer SDL.
- A reload on a worker: `ui::begin_code_reload(&document, jobs, path, options = {})` (false + `error()`
  when the jobs queue is full, or when the room for the job, its copy of the text or its bridge is refused;
  a diff refused on the worker is a `refused` reload) and `ui::code_reload(&document, &result = nullptr)` answering a
  `ui::code_reload_status_t { none, running, applied, conflicted, refused, superseded }`; `text::buffer_replace(&buffer,
  begin, end, text)` - one locate, one version, **one journal record** for a replacement, which every editor write and
  every undo and redo now makes (behaviour: the journal holds a replacement as one record where it held an erase's and
  an insertion's, so a place at the far edge of what was replaced maps behind the new text, as a mark does);
  `text::bridge_map_untouched(editor, bridge, &begin, &end)`; `text::diff_t::bounded`; `relay_error(message)` (above).
  **Changed**: `ui::code_document_t::saved_mark` is a `uint64_t`, so that `ui::CODE_NO_SAVED_STATE` (`UINT64_MAX`, what
  a reload that carried typing leaves it at) is past every 32-bit undo mark.
- A file changed on disk: `text::editor_apply_diff(&editor, diff, after, &marks_freed = nullptr)` -
  a diff's edits as one undo step, refused only past the buffer's limit; `ui::reload_code(&document, path, options = {},
  &result = nullptr)` with `ui::code_reload_t { encoding, replaced, edits, marks_freed }`.
- Two texts compared: `text::diff_range_t { old_begin, old_end, new_begin, new_end }`,
  `text::diff_t { hunks, edits }`, `diff(old_text, new_text, allocator, &out) -> bool` and `diff(const buffer_t &old,
  new_text, allocator, &out) -> bool` (false, said and `out` empty, when its room is refused),
  `diff_free(&diff)`; new configuration `text::DIFF_WORD_LINES` and `text::DIFF_WORD_BYTES` (32 and 4 096). `text::diff_side_t { old_text, new_text }` and `text::diff_changes(diff, side,
  text, begin, end, out, capacity) -> count`: one side's changed bytes inside a range, clipped, in order, widened to
  grapheme clusters' edges, by halving over `edits`; snprintf's rule for the count.
- Indentation by columns. **Changed**: `text::editor_options_t::indent` (a string) is now
  `indentation`, a `text::indentation_t { tabs, width, tab_width }` - which loses `found` (detection reports it
  through `detect_indentation(..., bool *found = nullptr)`) and gains `tab_width` - and `ui::code_indentation_t` is
  gone: `code_document_t::indentation` and `set_code_indentation` take the text one. Behaviour: Tab and Shift+Tab
  shift each line by one level of columns, its leading whitespace rewritten in the indentation's kind; Tab at an empty
  caret jumps to the next stop; Backspace with only spaces before the caret goes back to the previous stop.
- The indentation the document owns: `ui::code_indentation_t { tabs, width, tab_width }` (the
  text one),
  `ui::code_indentation_source_t { language, detected, app }`, `code_document_t::indentation` and
  `::indentation_source`; `set_code_indentation(&document, indentation) -> false past the limits`;
  `text::detect_indentation(const buffer_t &, fallback)` beside the string form; new configuration
  `ui::CODE_MAXIMUM_INDENT_WIDTH` (16), and `CODE_TAB_COLUMNS` only the fallback for a language with no indent.
  Behaviour: a file indented otherwise than its language types its own indentation; tabs are drawn, guides
  stepped and folds counted by the document's widths; `set_code_language` detects again unless the app set it.
- What a file is, at load and save: `ui::code_document_t::encoding` and `::bom`;
  `load_code(document, path, allocator, const code_load_options_t &options = {}, code_load_t *result = nullptr)` with
  `code_load_options_t { as_text }` and `code_load_t { encoding, replaced }`; `save_code(document, path, const
  code_save_options_t &options = {}, code_save_t *result = nullptr)` with `code_save_options_t { replace_invalid }` and
  `code_save_t { unencodable }`; new configuration `text::ENCODE_SLICE_BYTES` (64 KiB). **Changed**: `text_encoding_t`
  loses `utf8_bom` - the mark is `bom_length` and the document's `bom`, apart from the encoding. Behaviour: a UTF-8
  mark leaves the text, UTF-16 is converted, a binary file is refused unless `as_text`, a lossy UTF-16 save is
  refused unless `replace_invalid`. **Changed**: a binary file's refusal - by `load_code`, `reload_code` or
  the reload job - says nothing: false (or `refused`) and `encoding` binary, `error()` untouched and nothing logged.
- What a file is, the text half: `text::text_encoding_t { utf8, utf16_le, utf16_be, binary }`
  and `detect_encoding(bytes, length, &bom_length)`; `utf16_to_utf8(bytes, length, big_endian, allocator, &replaced)`
  (a refused room is a null text, said);
  `decoded_text_t { encoding, bom, replaced, converted, text }`, `decode_text(bytes, length, allocator, &decoded)` -
  load_code's rule for any bytes, which load_code itself now reads a file by - and `decoded_text_free`;
  `utf16_writer_t { big_endian, replaced, pending, pending_length }` and `utf16_write(&writer, chunk, last, out)`;
  `indentation_t { tabs, width, found }` and `detect_indentation(text, fallback)`; new configuration
  `text::TEXT_SNIFF_BYTES` (1 024) and `text::INDENTATION_GUESS_LINES` (10 000). The grapheme Control class is UAX #29's
  whole: a format character (U+200B, U+FEFF, the directional marks, U+2060-206F, ...) no longer joins a mark after it.
- Others' carets: `ui::code_remote_caret_t { set, name, paint, show }` and
  `code_editor_options_t::remote_carets` / `remote_caret_count`. The set is a caret set of the document's editor the
  app attaches; its carets are drawn steady in `paint`, its selections a ground under the person's, and its name a tag
  at the primary caret that never covers the caret's row - above it, below it on the first visible row, the side with
  more room in a view one row tall - slid left inside the text area. Additive.
- A run's fill: `text_run_t::background` ({} = none), `background_radius` and `background_padding` (points)
  - inline code's box, drawn behind the glyphs of each line's piece of the run, rounded at the run's own ends and square
  where a wrap cut it. Its room across is `text::span_t::inset_before` / `inset_after` (pixels): added by layout to the
  span's first and last glyph's advance, so wrapping, `measure` and the hit test see it; a sideways padding with no
  inset overlaps the glyphs beside it.
- Range styles, the lines: `text_run_t::strikethrough_paint` ({} = none) and
  `text_decoration_t::dotted`, so a run carries an underline-class decoration and a strike-through at once, drawn from
  the face's metrics; `text::token_t::modifiers`, carried from a provider's layer through the overlay. A code row's
  runs take the app's style lines: one underline a run - a diagnostic's squiggle, then the Command-held link, then the
  styles, the later source over the earlier - and the style's strike-through, else a deprecated token's in its own
  color. Additive: zero is a run with neither and a token with no modifiers.
- Range styles, the grounds: `ui::code_underline_t { none, straight, wavy, dotted }`,
  `ui::code_range_style_t { background, box, underline, underline_paint, strikethrough, foreground }` (`foreground`:
  the glyphs' own color over the token kind's, the later source's over the earlier; the Command-held link and a
  disabled view's dimmed paint keep theirs), `ui::code_style_range_t { begin, end, style }`; `publish_code_styles(&document, source, version, ranges, count)` (read
  in place until the source's next publish of them; refused and said for ranges out of order, overlapping or past the
  version's text); `code_editor_options_t::style_sources` / `style_source_count`, composed in the order listed. A row's
  grounds are one list in one order - current line, washes, range backgrounds, selection, word highlight, find, then
  every box (the bracket pair's included).
  Nothing existing changes.
- Change ranges. **Breaking:** `ui::code_line_change_t`, `code_editor_options_t::changes` and
  `change_count` are gone. In their place `ui::code_change_range_t { begin, end, kind, paint }` - bytes of a version a
  source took, sorted and not overlapping, a removal an empty range at a line's start, `paint` {} for the kind's theme
  color - published with `publish_code_changes(&document, source, version, ranges, count)` (read in place until the
  source's next publish; refused and said for ranges out of order, overlapping or past the version's text) and drawn by
  the views that list the source in `code_editor_options_t::change_sources` / `change_source_count`, the first listed
  winning a line. The lane is there while a listed source is alive and the theme or one of its ranges has a color.
  `make_code_changes(diff, allocator, &ranges, paint = {})` makes a `text::diff`'s hunks change
  ranges: added, removed (empty, at the line after) and modified over the new lines, pure, for any thread.
  `take_code_version(&document, source, &version)` holds a version alone and copies nothing, for a source that reads
  the text as it is; false and 0 for a stale source or a refused room. To move: take the version, turn each line into its bytes
  (`buffer_line_offset` of it and of the next line; a removal the one offset), publish once per diff, and list the
  source.
- Sources: `ui::code_source_t { index, generation }`, `ui::code_snapshot_t { version, text, allocator }`;
  `add_code_source(&document)`, `remove_code_source(&document, source)`, `code_source_alive(document, source)`,
  `take_code_snapshot(&document, source, allocator, &snapshot)` (false, nothing taken, for a stale source or a refused
  copy), `free_code_snapshot(&snapshot)`,
  `publish_code_source(&document, source, version)`, `code_source_published(document, source)`,
  `code_source_offset(document, source, version, offset, side, &out)`; new configuration `ui::SOURCE_VERSIONS_HELD` (16).
  A version is held, as its bridge to now, until the source publishes for it or a later one; the provider's sends are a
  source of their own. Nothing existing changes.
- Brackets from the syntax layer. A language with no tokenizer (`language_t::tokenize` null) takes
  its brackets - matching, `go_to_bracket` / `select_to_bracket`, bracket folds and the gutter's markers - from its
  provider's syntax layer, its spans of kind `bracket`, placed through that version's bridge; nothing matches or folds
  until that layer has published, and a restored bracket fold is held until it has. A language with a tokenizer keeps
  the lexer's brackets whatever its provider calls them. A diagnostic's lines are its bytes' lines: `end` is exclusive,
  so one ending at a line feed marks that line alone, in the gutter and the minimap. **Fixed:** a bracket fold's head
  line is counted all the way along - `if (x) {` and `void f() {` open their blocks (they opened none: the balanced
  `()` was taken for the block's end), in the lexer's brackets and the layer's alike.
- Every provider answer in bytes. **Breaking:** `text::diagnostic_t::range` is now `begin, end`
  (bytes of the version it was computed at), `text::hover_t::range` is `begin, end`, `text::fold_range_t` is `begin, end`
  (its first line's start to its last line's end) in place of `first_line, last_line`, `text::location_t` gains
  `offset` (a byte of the version answered, read when `path` is null; `position` stays for another file), and
  `hover`, `definition`, `completions` and `signature` take `uint32_t at`, a byte of the version acknowledged, in place
  of a `position_t`. The provider converts its own lines with the text it holds: new `text::line_starts(text, &starts)`
  (false, said, when the table's room is refused),
  `text::offset_at(text, starts, position)` and `text::position_at(text, starts, offset)`, which both built-in
  providers now use. `ui::code_document_diagnostics` and `code_line_diagnostic` hand bytes of the text as it is now;
  an app's panel takes the line and column from the buffer (`buffer_line_of`, `buffer_line_offset`). The editor keeps
  no line table of the texts it sent - 10.6 ms a send and 64 MB at a full window, at a million lines, gone.
- A provider's answers on the bridge: diagnostics, fold ranges and the live answers are placed through
  the bridge of the version they are about, with that version's line starts kept beside it, for the last
  `ui::ANALYSIS_VERSIONS_HELD` versions sent - never dropped for outrunning the journal, and an answer for an older
  version than the last sent is placed rather than left out. Behaviour: a diagnostic at a replacement's far edge goes
  behind the new text, as a caret does; a provider's fold range is a byte range, so a line written in front of its head
  is no longer taken into it. An edit made to `document.editor.buffer` directly, behind the editor, moves no answer.
- Color published by range. **Breaking:** `text::semantic_token_t`, `language_provider_t::semantic_tokens`
  and `ui::MAXIMUM_SEMANTIC_TOKENS` are gone. In their place `text::token_layer_t { syntax, semantic, count }`,
  `text::token_span_t { begin, end, kind, modifiers }` (bytes of the version published, sorted, not overlapping),
  `text::TOKEN_MODIFIER_*` (`deprecated` among them) and `language_provider_t::tokens(user_data, document, layer, &spans,
  &version) -> count`, read in place until the layer's next publish and placed through a bridge begun at each send - a
  layer published between frames (before the frame's ui is built, or by `run_on_main`), never inside a call of the
  provider's, since the editor keeps a layer's pointers through the frame's draw (the copied lists, `diagnostics` and
  `fold_ranges`, are not bound by this); new
  configuration `ui::ANALYSIS_VERSIONS_HELD` (16). The view draws the lexer, the syntax layer and the semantic layer
  merged per character (`plain` transparent), the minimap the same. `text::is_word_character(codepoint)` is public: the
  end rule's test, and `word_at`'s. `text::bridge_last_at(editor, bridge, offset, side, &out)`: the last offset then
  that `bridge_map` puts at or before `offset` now - what a reader searches past a deleted run with.
- Bridges: `text::bridge_t { index, generation }`; `begin_bridge(&editor) -> bridge`,
  `bridge_held(editor, bridge)`, `bridge_map(editor, bridge, offset, side, &out)`, `bridge_map_range(editor, bridge,
  &begin, &end)`, `bridge_unmap(editor, bridge, offset, &out, &exact = nullptr)`, `end_bridge(&editor, bridge)`: an
  offset of the text as it was when the bridge was begun, mapped to now and back, kept at every command's end as the
  marks are - never running out - and exactly what `map_offset`, `map_range` and `unmap_offset` give through the same
  records. `editor_set_text` ends every bridge.
- A view saved and read back: `code_view_write(&record, document, view) -> bool` (false, said,
  when an attribute's room was refused: that one is left as it was) and
  `code_view_read(record, &document, &view) -> read` (all or nothing: false + `error()` naming the line and the view
  untouched; a held fold for one whose block cannot be told yet, judged when the provider publishes or the highlighter
  arrives). **Breaking:** `code_view_t::scroll_line`, `scroll_row`, `scroll_fraction` and `scroll_columns` are gone,
  behind two doors over `code_scroll_t { line, row, fraction, columns }`: `code_view_scroll(document, view) -> scroll`
  (the line from its mark, where every edit has moved it) and `scroll_code_view(&document, &view, scroll)` (placed at
  once for an attached view, else at its attach; a view of another document refused with `error()`). In the editing
  core `editor_set_carets` and `editor_set_selection` snap each end to the start of the grapheme cluster it is in, as
  the header already said `editor_set_selection` did; a caret inside a UTF-8 sequence, a combining mark's cluster or a
  `\r\n` is never placed.
- The code view's questions and a reveal: `code_offset_rectangle(builder, id, document, view, offset,
  &rectangle, key = 0) -> answered` (a caret's place at the offset, in the view element's own points from its top-left
  with scroll applied - what `anchor_point` beside the view's element takes; off-screen lines answer, a folded one and a
  text edited since the view was laid out do not) and `code_visible_lines(builder, id, view, &first, &last, key = 0) ->
  answered`, both as of the last solve in that window and false for a view not laid out there, creating nothing;
  `code_editor_event_t::text_hovered` (the byte under the pointer plus one, 0 off the text); `reveal_code_range(&document,
  &view, begin, end, code_reveal_t { nearest, centre, centre_if_outside })`, the carets left where they are, its range
  held as a mark the view owns until its next frame. **New** (B9): `code_range_rectangles(builder, id, document, view,
  begin, end, out, capacity, place = nullptr, key = 0) -> count` - a byte range's pieces, one per visual row, in the
  same space, the rows on screen alone, snprintf's count rule, 0 for a text edited since - and `code_range_place_t
  { above, below, hidden }`, what has no rectangle.
- The code view's commands through one door: `run_code_command(&view, command) -> queued` replaces
  `open_code_find(&view, replace)` (`find` / `replace`), `open_code_go_to_line` (`go_to_line`) and
  `trigger_code_completion` / `trigger_code_signature` / `show_code_hover` (`trigger_completion`, `trigger_signature`,
  `show_hover`): any command, queued in order on the view and run at its next frame through the chord's own gate and
  code; false + `error()` for `none` and past `ui::CODE_COMMAND_QUEUE` (new configuration, 16). `code_command_enabled(document,
  view, options, command)` and `code_command_checked(view, options, command)`, what a menu item shows, neither writing
  anything. `code_command_t::select_next_match` is gone (nothing ran it; `text::apply` with `add_caret_at_next_match` is
  the command). `reveal_code_section` and `reveal_code_range` are unchanged.
- The code editor's find, go-to and navigation: `code_command_t` gained `go_to_bracket` and
  `select_to_bracket`; `code_editor_options_t` gained `no_find` (no strip and none of its chords: the embedded field
  host), `no_bracket_match` and `no_word_highlight` (the word the caret is in, washed wherever else it appears -
  whole-word, case-sensitive, identifiers only, and only in the view that has the keyboard);
  `open_code_find(&view, replace = false)` and
  `open_code_go_to_line(&view)` are the chords' door for an app that offers them elsewhere (a Find item
  in a menu, a command palette) - they ask the view to open when it is next drawn, seeding the query the way the chord
  does; `push_code_navigation(&document, &view, offset)` / `code_navigate_back(&document, &view)` /
  `code_navigate_forward(&document, &view)` are the navigation stack, which is the **view's** and whose
  entries are anchors of the document, so a jump whose target was edited away is skipped. New
  configuration: `ui::FIND_BUDGET_BYTES`, `ui::MAXIMUM_FIND_MATCHES`, `ui::BRACKET_MATCH_LINES`,
  `ui::NAVIGATION_ENTRIES`, `ui::CODE_GUIDE_LOOK_AHEAD`, and for the word highlight
  `ui::WORD_HIGHLIGHT_MARGIN_LINES` / `ui::MAXIMUM_WORD_HIGHLIGHTS`. The match list is kept rather than rebuilt: the journal moves
  every match an edit did not touch and only the lines it wrote are searched again, and the first walk is spread over
  frames by the budget with the count shown as "27+" until it arrives.
- The language provider, in **`text`** because it is about a text and not about a view of one:
  `position_t { line, column }` (both 0-based, the column bytes), `range_t`, `severity_t`, `diagnostic_t`,
  `completion_kind_t`, `completion_t`, `hover_t`, `signature_t`, `location_t`, `semantic_token_t`, `fold_range_t`,
  (**new**, B8: `markup_t { plain, markdown }`, the provider's word for what its text is - `hover_t::format`, and
  `signature_t::documentation`, `parameter_documentation` (the active parameter's alone) and `documentation_format`),
  `analysis_request_t { document, version, text, edits, edit_count, allocator }`, `free_analysis_request(&request)`
  and `language_provider_t` - nine function pointers, **any of which may be null**, shaped like the language server
  protocol's requests with byte columns and no JSON. pyco base has no client: an app that has a server writes those
  nine and keeps the process and the socket. Two rules make it work. **Every answer names the version it was
  computed at**, and the editor maps it through the buffer's edit journal to the present rather than asking the
  provider to be current - which is what the journal is for. And **nothing blocks**: `analyse`
  takes a copy of the text it may hand to a worker, the editor debounces it and does not ask again until the version
  it sent has been published. **Changed**: `analyse` returns `bool` - `false` is a request the
  provider could not take, freed and said, which the editor marks nothing sent for and sends again at its next look
  (before, a provider that dropped a request left the editor waiting on it). **Breaking** for an app's provider: its
  `analyse` answers.
- For a language server client:
  - `text::offset_at_utf16` and `text::position_at_utf16(text, starts, ...)`: the column in UTF-16 code units. A
    codepoint past U+FFFF is two units; a byte that is not UTF-8 is one; a column inside a pair goes to its start; past
    the line it is clamped.
  - `ui::code_document_identity(document)`: the id its provider is handed, 0 with none.
- The completion item, grown (B7):
  - `text::completion_t` gained `filter` and `sort` (unset = the label), `has_edit` with `edit` (a
    `text::replacement_t { begin, end, text }` in bytes of the answer's version, replacing a range of its own), and
    `additional` / `additional_count` (edits elsewhere in the document, made with the item in one undo step).
  - It also gained `commit` (characters that accept the chosen row and are then typed), `resolve_key`, and
    `documentation` (carried, not shown yet). There is no snippet field: the text is plain.
  - `language_provider_t::resolve(user_data, document, resolve_key, &out, &version, scratch)`: the highlighted row's
    detail, documentation and additional edits asked late, a poll.
  - Bounds: `ui::COMPLETION_TEXT_BYTES` (4096), `COMPLETION_ADDITIONAL_EDITS` (16), `COMPLETION_DOCUMENTATION_BYTES`
    (16384), `COMPLETION_COMMIT_BYTES` (8). An item past one, or with edits overlapping or across a line, is left out
    and counted (`diagnostic_kind_t::invalid_completion`), never cut.
  - `code_editor_event_t::outcome`: an `edit_outcome_t { question, status }` - `code_question_t { none, completion }`,
    `edit_status_t { nothing, applied, conflicted, refused }`. An additional edit whose range was touched since its
    version drops the whole item: `conflicted`, nothing written, the list stays.
- The questions that answer with edits (B4):
  - `text::file_edit_t { path, range, text }`, `text::proposed_edits_t { edits, count, elsewhere, elsewhere_count }`,
    `text::action_kind_t { other, quick_fix, refactor, organize }`, and
    `text::code_action_t { title, kind, preferred, edits, key }`.
  - `language_provider_t` gains `format`, `rename_range`, `rename`, `code_actions` (a poll: its count in `*count`) and
    `run_action`.
  - `code_command_t` gains `format_document` (Shift+Alt+F), `format_selection`, `rename_symbol` (F2) and
    `code_actions` (Cmd+.), each offered where the provider has its entry and the view is not read-only.
  - `edit_outcome_t` gains `conflict`, `elsewhere` and `elsewhere_count`; `code_question_t` gains `format`, `rename` and
    `action`; `edit_status_t` gains `timed_out`.
  - Configuration: `ui::PROPOSED_EDITS` (10000), `CODE_ACTIONS` (64), `CODE_ACTION_TITLE_BYTES` (256),
    `RENAME_NAME_BYTES` (1024), `CODE_QUESTION_SECONDS` (5).
- A scroll written after the carets were placed stands: `scroll_code_view` takes the view's carets as seen, so they are
  not revealed over it. The last call wins: a placement after the scroll is revealed, and `reveal_code_range` asked
  after it is where the view goes. No signature changed.
- `item_options_t` gains `focus_keys` / `focus_key_count`: chords routed only to the item while it holds the keyboard
  itself, declared every frame. The components that declared their working keys only while focused - and so lost
  every chord pressed in the frame a `focus`, `auto_focus` or a layer's take landed - declare them here: the text
  fields and areas, the code view, dates, sliders, tree, tiles, table, grid, gradients, curves and the game slider.
  The inspector's item pane says the three counts.
- A language server's semantic tokens, decoded (`textDocument/semanticTokens`, `full` and `full/delta`), for a
  provider's semantic layer:
  - `text::semantic_legend(types, type_count, modifiers, modifier_count, utf16, &legend)`: the server's legend,
    resolved once. LSP's standard type names map to `token_kind_t`, and its standard modifiers to `TOKEN_MODIFIER_*`.
    A name pyco base does not know is `plain`, or no bit.
  - `text::semantic_decode(legend, text, starts, data, count, &spans) -> bool`: the packed quintuples, read against
    the text of the version the request was sent at, into `token_span_t`s that are valid by construction. They are
    sorted, apart and inside the text, never split a UTF-8 sequence, and their kind is never `plain`. A token that
    cannot be placed is dropped. A count that is not a multiple of five, or is past the cap, is refused whole.
  - `text::semantic_apply(previous, previous_count, edits, edit_count, &numbers) -> bool`: a delta's
    `text::semantic_edit_t { start, delete_count, data, count }` over the previous numbers. Edits out of order,
    overlapping or past the numbers are refused, and the provider asks `full`.
  - Configuration: `text::SEMANTIC_TOKENS_NUMBERS` (2^23 numbers) and `text::SEMANTIC_LEGEND_TYPES` (128).
- Regular expressions, in `pyco::text`:
  - `regex_compile(pattern, flags, allocator, &regex, &error) -> bool` and `regex_free`, with the flags
    `REGEX_IGNORE_CASE`, `REGEX_WHOLE_WORD`, `REGEX_DOT_ALL` and `REGEX_TEXT_ANCHORS`;
  - `regex_error_t { at, message }` says why a pattern was refused;
  - `regex_t` says its `program_size`, `group_count`, `reported_groups` and `compile_visits`.
  - `regex_scratch_make` / `regex_scratch_free`, a `regex_scratch_t` per thread, its `steps` the last search's work.
  - `regex_find(regex, &scratch, text, from, options, &match)` and `buffer_regex_find(buffer, regex, &scratch, from,
    options, &match)`. Each answers a `regex_match_t { begin, end, group_begin[], group_end[] }`, with `REGEX_NONE` for
    a group that took no part.
  - `regex_group_named(regex, name)`.
  - `regex_expand(regex, replacement, subject, match, &out, &error)`.
  - Configuration: `text::REGEX_PATTERN_BYTES` (4096), `REGEX_PROGRAM_INSTRUCTIONS` (10 000),
    `REGEX_REPEAT_MAXIMUM` (1000), `REGEX_NESTING` (100), `REGEX_CAPTURES` (32), `REGEX_COMPILE_VISITS` (2^22),
    `REGEX_MATCH_BYTES` (1 MB), `REGEX_REPLACEMENT_BYTES` (64 KB) and `REGEX_PREFIX_BYTES` (16).
- **The find strip's question off the frame** (for the Changes page's folded files): `ui::code_find_question_t`,
  `code_find_question(find, allocator, &question)` (false for an empty query or a refused pattern, `question.reason`
  the strip's words), `code_find_in(question, &scratch, text, from, to, matches, capacity, &next)` (the matches beginning
  in the window, as `text::match_span_t`, by the walk's rules; `next` where the next call goes on) and
  `code_find_question_free`. Any thread, no ui context.
- **The find strip's toggles and places** (for the Changes page's folded files). **Layout change:**
  - `code_editor_options_t` gains `find_toggles`, `find_toggle_count` (at most `CODE_FIND_APP_TOGGLES`, 2),
    `find_places`, `find_place_count`, `find_places_key`, `find_places_complete` and `find_places_notice`.
  - `code_editor_event_t` gains `find_toggled` (a bit per app toggle), `find_place` (index + 1) and
    `find_place_forward`.
  - New: `code_find_place_t { offset, count }` and `code_find_key(find)`.
  - `FIELD_TOGGLES` is 6 (was 4).
- The find strip's regular expressions:
  - **Layout change:** `code_find_t` gains `regex`, persisted with the view. A view record written before the field
    reads it as off.
  - `code_command_t` gains `toggle_find_regex`: Option+Command+R on macOS, Alt+R elsewhere.
  - `text::find_options_t` gains `starts_before`, a bound on where a match may begin. It is honored by `find`,
    `buffer_find`, `regex_find` and `buffer_regex_find`.
  - `text::regex_t` gains `crosses_lines`.
  - **A search in steps**, for a walk that spends a frame's allowance and no more: `text::regex_search_begin(regex,
    &scratch, from, options)`, then `regex_search_step` or `buffer_regex_search_step(..., allowance, &match)`. Each step
    answers `regex_search_state_t::found`, `none` or `paused`. A paused search keeps its threads in the scratch and
    goes on from there. `regex_scratch_t::settled` says how far it has settled. `regex_find` is a begin and one step.
  - Configuration: `ui::FIND_BUDGET_STEPS` (32 M) and `ui::REPLACE_ALL_BYTES` (64 MB).
- A line's wash across the gutter and a pinned head that pins nothing (for a page of changes). **Layout change**: both
  structs grew, last; zero is as before.
  - `code_line_wash_t` gains `gutter`: the line's gutter cell washed too, one bar from the view's left edge through the
    text, under every lane's `draw`, the number, the chevron and the marks; as tall as the line's text rows.
  - `code_pinned_t` gains `quiet`, parallel to `heads` (null, every head pins): a quiet head above the top shows no
    band and asks nothing of `declare`, yet still pushes and ends the band before it. What the band covers for a
    reveal stays `height`.
- An app's fold heads in the code view's own folds column (for a page of changes):
  - `code_editor_options_t` gains `fold_heads` / `fold_head_count`, each a `code_fold_head_t { line, folded }`:
    a chevron the app owns, drawn as a document fold's is.
  - A press is reported as a lane's is, under the new `CODE_FOLDS_LANE`. The view folds nothing for one, and on a
    line that is also a document fold's head, the app's wins.
  - `code_pinned_t` gains the view's private `_fold_x` / `_fold_width`, read by the new
    `code_pinned_fold_column(pinned, &x, &width)` from inside a band's `declare`.
  - **Layout change** for an app that reads `code_editor_options_t` or `code_pinned_t` by position: both grew.
- The editor's side of it: `set_code_provider(&document, provider) -> bool` / `code_provider(document)`;
  `code_document_diagnostics(document, &list)` (the published list in the text's *current* line and column, for a
  problems panel) / `code_line_diagnostic(document, line, &out)` (the worst one on a line, which is what the gutter
  draws); `analyse_code(&document, now, delay)` - the debounce and the acknowledgement without an editor, which is
  what a headless caller and the tests drive; `code_command_t::next_diagnostic` / `previous_diagnostic` (F8,
  Shift+F8); `code_editor_options_t` gained `no_diagnostics` and `analysis_delay`. New configuration:
  `ui::ANALYSIS_DELAY`, `ui::MAXIMUM_DIAGNOSTICS`, `ui::MAXIMUM_SEMANTIC_TOKENS`,
  `ui::MAXIMUM_PROVIDER_FOLD_RANGES`. The two built-in providers are `document::editor_provider(&provider, schema)`
  (in libpyco-base: the format's parse errors, `document::validate`'s problems, one fold range per record -
  synchronous) and `shaders::editor_provider(&provider, target, jobs = {})` (in libpyco-shaders: the compiler's
  diagnostics with each point widened to the word it sits in, and the source's brace fold ranges - on a worker when
  it is given one, the result handed back under its own lock and published at the next query). Both are one value the caller keeps, released with
  `free_editor_provider`.
- Completion, hover, definition and signature help (half B): `text::unmap_offset(records, count,
  offset, &exact)` - the edit journal read **backwards**, which is what a live question about an older analysis
  needs, with `exact` saying whether the byte existed before those records at all; `language_t::words_from_document`;
  `code_command_t::show_hover` and the bindings for the four (Control+Space, F12, Command+Shift+Space, F1);
  `code_editor_options_t` gained `no_completion` and `no_hover`; `code_editor_event_t` gained a definition in another
  file's place (`jump.location`, the path in the frame's arena, the caret not moved);
  `trigger_code_completion(&view)` / `trigger_code_signature(&view)` / `show_code_hover(&view)`, the same door
  `open_code_find` is - an
  app's "Complete", "Parameter Info" and "Show Hover" menu items, and the only way a headless run opens any of them.
  New configuration: `ui::COMPLETION_VISIBLE_ROWS`, `COMPLETION_WORD_LINES`, `MAXIMUM_COMPLETIONS`, `HOVER_DELAY`.
  Both built-in providers gained `hover` and `completions` - the `.pdoc` one from the schema, the `.psl` one from the
  compiler's reflection and its own word tables. **What half B settled**: a live answer is placed by mapping the
  place *back* into the version the provider answered for, and whether an exact preimage is required is the question
  being asked - hover and definition need one, completion and signature help do not.
- The code field: `code_field_options_t { language, provider, rows, maximum_rows, width, wrap, read_only,
  invalid, disabled, no_line_numbers, no_find, maximum_length, key, source }` and
  `code_field(builder, label, text, capacity, options = {})` - the editor's second host, the same view inside the frame a
  text area uses, over a `char *` the caller owns. Its event is `field_event_t`, the text area's contract exactly.
  `code_editor_options_t` gained `no_tab_indent`; new configuration: `ui::CODE_FIELD_ROWS`, `CODE_FIELD_MAXIMUM_ROWS`.
  There is no accessor for the field's document on purpose - the store hands each writer a copy of an entry, so one
  would be either a second writer or a frame-old view of the buffer.
- What the property grid settled: **a gesture offered by one element and taken by another needs the two ends to find
  each other, and the element they share is the row's value cell.** The grid marks the cell it opens; a control
  declared directly inside a marked cell answers with the id of the element a scrub lands on; the row reads that
  answer on the next frame and re-keys its label's drag onto it. One frame late like every other item option, and
  stable because the id is - until the answer is in, the label is not a drag source at all, so the press before it is
  an ordinary press rather than a swallowed drag. Both halves are the component layer's own
  (`components/internal.h`), which is what keeps `drag_target` a plain id in the core.
- What the two of them together settled: the **cursor and the anchor are different positions**.
  `active` is the cursor - the row the arrows move from and the row that wears the ring, and it
  follows a shift-click as it does everywhere; `anchor` is where the current range began, moved by
  a plain press or arrow and not by a shift one. `tree_t` had been conflating them, so a second
  shift-arrow rebuilt the same two-row range instead of extending it. 0 means none, and the cursor
  stands in - so a shift-press after a reveal ranges from where the person can see the ring.
- What the tree added: `focus_reason_t { keyboard, pointer }` on `focus(builder, id, reason)` - the core sees an id
  and not the gesture, so the caller says whether the ring shows. Every component before this one aimed its requests
  at an element that suppressed the ring anyway (a field's value, a segment run, a scrub), so a request that always
  read as the keyboard was invisible; a tree row is the first element where it is not.
- What the text area added: `scroll_offset_t { x, y }` (points, float64 for a virtual container's reach) with
  `scroll_offset(builder, id)` and `set_scroll_offset(builder, id, offset)` - a scroll container's own position, read
  during declaration as this frame's (input resolved at begin) and written into this frame's solve, which is how a
  component reveals a caret, a row or a cell in the frame it decided to rather than one later. The **solve corrects
  it**: an offset the content cannot hold is clamped and the clamped value written back, so the position read is one
  the container actually has - a list whose rows were filtered away, or a view that has just started wrapping, comes
  back into range on the frame it happens rather than answering a place that is gone for the rest of the session. A
  value already in range is never rewritten, so nothing drifts; `element_result_t` gained
  `viewport` (a scroll container's content box, what `content_extent` is scrolled inside); `scrollbar_width(builder)`,
  because the tracks are drawn *over* the far edges of the content and a component drawing its own content there has to
  keep clear of what a thumb covers; and `begin_item` now honours `box_t::scrollbars` exactly as `begin_box` does, so an
  interactive scroll container gets its tracks.
- The focus ring is drawn for keyboard focus **and** for a scope that forces `focused`, which is what a gallery or a
  golden image needs. Every preset ships `focus_ring_width = 2`; a click never raises a ring, so it costs a mouse
  user nothing.

### charts

`ui::scale_t` and its inverse, `ui::series_t` over the app's own arrays, `begin_chart` /
`end_chart` with thirteen marks and `begin_chart3` / `end_chart3` with five more, plus
`ui::add_convex` and `ui::add_mesh` - the public door onto the quad record the stroker has always
emitted, which is what a projected face and a pie slice are made of. Full reference in
`docs/charts.md`; what a caller needs to know in one line each:

- **Every call takes the chart**, as every property-grid call takes the grid.
- **A mark records; `end_chart` draws**, so `chart_t::plot` and its scales are valid inside a
  `chart_custom` callback and after `end_chart`, not between the two.
- **A scale is a pair**: `scale_project` and `scale_invert`. A time domain is int64 nanoseconds.
- **The tick ladder steps the calendar** above a second, through `date_time_t`'s own arithmetic.
- **pyco base owns no copy of the data**: a channel is a pointer, a stride and a type.
- **`theme_t::chart`** carries a twelve-color palette and two ramps; eight is the limit for
  color alone, past which a mark or a dash is what tells two series apart.
- **The numbers are the library's**: `crosshair`, the opt-in `readout`, and `tooltip` at the pick.
  A label puts a mark in the list among others; a chart where nothing is named still answers with
  the picked mark's bare number, and a scatter's channels say their own numbers under the names
  `scatter_options_t::size_label` / `color_label`.
- 3D is projected on the **CPU** and works in the `nographics` build.

The names, by stage:

- Scales and ticks: `scale_valid(scale)` (a usable domain and a usable range); `scale_ticks` fills `tick_t { value,
  nanoseconds, band, position, major, label }` (`position` projected, `major` labelled, `label` in the scratch the
  call was handed) under `tick_options_t { target, minimum_spacing, minor_per_major, format, include_ends, si, names }`
  - `format` a time axis's `date_time` pattern, `names` its labels' (`{}` English); `scale_label_decimals(step)` (the
  places a step wants, so every label on an axis is one width) and `scale_format_value(buffer, size, value, decimals,
  si = false)` (one value as that axis writes it, locale-proof).
- The data seam: `chart_sample_t { x, y, low, high, open, size, color, nanoseconds }` is what `series_t::sample` fills,
  whole - an unset channel stays `{}`.
- The frame: `chart_options_t::pick` is a `chart_pick_t { automatic, none, nearest_x, nearest }` (`automatic` is
  `nearest_x` for a line or an area and `nearest` - in pixels - for everything else); `interactions` a mask of
  `CHART_PAN`, `CHART_ZOOM`, `CHART_BOX_ZOOM` (a drag with a modifier), `CHART_BRUSH_X` / `CHART_BRUSH_XY` (a drag selects
  a span on x, or a rectangle), `CHART_AXIS_ZOOM` (a drag on an axis gutter), `CHART_RESET` (a double click returns to
  the fitted domain) and `CHART_WHEEL_ZOOM`, `CHART_INTERACTIVE` being pan, zoom, box zoom, axis zoom and reset;
  `tooltip` a `chart_tooltip_t { automatic, none, point, shared }`; `probe` a `chart_probe_t { set, x, nanoseconds }`.
  `chart_t::picked` is a `chart_point_t { valid, series, index, x, y, nanoseconds, position }` (`position` in the
  element's points) and `chart_t::event` a `chart_event_t { domain_changed, brushed, brush_ended, brush_minimum,
  brush_maximum, brush_time_minimum, brush_time_maximum, series_toggled, toggled_series, clicked, context_menu }`;
  `chart_reset_view(&chart)` goes back to the fitted domain, as a double click does.
- An app's own mark: `chart_custom` and `chart3_custom(builder, chart, draw, user_data, options)` take
  `custom_options_t { label, color, has_extent, x_minimum, x_maximum, y_minimum, y_maximum }` - unset, the mark adds
  nothing to a fitted domain. `chart_sequential(context, t)` (`t` 0..1) and `chart_diverging(context, t)` (-1..1) are a
  value through the theme's ramps.
- The marks' options, each with a `series_style_t style`: `line_options_t { width, step, smooth, dashed, markers, shape,
  marker_size, connect_gaps }`, `area_options_t { width, step, smooth, connect_gaps, fill_opacity, stacked, normalized,
  range }`, `histogram_options_t { bins, bin_width, minimum, maximum, cumulative, density }`, `candlestick_options_t {
  up, down, bars, width, hollow_up }`, `box_options_t { width, whisker_factor, no_outliers, notched, outlier_shape }`,
  `heatmap_options_t { columns, rows, diverging, minimum, maximum, gap, colorbar, values }`, `gantt_options_t { height,
  corner_radius, color_channel }`, `error_bars_options_t { width, thickness, horizontal, relative }` and
  `reference_options_t { text, horizontal, value, band, to, time_value, time_to, dashed, solid, width }`;
  `marker_shape_t { circle, square, diamond, triangle, cross, plus, ring }` and `step_mode_t { none, before, after,
  middle }`. `sparkline_options_t { color, width, area, markers, baseline, minimum, maximum, box }` has no style: a
  sparkline is not a chart.
- In space: `chart3_options_t { title, x, y, z, camera, box, grid_walls, axis_labels, no_shading, interactions, legend,
  style, box_options }` with `CHART3_ORBIT`, `CHART3_ZOOM` and `CHART3_WHEEL_ZOOM` (`CHART3_INTERACTIVE` the first two);
  `chart3_t { x, y, z, plot, camera, picked, event, hidden_series, camera_set }`, the caller's as `chart_t` is; and the
  marks' options - `surface3_options_t { columns, rows, wireframe, no_fill, color_channel, diverging }`,
  `scatter3_options_t { shape, size, size_channel, color_channel, diverging, minimum_size, maximum_size }`,
  `bar3_options_t { columns, rows, width, color_channel, diverging }`, `line3_options_t { width, markers }` and
  `mesh3_options_t { z_channel, wireframe, no_fill }`, each with a `style`.

### data grid

The spreadsheet-grade grid, and a **new component** rather than an option on `table_view`: that one
takes an array of row ids and this one takes a *count*, and everything else follows from it. Both
axes are virtualised, so the per-frame cost is a function of the viewport and never of the data.

- `grid_axis_t` - one axis: a count, a default size, and a sparse map of the entries an app has
  **resized or hidden**. The prefix sum is a Fenwick tree over the *overrides*, so a lookup is
  `O(log k)` in the number of exceptions and not in the row count: a billion rows with two thousand
  resized columns costs what ten thousand rows with two thousand costs. Positions are `float64_t`,
  because a `float32_t` stops representing consecutive integers at 2^24 and a sheet is bigger than
  that. `grid_axis_size / set_size / set_range_size / reset / reset_all / show(begin, end, shown) / visible / position /
  at / range / extent / next_visible`, and `free_grid_axis` (back to `{}`). `grid_axis_t { allocator, count,
  default_size, minimum_size, overrides }`, the overrides a sorted list of `grid_axis_override_t { index, size, hidden }`
  - what an app persists; `grid_axis_kind_t { rows, columns }` is the axis a `header` callback is asked about.
  `set_size`, `set_range_size` and `show` answer bool: false, said and the axis as it was, when the room
  for the overrides they add is refused. A refused prefix tree is no error: its positions are summed from the overrides
  for that query, said.
- `grid_range_t { row_begin, row_end, column_begin, column_end }` with `GRID_ALL` as an **open
  end**, which is what lets "column C" be one range rather than a million cells. A selection is a
  list of ranges and never a set of cells, and there is deliberately **no cell iterator**: an app
  that wants to walk a selection walks its ranges, which is the only form that stays cheap when the
  range is a whole column. `grid_selected / select / add_range / extend / select_all /
  deselect_all / set_active / selection_bounds / selection_is_rows / selection_is_columns`.
- `grid_t { allocator, rows, columns, selection, active_row, active_column, anchor_row, anchor_column,
  frozen_leading_rows, frozen_trailing_rows, frozen_leading_columns, frozen_trailing_columns, split_row, split_column,
  zoom }` - the axes, the ranges, the caret, the bands and the zoom, and exactly what an app persists; `clear_grid(&grid)`
  frees its lists, back to `{}`. `grid_window_t { row_begin, row_end, column_begin, column_end }` (end exclusive) is what
  a viewport covers: handed to `prepare` and `merges`, and answered by `grid_visible_range(builder, &grid)`.
- Bands and panes. An axis is divided into **bands** - a contiguous run of entries with one scroll
  behaviour - and the panes are the outer product of the two axes' band lists:
  `[header][frozen leading][scrolling][scrolling split][frozen trailing]`, at most four per axis and
  sixteen panes. A header strip is a fixed band that scrolls with the *other* axis, which is the
  same sentence as "a frozen row", so the header is not a special case anywhere and neither is the
  corner. A freeze and a split are **mutually exclusive** on one axis (Excel refuses the
  combination too, and it is reported rather than resolved silently), and a split is a **divider in
  points** and not an entry index - both scrolling bands carry the whole scrollable range with an
  offset each, which is the whole point of a split and is exactly what an index could not say.
- `grid_command_t` and `grid_keymap_t` - every move, extension and selection as a command an app may
  invoke from a menu item, which is what makes the keymap replaceable rather than load-bearing.
  `grid_apply(grid, command, navigation)` is the one door, `grid_navigation_t { page_rows, page_columns, edge,
  user_data }` what a move needs that the grid does not hold (`edge` where the data ends, for ctrl + arrow; null the
  axis's end). A keymap is a flat table of `grid_binding_t { key, modifiers, command }`; `grid_default_keymap()` is the
  platform's - Command on macOS, Control elsewhere - and what a null `grid_options_t::keymap` takes. The enum's
  **order is load-bearing**:
  everything above `begin_edit` moves the caret or the ranges, and the view declares a chord only
  for a command it will act on - a declared chord is a consumed one.
- `grid_view(builder, &grid, options)` - the component. `grid_options_t` carries the data doors
  (`cell`, `prepare`, `header`, `merges`, `edge`), the look (`styles`, `icons`, `gridlines`,
  `striped`, the header extents, `read_only`) and the editing doors below. `grid_cell_t` is
  **already formatted by the app** and carries a `string_t` rather than a terminated pointer,
  because a grid that took one would call `strlen` fifteen hundred times a frame; `pending` says
  the backing store has not answered yet and is drawn as a placeholder, never as empty and never as
  stale.
- The look: `styles` is a table of `grid_style_t { fill, text, face, font_size, horizontal, vertical, indent, rotation,
  wrap, shrink_to_fit, no_spill, left, right, top, bottom }`, copied each frame, index 0 the theme's default -
  `grid_align_t { leading, center, trailing, justify }` (`justify` horizontal only), each border a `grid_border_t { width,
  style, color }` of `grid_border_style_t { none, solid, dashed, dotted, double_line }`.
- The doors' types: a cell's or a header's `declare` is handed a `grid_cell_context_t { row, column, area, selected,
  active }` - in a header one of the two is `GRID_ALL`; `header` fills a `grid_header_t { label, style, icon, draw,
  declare, user_data }` (an unset label is the column's `grid_column_label`, the row's 1-based number); `merges` writes
  `grid_merge_t { row, column, row_span, column_span }`, an anchor and its reach; `overlay` is handed a
  `grid_projection_t { offset_x, offset_y, zoom, plot }`, content points to the viewport's. `grid_column_label(column,
  buffer, size)` is the A1 name - base 26 with no zero, so Z is followed by AA - public because an app's formula parser
  needs exactly it.
- `grid_hit(builder, &grid, point)` - pure arithmetic over the pane list and the axis maps, so
  there is no element per cell and no cost that grows with the viewport. The point is in the
  **shell's own points**, so a caller starting from `item_t::pointer` divides by `ui::scale` first. It answers
  `grid_hit_t { part, pane, row, column, local, past_end }` - `grid_part_t { outside, cell, column_header, row_header,
  corner, column_border, row_border, fill_handle, selection_edge }`, a merge's anchor for a cell in one, `local` the
  point inside the cell, `past_end` beyond the last entry.
- `grid_autofit_column(context, &grid, column, first_row, last_row, maximum, options)` - the widest of those rows
  through the drawing's own pull, plus the padding, clamped to the axis's minimum and `maximum` (0 none), written as
  the override; the rows are a parameter so a menu item outside a frame can call it.
- `grid_event_t` - what the frame did, and **every event carries a flag rather than a sentinel**,
  which is where this differs from the table and the tree: the payload is an *index*, and row 0 is
  real. The grid owns selection, geometry and the caret because nobody else can answer those, and
  **reports** anything whose meaning is the data's - a fill, a move, a resize, a paste, an autofit -
  shipping the obvious answer as a function the app may call, replace or ignore. That is what keeps
  the component usable by a consumer whose cells are immutable log lines, and what makes an Excel
  alternative able to disagree with Excel.

**The edit session.** The session is the grid's and the editor may be the app's. Which
cell is being edited, how the edit began, what ends it and where the caret goes next are questions
about a grid; what a cell is *typed into* is not.

- `grid_editing / grid_begin_edit / grid_end_edit`. Both writers are **requests answered by the
  next `grid_view`**, the shape `grid_reveal` has and for the same reason: an app opens an edit from
  a menu item, which is outside a frame.
- Four ways in, a `grid_edit_start_t { in_place, replace, pointer }`: F2 (`in_place`, caret at the end), typing a
  printable character (`replace` - that
  character *is* the new value), a double click (`pointer`, caret where the click landed), and
  `grid_begin_edit`. **The arrows belong to whoever the edit was begun by**: a `replace` edit is the
  mode a person is in when entering a value, so an arrow commits and moves exactly as Enter does;
  an edit begun any other way is a person editing text, and the arrows move the caret. That is
  Excel's rule and one flag on the session.
- Ends: Enter / Shift+Enter (down / up), Tab / Shift+Tab (right / left) - both walking **inside the
  selection** when there is a range, which is what makes filling a selected block by typing work -
  a press on another cell, losing the keyboard, and Escape. **An edit that ends hands the keyboard
  back to the shell**, except when it was *deactivated*: the press that took the keyboard is what
  says where it went. `read_only` refuses all four ways in and is not `disabled` - the grid stays
  focusable, selectable and copyable, which is the point of read-only.
- `grid_options_t::edit_text` - **the display text and the edit text are not the same string.** The
  pull hands over `"$1,234.00"` and the editor opens on `"1234"`. Absent, the display text is used,
  which is right for a grid of plain strings and wrong for every grid that formats anything.
- `grid_options_t::cell_editor` + `grid_edit_context_t` / `grid_edit_result_t` - whatever the
  callback declares *is* the editor, handed the grid's own buffer to edit in place. An app's editor
  reports its own end, because the grid cannot reach inside an editor it did not declare: a chord
  the editor consumes never routes out, and a `code_field` consumes Enter by being multi-line. Alt+
  Enter inserts a newline in the library's editor - a cell holds several lines, and the editor is
  multi-line with its Enter taken away rather than single-line with a newline smuggled in. An editor's end says where
  the caret goes in `grid_edit_result_t::how`, a `grid_commit_t { enter, shift_enter, tab, shift_tab, pointer,
  focus_lost, cancel }`.
- Copy, cut, paste and clear are **events** (`copy_requested` and friends with `clipboard_range`),
  with the policy shipped as functions: `grid_range_to_text(grid, options, range, values, allocator)` and
  the `grid_text_cursor_t` pair `grid_text_begin` / `grid_text_next` the other way. `values` takes
  the edit text, which is what a spreadsheet copies and what round-trips through a paste. **HTML is
  not offered here, and that is the boundary**: a worthwhile HTML flavour carries number formats,
  borders and fills, which live in the app's model - the app writes it and puts it on the clipboard
  *beside* the plain one in one copy, which is what `application::set_clipboard_data` takes an array
  of flavours for. Clear is an event and never an action: what "clear" means is a menu in the app.

### motion

`ui::animate` and `ui::spring` over one store-backed scalar, `easing_t`, `revealed()`,
`interpolate_paint` / `interpolate_style`, `delta`, `first_frame` and `set_motion_scale`. Full
reference in the Motion section of `docs/ui.md`; the seven things a caller needs:

- **A number that remembers where it was**, kept under an id and clocked off `time(builder)`.
  No animation system, no timeline, no handles, nothing to start or kill.
- **The entry is dropped as soon as nothing asks about it**: an animation nobody reads is not
  running, so an id never asked about again costs nothing without being released.
- **`animate` eases and re-times from where it is; `spring` keeps velocity** across a re-target,
  which is what overshoot and weight are made of. Both answer `animation_t { value, settled }`;
  `spring(builder, id, target, spring_t { stiffness, damping })`, `{}` the theme's `motion_spring`.
- **`settled` is what lets a caller stop declaring something**, which is how an exit animation
  works at all in an immediate-mode tree, and what makes a sequence `if (first.settled)`.
- **The first call for an id is its target**, settled: an element appearing is where it belongs.
  `first_frame(builder, id)` asks for an entrance instead.
- **`revealed(fraction)`** is the one size the solve eases: `fit`, then a fraction of it, clipped,
  with the children at their natural size. A height only - a width would reflow.
- **`set_motion_scale(context, 0)` is exactly the code with no motion in it**, not a fast
  animation: no entry, settled in the frame it is asked. Reduce-motion, and what keeps a golden
  image from reading the clock. On the context, not the theme, so a theme change cannot undo it. A
  change asks its own frame of every member of the group; the same scale asks none.
  `motion_scale(builder)` is the scale as a builder has it - the frame's own builder the
  context's as it stands, a part the copy it took where it was begun - the door a component that
  animates by a clock of its own reads it through: the game family's pulse is drawn at rest and an
  animated sprite stands still under a scale of 0.

Safe from a subtree built on a jobs worker: the values live in tables of their own behind a lock,
because `animate` writes while it answers, and a builder steps them by the delta it was begun
under - a part begun between two frames by the last frame's.

### when a context next needs a frame

`ui::request_frame(builder, seconds = 0, source = here())`, `ui::request_group_frame(builder, source =
here())` (every member of the builder's share group asked for a frame) and
`ui::next_frame(context) -> float32_t` (0 until a context's first frame has ended: a context owes its first, and
one made while an application is up has asked the loop for it). Full reference in `docs/ui.md`, "When a context next needs a frame"; what a caller
needs:

- **A context says when it next needs a frame with no input**, at `end`, and one made while an
  application is up has handed that over already (`application::request_frame`): a tool at
  `application::pacing_t::on_demand` and a ui work together with nothing written. Not for a
  window nobody can see; a context made with no application keeps its answer.
- **The settle**: a frame asks for the next where its resolve did something, where what landed at
  its `end` changed something (the focus, a layer, the state store) or where the solved tree and
  its items are not the frame before's - until what the next frame would read stops changing, and
  no count of frames. Never where it only painted differently.
- **The clocks**: `animate`, `spring`, a control's state, an element easing into its place, a layer
  coming or going, an eased scroll, a held press's repeat and a pad's held direction, a drag at a
  container's edge, the dwell through `drag_sprung`, a pad's stick crossing its threshold.
- **`request_frame`** is the door for what the library cannot know - a `sinf` pulse, a clock's
  read-out, a spinner: a frame no later than `seconds` from this one, asked from the frame that
  draws it for as long as it wants drawing. It stands until that frame; the nearest wins; a time
  past is the next frame and a time of no end asks nothing; any thread a builder may be used on,
  a part's request being its frame's once spliced.
- **`next_frame`**: seconds until the context needs a frame, 0 the next, infinity none; final at
  `end`. For a host with a loop of its own, and for a context an app leaves out of a frame.
- **The components ask**, each for the frame its answer changes in and only
  where it is drawn: a caret's next flip (and no caret where the window has not the focus -
  `window_focused(builder, &since)`), a tooltip's delay, the game family's pulse and an animated
  sprite's next step, a calendar's next local midnight where the clock's today is drawn, the code
  view's debounce, lexer and find walk, the grid's auto-scroll while it travels, and the frame
  after a `drag_sprung` that answers yes.
- **`request_frame_at(builder, time)`**: a frame at a time of the frame clock, kept as handed - the
  door for a change that is a time. A clock keeps its change as a float64 time, judges by
  comparing the frame's time with that very value and asks for it here, so the frame at it is the
  first to show the change and none before it does. Every clock of the library's that changes at a
  time asks so (the caret's boundaries, a sprite's steps, a tooltip's and a hover's `since +
  delay`, the debounce's `due`, a held press's and a pad's repeat, the dwell behind `drag_sprung`
  by the new `item_t::drag_hover_since`). **`request_frame(seconds)` is never late** - this frame's
  time plus the seconds, rounded toward it - and is for "in about so long"; the calendar's
  midnight, read off the civil clock, asks so. **What turns the record into a wait rounds up**:
  `next_frame`'s float32 and the ticks the loop waits.
- **`state_lifetime_t::frame`**: a frame's word to the frame after - kept through it, never a term
  of the settle, needing no element under its id. What a list keeps of a frame lives there, and a
  cache behind a pointer its entry owns. A tool built from the component library comes to rest
  under `on_demand`; `design_system --rest` walks every entry to check it.
- The inspector's Timing pane says why a frame came (the terms, the nearest asker, its line), and
  while it is shown a frame something else asked for is followed by one more.

### the motion the core owns

Five things an app cannot reach, because the core owns them. All of them are exactly the code that
was there before when `set_motion_scale(context, 0)`.

- **A clock that begins in a frame begins at nothing**: a frame's delta is the
  time that passed before it and is added only to what was already running when the frame began -
  an `animate` or a `spring` at rest given a target, a control's ramp out of a state it had arrived
  at, a placement leaving a settled place, a notch on a container that was not easing, a layer the
  resolve dismisses, the edge scroll's wait and the frame it arms in. One in flight and retargeted
  goes on taking it. And a value takes the frame's delta once: a second call for an id in one
  frame is answered and steps nothing.
- **`animated_state(builder, id, state, duration = {})`** answers a weight per `control_state_t` - a `state_blend_t {
  weight[CONTROL_STATE_COUNT], state, settled }`, the weights indexed by `(uint32_t)control_state_t - 1` and summing to 1,
  `CONTROL_STATE_COUNT` 5 (normal, hovered, active, focused, disabled), `settled` when one state carries all of it - and
  `blend_color` / `blend_paint` / `blend_style` apply them - so every control ramps between its
  states and what a control *looks* like stays the component's. A weight per state, never "the state
  we came from": a pointer that enters, presses and leaves walks four states in a handful of frames.
  `disabled` never ramps, in or out.
- **Layer entrance and exit.** A dismissed layer is drawn on its way out and is otherwise nobody's:
  `is_open` is false, it takes no press, blocks nothing, is innermost to nobody and its keyboard has
  gone back. `begin_popup` is therefore a *different question* from `is_popup_open`.
- **`scroll_to(builder, id, offset, duration)`**, cancelled outright by any input on the container,
  and `box_t::smooth_wheel` for a notched wheel.
- **`text_options_t::reveal`**, a fraction of a string's graphemes drawn out of a layout that is
  always the whole string's - so nothing reflows as text arrives.
- **`box_t::motion`**, the solve easing an element's origin from where it was, with the pointer
  hitting where it is drawn and a scrolled container moving nothing: a `motion_t { enabled, duration, easing }`, `{}`
  none, an unset duration `theme_t::motion_normal` and `{}` easing the theme's.

### paints, rotated

`rotation_t { none, quarter, half, three_quarters }` (clockwise) and `paint_t::rotation`: an image
**source** turned before it is sampled. Not a transform on the box - the drawn rectangle keeps its
axes, so a nine-slice still stretches whole cells and the drawing is still on the pixel grid - and
the cells are mapped through the turn, so under a quarter turn the drawn left and right corners are
the source's top and bottom insets. `shapes::blit_options_t::rotation` is the same permutation for a
direct blit. It exists because **a nine-slice can only stretch an edge that is uniform along the
stretched axis**, which art drawn as a vertical capsule is not when it is used sideways. The same enum
is also the turn of an outline before it is rasterised - an icon's (`icon_options_t::turn`) and a
diagram node's - where the drawn box turns with it.

### paints, sampled, and the checkerboard

```cpp
enum class image_sampling_t : uint32_t { automatic = 0, linear, nearest };  // paint_t::sampling
paint_t checkerboard_paint(context_t context, float32_t square);           // one record over any rectangle
// pyco_base_config.h
CHECKERBOARD_LIGHT, CHECKERBOARD_DARK // the greys, defined once
```

- **`paint_t::sampling`** says how an image paint is read. `automatic` is the rule it always was:
  nearest for a sliced or tiled paint at a whole pixel scale, which is pixel art, and linear for
  everything else. `nearest` asks for the texel under each pixel's centre and brings the pixel-art
  edge snap with it - the paint's rectangle is put on whole device pixels, edge by edge - and
  `linear` forbids both. It is a property of the use, like the rotation and the fits: a set value
  wins the merge, it survives a sheet registered again, and a style file says it as
  `fill_sampling: linear | nearest`, with `automatic` written as nothing.
- **`checkerboard_paint`** is the checkerboard a translucent color is read against: a 2 x 2 texture
  the context owns - made at `create` beside the gpu backend's own, a surface on software - tiled
  nearest at `square` points a cell from the painted rectangle's corner, where the cell is dark. One
  record whatever the rectangle, which is what a canvas under a whole viewport needs, and the one the
  color picker, a field's swatch and a gradient's ramp and stops are drawn with. The square is the
  paint's `texel_points`, drawn exactly at the scale the emission draws at, so one paint is right in
  any zoom and across a change of scale. Nearest means its edges are snapped onto the grid; under a shape that is not on it, clip it to the
  shape, as the components do.

### game

`namespace pyco::ui::game` - a second component family written on the **public** core exactly as
an app would write it, for a game's screens: skinned from named styles, falling through to a flat
default built from the tool tokens, and driven by a pad as naturally as by a pointer. Full
reference in the Game controls section of `docs/ui.md`, including the fixed table of style names a
skin fills. Nothing in the core knows the family exists.

- `event_t { pressed, released, clicked, changed, chosen, cancelled, focus_gained, focus_lost }` -
  what **every** control returns, in place of a bool; `clicked` is the control being *activated*
  (a click, Enter or Space, or south on a pad). `constexpr uint32_t NO_ROW`.
- `begin_panel(builder, panel_options_t)` / `end_panel(builder)` - a sliced frame with a layout,
  and `position` / `offset` for the one placed against the screen rather than in a flow, which is
  what a HUD's corners are.
- `button(builder, label, button_options_t) -> event_t`; `button_options_t::pressed_offset` is the
  **lip**, two paddings on the content box summing to a constant, so the label travels and the
  face does not.
- `toggle(builder, label, bool *value, toggle_options_t) -> event_t`.
- `slider(builder, label, float32_t *value, minimum, maximum, slider_options_t) -> event_t` - a pad
  control: left and right step it by `step` with the core's repeat, Home and End take the ends,
  and up and down are deliberately not taken so a menu can be walked past it.
- `progress(builder, fraction, progress_options_t)` - with a **ghost**, one `ui::animate` behind
  the fill, so a value that falls reads as a fall.
- `list_t begin_list(builder, list_options_t)`, `row(builder, list_t *, label, row_options_t) -> event_t`,
  `list_event_t end_list(builder, list_t *)` - the pad's control. Rows are ordinary tab stops that
  spatial navigation walks and the cursor mark is drawn in the focused row's own gutter; the list
  keeps **nothing**, and `list_t` is the frame record the three calls hand each other, born at
  begin and dead at end. `trap_focus` and `cancel` are off by default: a list must not trap the
  pad, and east belongs to the layer the list is in.
- `tabs(builder, labels, count, uint32_t *selected, tabs_options_t) -> event_t`. A tab that is
  not the selected one **springs** forward under a payload held over it, or carried onto it by the
  cursor, for `DRAG_SPRING_DELAY`: `changed` and `chosen`, and no `clicked`.
- `slot(builder, label, slot_options_t) -> slot_event_t` - a face, the picture
  of what is in it (`sprite`, or `figures` + `figure`) and how many (`detail`, on its own plate,
  `game.slot.count`), and **one item that is both ends of a carry**: `format` / `data` / `size` /
  `operations` are what is carried from it (no format: nothing can be picked up), `takes` /
  `take_count` / `take_operations` what may be put down on it (none: nothing can); both masks read
  0 as `DROP_MOVE`. A press that travels is a held drag; an activation - a click, Enter, Space,
  south - is `drag_pick_up` where there is something to carry and `event.clicked` where there is
  not (`click_selects`: the pointer's click is always `clicked`). Its source says `put_back`.
  `slot_event_t { event, picked_up, carried, refused, put_back, taken, over, dropped, drop,
  secondary }`: `event.pressed` / `released` are the left button's, `secondary` is the right
  button or the pad's north; `picked_up`, `carried`, `put_back` and `taken` are read off the drag
  the frame shows (`drag_payload_t::began` / `ended`), so they pair for a slot declared in the
  frames that show its drag. Faces: `hovered` under a carried thing it takes, `active` and a
  dimmed picture on the slot a drag in flight came from - no sixth state. The picture is drawn in
  the slot's own square; a slot whose size the solve decides draws it a frame behind that size.
- `hand(builder, hand_options_t { style, size, opacity })` - what is carried, drawn where it is,
  once a frame after the screen: beside the pointer, or lifted off the cursor's slot. Drawn from
  the drag's own bytes (a flavour of the family's beside the game's) and by the function that
  draws a slot's picture and count. Nothing unless a drag from a slot is in flight and in this
  window. Style name `game.hand`: a plate behind the picture, unset by default.
- `banner(builder, text, banner_options_t)` - a title plate over the panel it heads: the panel's
  first child, placed **absolutely** so the panel's own layout is untouched, rising by its own
  height by default so it sits in the panel's top padding and overhangs the panel's top edge by
  whatever that padding falls short of. Nothing makes room for that overhang but the caller:
  `banner_height(builder, banner_options_t) -> float32_t` is how tall a banner declared here is,
  in points - the one definition the plate itself is sized by - so `banner_height(builder) - <the
  panel's top padding>` is the room to leave above the panel.
- `tooltip(builder, value, tooltip_options_t)` - the core's tooltip layer with the family's sheet.
- `open_dialog(builder, id)`, `is_dialog_open(builder, id)`,
  `begin_dialog(builder, id, event_t *, dialog_options_t) -> bool` / `end_dialog(builder)` - a modal
  layer; east and Escape report `cancelled`. `ui::close_modal` closes one.
- HUD marks: `sprite(builder, qualified_name | paint_t, size)`,
  `animated_sprite(builder, id, sprite_animation_t, size)` (a `rate` that is not finite is the default 12, a finite
  one held at 1,000 a second), `bar(builder, fraction, bar_options_t)`
  (a ghost and a stateless `sinf` pulse), `counter(builder, int64_t, counter_options_t)`.
- `label(builder, value, label_options_t)` - the family's own text. **Called `label` and not
  `text`**, because `pyco::text` is a namespace and a file that says
  `using namespace pyco::ui::game;` would find `text(...)` ambiguous.

Every options struct here is trivially copyable by construction - plain values, no callback - which
is what lets a node tree hold and copy a control's options.

### authoring

The controls a content tool is made of. First the curve: a function the app owns, edited on a
canvas of handles; then the histogram and the levels under it; then the gradient - a run of
stops, in core, and a paint made of one. Full reference in `docs/ui.md`
("Authoring controls"); the declarations:

```cpp
// the value - no builder, no context, checked headlessly
enum class curve_tangent_t : uint32_t { automatic = 0, free, linear, constant };
enum class curve_extrapolation_t : uint32_t { constant = 0, linear, loop, ping_pong };
struct curve_point_t { vector2_t position, in_handle, out_handle; curve_tangent_t in_mode, out_mode; bool broken; };
struct curve_t { allocator_t *allocator; list_t<curve_point_t> points;
                 float32_t minimum_x, maximum_x, minimum_y, maximum_y;
                 curve_extrapolation_t before, after; };

void curve_free(curve_t *curve);
void curve_clear(curve_t *curve);
uint32_t curve_add(curve_t *curve, const curve_point_t &point);      // keeps the order; replaces one at that x
uint32_t curve_insert(curve_t *curve, float32_t x);                  // a point ON the curve there
void curve_remove(curve_t *curve, uint32_t index);
uint32_t curve_index_at(const curve_t &curve, float32_t x, float32_t tolerance);
float32_t curve_evaluate(const curve_t &curve, float32_t x);         // O(points): curve_bake is the batch door
void curve_bake(const curve_t &curve, float32_t *out, uint32_t count, float32_t from_x, float32_t to_x);
void curve_handles(const curve_t &curve, uint32_t index, vector2_t *in_handle, vector2_t *out_handle);
bool curve_set_easing(curve_t *curve, easing_kind_t kind, bool *fitted = nullptr);
bool curve_set_easing(curve_t *curve, const easing_t &easing, bool *fitted = nullptr);
easing_t curve_easing(const curve_t *curve);                         // the door the other way; the curve must outlive it
bool curve_read(document::reader_t *reader, curve_t *curve);
void curve_write(document::writer_t *writer, const curve_t &curve);
constexpr uint32_t CURVE_FIT_POINTS = 21;

// the editor
constexpr uint32_t CURVE_PAN, CURVE_ZOOM, CURVE_WHEEL_ZOOM, CURVE_RESET, CURVE_INTERACTIVE;
struct curve_editor_options_t { float32_t width, height; bool square, lock_ends, lock_x; vector2_t snap;
                                uint32_t interactions; bool no_grid, no_handles, readout; uint32_t decimals;
                                const curve_t *const *others; const color_t *other_colors; uint32_t other_count;
                                color_t color; const histogram_t *backdrop; uint32_t backdrop_channel; bool backdrop_logarithmic;
                                bool read_only, disabled; style_t style; uint64_t key; source_t source; };
struct curve_event_t { bool changed, committed, cancelled, activated, deactivated,
                       point_added, point_removed, selection_changed, view_changed; uint32_t point; };
curve_event_t curve_editor(builder_t builder, const char *label, curve_t *curve, const curve_editor_options_t &options = {}, source_t source = here());
uint32_t curve_editor_selection(builder_t builder, const char *label, uint32_t *out, uint32_t capacity, uint64_t key = 0);
void curve_editor_select(builder_t builder, const char *label, const uint32_t *indices, uint32_t count, uint64_t key = 0);
void curve_editor_set_tangent(builder_t builder, const char *label, curve_t *curve, curve_tangent_t in_mode, curve_tangent_t out_mode, uint64_t key = 0);

// the compact form: color_field's anatomy with a thumbnail in the leading zone
struct curve_field_options_t { float32_t width, popup_width, popup_height; curve_editor_options_t editor;
                               bool read_only, invalid, disabled, no_popup; uint64_t key; source_t source; };
field_event_t curve_field(builder_t builder, const char *label, curve_t *curve, const curve_field_options_t &options = {}, source_t source = here());
constexpr float32_t CURVE_POPUP_WIDTH = 320.0f, CURVE_POPUP_HEIGHT = 240.0f;
```

What a caller needs to know in one line each:

- **The value is the caller's** and the editor writes it in place, reporting `changed` every frame
  of a drag and `committed` at the release - when the drag changed something. No copy, no apply
  button.
- **Every curve is a function of x**: a handle's x is clamped into its own segment, on write and on
  read, so a curve built by hand is still single-valued.
- **`curve_evaluate` is O(points)** - an `automatic` tangent is a limiter sweep over the whole list
  - and `curve_bake` sweeps once for every sample it writes.
- **Every ease that is a cubic comes out exact**; the three `in_out_*` kinds are two segments, and
  the two that are no cubic at all come out fitted with `fitted` saying so.
- **`curve_editor_selection` answers what the editor holds once declared**: after
  `curve_editor` in a frame, that frame's selection; before it, last frame's. `curve_editor_select`
  and `levels_set_channel` are requests taken in the frame when asked before the control's
  declaration, the frame after when asked after it.
- **`curve_field`'s leading zone is the door** and there is no chevron, exactly as `color_field`;
  its `activated` and `deactivated` are the layer opening and closing, once each however it happened.

Two additions in **core**, both for the same reason - one definition, or two
callers drift:

```cpp
float32_t bezier_ease(vector2_t first, vector2_t second, float32_t x);   // the unit-square cubic's y at x
float32_t bezier_parameter(float32_t first_x, float32_t second_x, float32_t x); // the inversion alone
constexpr float32_t BEZIER_EASE_TOLERANCE = 1.0e-6f;
void monotone_slopes(const vector2_t *points, uint32_t count, float32_t *out_slopes); // Fritsch-Carlson, allocation-free
```

`easing_evaluate`'s `bezier` branch is `bezier_ease`, a curve segment is `bezier_parameter` plus
its own y cubic (a segment whose ends share a y has no rise to normalise by), and the chart's
`smooth` line mark and a curve's `automatic` tangent are both `monotone_slopes`.

And one on the ui core, for a gesture a chord cannot express:

```cpp
bool key_held(builder_t builder, application::key_t key); // as this frame's resolve saw it
```

Held from its key_down to its key_up whatever the buttons do - a Space held across two pans is still
held for the second - and forgotten when the window loses focus or input is lost to a full queue,
since the key_up may have gone with either.

The histogram and the levels:

```cpp
// the histogram - a value, checked headlessly
enum class histogram_channel_t : uint32_t { luminance = 0, red, green, blue, alpha }; // luminance: Rec. 709 luma of the sRGB-encoded channels
constexpr uint32_t HISTOGRAM_IMAGE_CHANNELS = 5;
struct histogram_t { allocator_t *allocator; uint32_t bins, channels; uint32_t *counts, *maximum; uint64_t *total; uint64_t version; };
bool histogram_init(histogram_t *histogram, allocator_t *allocator, uint32_t bins, uint32_t channels);
void histogram_free(histogram_t *histogram);
void histogram_clear(histogram_t *histogram);
void histogram_add(histogram_t *histogram, uint32_t channel, const channel_t &values, uint32_t count, float64_t minimum, float64_t maximum);
void histogram_add_image(histogram_t *histogram, const image_t &image, rectangle_t region = {}, jobs::context_t jobs = {});
void histogram_add_surface(histogram_t *histogram, const shapes::surface_t &surface, rectangle_t region = {}, jobs::context_t jobs = {});
uint32_t histogram_percentile(const histogram_t &histogram, uint32_t channel, float64_t fraction);

// the view
constexpr uint32_t HISTOGRAM_LUMINANCE, HISTOGRAM_RED, HISTOGRAM_GREEN, HISTOGRAM_BLUE, HISTOGRAM_ALPHA, HISTOGRAM_RGB;
struct histogram_view_options_t { float32_t width, height; uint32_t channels; bool logarithmic, clipping, readout;
                                  const color_t *colors; style_t style; uint64_t key; source_t source; };
void histogram_view(builder_t builder, const histogram_t *histogram, const histogram_view_options_t &options = {}, source_t source = here());

// the levels - a mapping the app applies
struct levels_t { float32_t input_black, input_gamma, input_white, output_black, output_white; }; // {} is the identity
struct levels_value_t { levels_t master; levels_t channel[3]; };
enum class levels_channel_t : uint32_t { master = 0, red, green, blue };
float32_t levels_apply(const levels_t &levels, float32_t value);
void levels_bake(const levels_value_t &value, uint32_t channel, uint8_t out[256]); // master, then channel 0..2's own
void levels_auto(levels_t *levels, const histogram_t &histogram, uint32_t histogram_channel, float64_t clip = 0.001);
struct levels_options_t { float32_t width; bool no_output, no_channel, no_auto; uint32_t channels; bool logarithmic;
                          const histogram_t *histogram; bool read_only, disabled; uint64_t key; source_t source; };
struct levels_event_t { bool changed, committed, cancelled, activated, deactivated;
                        levels_channel_t channel; bool channel_changed, auto_pressed; };
levels_event_t levels(builder_t builder, const char *label, levels_value_t *value, const levels_options_t &options = {}, source_t source = here());
void levels_set_channel(builder_t builder, const char *label, levels_channel_t channel, uint64_t key = 0);

// pyco_base_config.h
HISTOGRAM_HEIGHT, HISTOGRAM_OVERLAY_OPACITY, HISTOGRAM_BACKDROP_OPACITY, HISTOGRAM_CLIP_FRACTION, HISTOGRAM_LOG_FLOOR,
HISTOGRAM_MAXIMUM_BINS, HISTOGRAM_MAXIMUM_CHANNELS, HISTOGRAM_ROWS_PER_JOB, LEVELS_MINIMUM_GAP, LEVELS_GAMMA_MINIMUM, LEVELS_GAMMA_MAXIMUM,
LEVELS_TRACK_HEIGHT, LEVELS_HANDLE_SIZE, LEVELS_RAMP_HEIGHT

// the render buffer - a band between two polylines, one quad record a piece, never the atlas
void add_ribbon(render_buffer_t buffer, const vector2_t *first, const vector2_t *second, uint32_t count, const paint_t &paint);
```

- **`histogram_add_image` on a jobs context** counts on the workers, each batch of rows into a
  partial on its own stack merged under a lock - never a partial per worker index, which every
  non-worker thread shares as 0 - and gives the same counts as on the calling thread.
- **Each drawn channel is one `add_ribbon`** and never `add_path`, which caches every shape in the
  atlas and fills it under a live histogram; an overlay is drawn red, green, blue, luminance, alpha,
  each at `HISTOGRAM_OVERLAY_OPACITY`, against one y scale - the tallest interior bin on a linear
  view, the tallest overall on a log one or where no interior bin holds anything.
- **`histogram_view` takes no label** - two in one scope are told apart by `key`.
- **`levels_bake` composes master then the channel's own**, which is how every image tool does it.
- **The handles and the fields are two doors on one number**, and the ends stop
  `LEVELS_MINIMUM_GAP` apart; gamma's handle sits at `0.5^gamma` of the span.
- **A drag commits at the release and a field at Enter or on leaving** - never per keystroke;
  **Auto** and **a channel change** report only what actually moved.
- **`levels_set_channel` is a request** the control takes on the frame after, reporting
  `channel_changed` then - the door an app's own channel tabs use.

**`add_ribbon`** is the surface between two polylines, one quad record per piece between
neighbouring pairs, the shared sides hard and only the outline feathered - so a translucent band
has no seam on either backend. A pair that is not finite is a gap between two runs, a piece whose
sides cross is split at the crossing, and a last pair that repeats the first *exactly* closes it.
It exists because a histogram changes every frame and `add_path` caches every shape it draws in
the atlas.

And a change in the core's render layer with no new API: `add_path` draws a path of **any size**.
A mask larger than one atlas entry (a page less its padding) is cut into tiles that each fit, drawn
as a record per tile meeting on whole pixels, with the paint placed against the whole mask. It was
refused by the atlas and drawn as nothing - a histogram strip 520 points wide on a Retina display
was already past it.

Space held while a canvas is dragged is what it exists for - every image tool, node graph and curve
editor pans that way. Not `application::key_down`, which is the OS's live state: that reads a key
this context never saw, keeps reading it after the window has lost focus, and cannot be driven by a
headless run at all.

Gradients - a run of stops as a value, and as a paint:

```cpp
// core (pyco::) - the value; no context, checked headlessly
enum class color_space_t : uint32_t { srgb = 0, linear, oklab };
color_t color_to_linear(color_t color);  color_t color_from_linear(color_t color);
color_t color_to_oklab(color_t color);   color_t color_from_oklab(color_t color); // float64 inside: the round trip is within 1e-5
color_t color_interpolate(color_t first, color_t second, float32_t amount, color_space_t space); // premultiplied in every space
enum class gradient_spread_t : uint32_t { pad = 0, repeat, reflect };
enum class gradient_kind_t : uint32_t { linear = 0, radial, angular };
struct gradient_stop_t { float32_t position; color_t color; float32_t midpoint; }; // midpoint: the CSS hint, {} = 0.5
struct gradient_t { color_space_t space; gradient_spread_t spread; uint32_t stop_count; gradient_stop_t stops[GRADIENT_MAXIMUM_STOPS]; };
gradient_t gradient_two(color_t from, color_t to, color_space_t space = {});
color_t gradient_evaluate(const gradient_t &gradient, float32_t t);
uint32_t gradient_add_stop(gradient_t *gradient, const gradient_stop_t &stop); // sorted, after a stop at the same position; GRADIENT_MAXIMUM_STOPS when full
void gradient_remove_stop(gradient_t *gradient, uint32_t index);               // the slot it leaves is zeroed
uint32_t gradient_insert_stop(gradient_t *gradient, float32_t position);       // a stop of the run's own color there
void gradient_reverse(gradient_t *gradient);
void gradient_distribute(gradient_t *gradient);
float32_t gradient_position(gradient_kind_t kind, vector2_t start, vector2_t end, vector2_t point);

// shapes - the software rasteriser's door
void composite_gradient(surface_t *surface, const mask_t &mask, const gradient_t &gradient, gradient_kind_t kind, vector2_t start, vector2_t end, vector2_t origin);

// ui - the paint
enum class paint_kind_t : uint32_t { unset = 0, solid, gradient, image }; // `linear_gradient` renamed: the geometry says which kind
struct gradient_geometry_t { gradient_kind_t kind; vector2_t start, end; }; // unit coordinates of the painted box; zero points = the kind's default
constexpr gradient_geometry_t gradient_default_geometry(gradient_kind_t kind); // linear (0,0)->(0,1), radial (0.5,0.5)->(1,1), angular (0.5,0.5)->(0.5,0)
// paint_t: `gradient` (the run, null for the two-color pair) and `geometry` replace gradient_start / gradient_end
constexpr paint_t gradient(color_t from, color_t to, vector2_t start = {0, 0}, vector2_t end = {0, 1});
constexpr paint_t gradient(const gradient_t *stops, const gradient_geometry_t &geometry = {}); // the run must outlive the frame
const gradient_t *register_gradient(context_t context, const char *name, const gradient_t &gradient); // a stable slot; again = in place
const gradient_t *theme_gradient(context_t context, const char *name);                                // null, and no error(), when unknown
bool gradient_read(const document::record_t &record, gradient_t *gradient); // false + error() naming the line, *gradient untouched
void gradient_write(document::record_t *record, const gradient_t &gradient);

// pyco_base_config.h
GRADIENT_MAXIMUM_STOPS (32, top level), ui::MAXIMUM_GRADIENTS (64)
```

- **The blend is premultiplied in closed form**: `rgb = lerp(c0, c1, w)` with `w = a1·u / lerp(a0, a1, u)`, so
  a color fading to transparent keeps its color while its alpha falls - in every space, and a transparent
  stop's own color is never seen. At equal alphas `w` is `u` and the blend is the plain lerp, bit for bit;
  a blended alpha of 0 is transparent black, which is what `0 / 0` would otherwise have been.
- **At a stop the run is that stop's color exactly**, in every space; the **hint** bends a segment so its
  halfway color lands at the midpoint (`pow(u, log 0.5 / log m)`, a midpoint of 1 a hard edge); a spread
  is applied to `t` before the run is looked up, which pads at its end stops.
- **A paint's run is read when the frame is emitted**, into a table of runs beside the clip and transform
  tables - a run equal to the one the table took last is that entry again, so a page of two-color
  gradients is the records and the merges it always was. Both renderers read the same table and the
  shader walks the run as `gradient_evaluate` does.
- **A border takes a gradient.** A solid border is the rect record's ring as before; a gradient border
  is a ring of its own - one closed `add_ribbon` between the box's outer contour and its inner one, the
  corners flattened by `shapes`' chord rule - with the run laid over the box's rectangle, over the
  fill. An image border still reads as its tint.
- **`register_gradient` is a pool of `MAXIMUM_GRADIENTS` slots** a context allocates on the first
  registration, so a paint's pointer stays good for the context's life and a second registration under
  a name changes every paint that points at it. A full pool refuses with one `error()`; a known name
  still replaces.
- **In a file**, a `gradient <name>` record (`space`, `spread`, and a `stops` block of
  `position, "#rrggbbaa"[, midpoint]` rows) and a paint that names one - `gradient, "<name>"[, kind[, sx, sy, ex, ey]]`
  beside the inline pair `gradient, from, to[, kind][, sx, sy, ex, ey]`; points left out are the kind's default
  placement, and a save leaves them out when they are zero. `theme_load` / `styles_load` register the records
  before any style reads them, and a theme file is read whole first; `theme_save` / `styles_save` write
  back the records that came from their kind of file, and a paint is saved as the name of the slot it
  points at - which is the name, so code setting another paint leaves none behind, and a run the pool
  never held is refused.

The gradient's editor and field:

```cpp
struct gradient_editor_options_t { float32_t width; bool alpha, no_midpoints, no_settings; gradient_geometry_t *geometry;
                                   color_model_t model; const color_t *swatches; uint32_t swatch_count; bool read_only, disabled; uint64_t key; source_t source; };
struct gradient_event_t { bool changed, committed, cancelled, activated, deactivated; bool stop_added, stop_removed, selection_changed, context_menu; uint32_t stop; };
gradient_event_t gradient_editor(builder_t builder, const char *label, gradient_t *value, const gradient_editor_options_t &options = {}, source_t source = here());
uint32_t gradient_editor_selected(builder_t builder, const char *label, uint64_t key = 0); // GRADIENT_MAXIMUM_STOPS when none; last frame's
struct gradient_field_options_t { float32_t width; gradient_editor_options_t editor; bool read_only, invalid, disabled, no_popup; uint64_t key; source_t source; };
field_event_t gradient_field(builder_t builder, const char *label, gradient_t *value, const gradient_field_options_t &options = {}, source_t source = here());

// pyco_base_config.h
GRADIENT_RAMP_HEIGHT, GRADIENT_TRACK_HEIGHT, GRADIENT_STOP_SIZE, GRADIENT_DIAMOND_SIZE, GRADIENT_REMOVE_DISTANCE,
GRADIENT_MIDPOINT_MINIMUM, GRADIENT_NUDGE, GRADIENT_SWATCH_SIZE, GRADIENT_POPUP_WIDTH
```

- **The selection follows the stop**, not its index, through every re-sort the editor makes; a run
  changed behind the editor is dealt fresh identities with the selection kept at its index.
- **A stop off the track goes at the release**, decided from what the drag wrote while it ran, and
  never the last two; a drag the core lets go of (focus lost) ends with the stops standing and keeps a
  stop that was out.
- **`committed` is an edit**: said once per gesture and only when the run changed - never a press
  that moved nothing, and not a stop added and pulled straight back off (`stop_added` and
  `stop_removed`, no `committed`). The same holds for the curve editor and the levels control.
- **The marks hang from the ramp**: a stop's roof tip is on the ramp's bottom edge, the diamonds hang
  between the houses at roof height, and where the two overlap a press takes the stop.
- **`context_menu`** is a right click on a stop, reported with it selected - the app's own menu.
- **`gradient_field`'s `activated` and `deactivated`** are its layer opening and closing, as
  `curve_field`'s are.
- **A new kind writes that kind's default points**; the point fields show a zero geometry resolved.

The canvas:

```cpp
enum class canvas_axis_t : uint32_t { horizontal = 0, vertical };
struct canvas_guide_t { canvas_axis_t axis; float32_t position; }; // image pixels: whole when the view put it there
struct canvas_t { float32_t zoom; list_t<canvas_guide_t> guides; bool has_selection; rectangle_t selection; /* requests and _frame: internal */ };
void canvas_free(canvas_t *canvas);
void canvas_fit(canvas_t *canvas);
void canvas_actual_pixels(canvas_t *canvas);
void canvas_zoom_to(canvas_t *canvas, float32_t zoom, vector2_t about_image);
void canvas_step_zoom(canvas_t *canvas, int32_t direction);
void canvas_reveal(canvas_t *canvas, rectangle_t image_rectangle);
vector2_t canvas_to_screen(const canvas_t &canvas, vector2_t image_point);   // last frame's drawn mapping, the element's points
vector2_t canvas_from_screen(const canvas_t &canvas, vector2_t screen_point);
vector2_t canvas_snap(const canvas_t &canvas, vector2_t image_point, float32_t threshold_points);

constexpr uint32_t CANVAS_PAN, CANVAS_ZOOM, CANVAS_WHEEL_ZOOM, CANVAS_SELECT, CANVAS_GUIDES, CANVAS_INTERACTIVE;
typedef void (*canvas_draw_t)(void *user_data, builder_t builder, canvas_t *canvas, render_buffer_t buffer);
struct canvas_options_t { uint32_t width, height; graphics::texture_t texture; const shapes::surface_t *surface; const image_t *pixels;
                          bool checkerboard, pixel_grid; float32_t pixel_grid_zoom; bool rulers, snap_to_guides; float32_t margin;
                          uint32_t interactions; canvas_draw_t draw; void *user_data; paint_t background; style_t style; box_t box; };
struct canvas_event_t { vector2_t pointer; bool pointer_inside, pointer_valid; color_t pixel; bool pixel_valid;
                        bool pressed, dragging, released, clicked, double_clicked; uint32_t button;
                        bool zoom_changed, view_changed, selection_changed, selection_ended;
                        bool guide_added, guide_moved, guide_removed; uint32_t guide; bool context_menu; };
canvas_event_t canvas_view(builder_t builder, canvas_t *canvas, const canvas_options_t &options, source_t source = here());

// pyco_base_config.h
CANVAS_MINIMUM_ZOOM, CANVAS_MAXIMUM_ZOOM, CANVAS_ZOOM_NOTCHES, CANVAS_PIXEL_GRID_ZOOM, CANVAS_PIXEL_GRID_GREY,
CANVAS_PIXEL_GRID_ALPHA, CANVAS_MARGIN, CANVAS_RULER_THICKNESS, CANVAS_RULER_FONT, CANVAS_RULER_SPACING,
CANVAS_GUIDE_GRAB, CANVAS_SNAP_DISTANCE, CANVAS_CHECKER_SQUARE
```

- **A zoom is device pixels per image pixel**: 1 is one image pixel on one device pixel on any
  display, and an image pixel is `zoom / scale(builder)` points on screen. It is clamped to 1/64..64,
  and the ladder a step walks is one table spanning that.
- **The view is exact and the drawing is on the grid.** The image's origin is kept in float64 from
  frame to frame, moved by exactly the scroll the core applied; the image is drawn at that view
  snapped edge by edge onto whole device pixels, and every mapping the canvas reports is that drawn
  rectangle's, so an overlay through `canvas_to_screen` lands on the pixels the person sees. A zoom
  about a point reads the point through the exact view, so it holds to 1e-3 image pixels at every
  zoom and the drawing within half a device pixel of it.
- **What the options point at must outlive the frame, not the call** - the probe reads `pixels` or
  `surface` during the call, `surface` and `texture` are read again when the frame is rendered,
  `draw` and `user_data` inside the solve, and the canvas throughout - so hand in what the app keeps,
  never a copy on the calling stack.
- **What the view makes is whole pixels**: the selection drag rounds its two points to the nearest
  pixel boundary after the snap, and a guide dragged out or moved lands whole (a moved one at the
  press position plus the travel, rounded; no travel, no move). `canvas_snap` stays fractional, and
  what an app sets is drawn where it says.
- **A ruler is not the image**: over a ruler or their corner `pointer_inside` and the probe answer
  false, and a press there begins nothing on the image - no `pressed`, selection, click, pan or
  context menu. `pointer`, the rulers' mark and the wheel carry on.
- The requests (`canvas_fit`, `canvas_actual_pixels`, `canvas_zoom_to`, `canvas_step_zoom`,
  `canvas_reveal`) are consumed by the next `canvas_view`; a zoom written straight into
  `canvas_t::zoom` is applied about the view's centre, and 0 fits.
- Every event says what happened and only that: `guide_moved`, `selection_changed`, `zoom_changed`
  and `view_changed` fire only when their thing changed; the selection begins at the drag threshold,
  so a press that never crosses it is the app's `clicked`; the view never clears a selection on a
  click. Escape puts back what a drag found - the selection, "none" included, and a guide.

The waveform:

```cpp
struct waveform_t { float64_t view_start, view_seconds; float64_t playhead; bool has_selection;
                    float64_t selection_start, selection_end; bool follow; /* _frame: internal */ }; // = {} shows the whole sound
void waveform_reveal(waveform_t *waveform, float64_t seconds); // the least scroll that brings the instant into view, the zoom untouched
void waveform_zoom_to_selection(waveform_t *waveform);

constexpr uint32_t WAVEFORM_PAN, WAVEFORM_ZOOM, WAVEFORM_WHEEL_ZOOM, WAVEFORM_SELECT, WAVEFORM_RESET, WAVEFORM_INTERACTIVE;
struct waveform_summary_t { allocator_t *allocator; const float32_t *samples; uint32_t frame_count, channels; uint64_t version;
                            /* _pyramids, _pyramid_count: internal */ }; // the app's; = {} is none
bool waveform_summarize(const float32_t *samples, uint32_t frame_count, uint32_t channels, uint64_t version,
                        allocator_t *allocator, waveform_summary_t *out); // worker-safe; false + one error, `out` untouched
void waveform_summary_free(waveform_summary_t *summary);
struct waveform_options_t { const float32_t *samples; uint32_t frame_count, channels, sample_rate; uint64_t version;
                            const waveform_summary_t *summary;
                            bool mixed, decibels, no_rms, no_ruler, show_playhead; uint32_t interactions;
                            color_t color; style_t style; box_t box; };
struct waveform_event_t { bool clicked; float64_t time; bool pointer_valid; bool selection_changed, selection_ended;
                          bool view_changed, context_menu; };
waveform_event_t waveform_view(builder_t builder, waveform_t *waveform, const waveform_options_t &options, source_t source = here());

// pyco_base_config.h
WAVEFORM_ZOOM_NOTCHES, WAVEFORM_MINIMUM_FRAMES, WAVEFORM_PYRAMID_BASE, WAVEFORM_PEAK_OPACITY, WAVEFORM_DECIBEL_FLOOR,
WAVEFORM_SELECTION_OPACITY, WAVEFORM_RULER_THICKNESS, WAVEFORM_RULER_SPACING, WAVEFORM_DOT_SIZE, WAVEFORM_PLAYHEAD_MARK
```

- **The window is the caller's, in seconds and in float64**: both 0 is the whole sound, and a pan, a
  zoom about the pointer and the core's own scroll move it exactly however long the sound is. It is
  clamped between `WAVEFORM_MINIMUM_FRAMES` across and the whole sound.
- **A sideways swipe pans and the wheel alone is the page's**: the view is the item and a horizontal
  scroll container at once, so the core's wheel, Shift with the wheel and the bar scroll the sound,
  and a vertical wheel walks on. The zoom is Control / Command with the wheel and a pinch, about the
  pointer; `WAVEFORM_WHEEL_ZOOM` adds a mouse's notch with no modifier, and only a notch - a
  trackpad's swipe still pans.
- **The drawing costs the columns and never the samples**: per device column the extremes and the RMS
  from a min/max pyramid built once per sound and keyed on the samples' pointer, the frame count, the
  channel count, `version` and `mixed` - two rects a column - and the samples themselves, a line with a
  dot at each once they are far enough apart, when a column covers fewer than two.
- **A long sound's pyramids are a summary built where the app chooses**: `waveform_summarize` builds the
  view's own pyramids - each channel's and, with more than one channel, the mix's - reading the samples
  and touching no context, so it runs on a jobs worker beside `audio::decode`. Handed over as
  `waveform_options_t::summary`, the view draws from it and builds and holds nothing of its own (one it
  built before is given back on the first frame the summary is used). It is used only while it was built
  from exactly the samples the options name - pointer, frame count, channel count, `version` - and one
  that is not, or holds nothing, is not drawn from: the view builds its own and records
  `diagnostic_kind_t::waveform_summary_mismatch`, logged once. On success `waveform_summarize` gives back
  what `out` held; never into a summary a view on another thread is drawing from.
- **What the view makes is whole frames**: a dragged selection lands on frame boundaries; what an app
  sets is drawn where it says. `follow` pages by whole pages once the playhead leaves the window, never
  while a gesture of the person's is moving it.
- **`samples`, the waveform and a summary must outlive the frame, not the call**: the drawing reads them
  inside the solve, after `waveform_view` has returned.
- Every event says what happened and only that: `selection_changed` and `view_changed` fire only when
  their thing changed, `clicked` carries the second the press was at, and the view never clears a
  selection on a click.

### style files

`style` records in a theme file: the named-style table serialised, and nothing more. Full grammar
in the Theme files section of `docs/ui.md`.

- `register_face(context, name, face)` - a face by name, the twin of `register_image` and the one
  thing a style refers to that is neither a color nor a sprite.
- `styles_load(context, path)` - the file's `style` records into the table `set_style` fills;
  `theme_load` reads the same file's `theme` records and the two ignore each other. A file is
  **additive** (the names it carries are replaced, the rest kept) and each name is applied in one
  `set_style` with its variants, so a frame never sees a base without them. A bad record is skipped
  **whole** with an `error()` naming the line, the rest load, and the call returns false.
- `styles_save(context, path)` - the table back out, a sprite written by the name its paint came
  from and a paint bound to a token as `token, <name>[, <opacity>]`; a paint set from code is written
  as an `image` record when its texture is registered and refused when it is not.

A paint may name a color of the base `theme` record, `token, <name>[, <opacity>]`,
in `fill`, `border` and `text`: **bound to the name**, worked out again from the new tokens at
every `set_theme` (and so every `theme_load` into a context), and dropped by a `set_style` from code.

A fill that came from a sprite keeps referring to the **sheet**, so `register_sheet` under the same
name again changes every skin built from it with no file read. `fill_rotate: 90 | 180 | 270` turns
the source before it is sampled (`paint_t::rotation`), which is what art drawn along one axis needs
to be used along the other - a nine-slice can only stretch an edge that is uniform along the
stretched axis. `fill_sampling: linear | nearest` is `paint_t::sampling`, and a variant that says only
that - or only a turn, or only a fit - is written back as only that, never with a tint it did not have.

## text

The text module: shaping and layout, then the editing core. See `text.md`.

- `context_t`, `face_t` ({} = none); `font_t { inter, jetbrains_mono, karla }`
  (`ui::font_t` is this enum), `BUILTIN_FONT_COUNT`; `description_t { allocator, atlas_page_size (0 -> 1024),
  atlas_page_maximum (0 -> 8), atlas_color_page_maximum (premultiplied RGBA pages, opened by the first color glyph;
  0 -> 2), no_system_fallback, languages }` (`allocator` is used from any thread - faces load and text is shaped on any,
  and stb's outline blocks are had from it under the context's mutex - so an app's own is thread-safe);
  `create(description = {})` (`{}`, said, when its faces' pool or its languages are refused), `destroy(context)`,
  `is_valid(context)`, `set_languages(context, languages)` (refused, the languages before and their answers stand,
  said). **The system's cascade**: a codepoint the
  style's face and its chain lack is drawn from the face the system shows it in - asked of the style's face at its
  weight and slant, under the languages (BCP 47; null: the person's own), loaded once, synthesised only where the
  system has no bold or italic; on unless `no_system_fallback`, which goldens set. A text
  context is per device, shared by the ui contexts of its windows; it owns no GPU objects - pages are CPU R8
  bitmaps with a version counter, and every consumer keeps its own mirrors. Sizes are pixels and a size is the em.
- Faces: `load_face(context, bytes, size, face_options_t { pixel_font, collection_index } = {})` (the bytes outlive the
  face; `collection_index` names a face of a `.ttc`, one past the last refused in words; a file of `CBDT` bitmaps
  alone loads without outlines, a file with `sbix` is refused, and the cmap and metrics of every file are read by
  pyco base's own table readers),
  `builtin_face(context, font)` (decompressed on first use; asked again after a refusal), `system_face(context,
  postscript_name)` - **each loads a face whole or not at all**: every table it is published with is had
  before its handle, so a refused room publishes nothing and answers `{}`, said - (a face the
  system has installed, read through CoreText on macOS - its cmap, advances and metrics the system's, its outlines
  filled by pyco base as a loaded face's; a name the system lacks is refused, never answered with a stand-in),
  `oblique_face(context, source, slant)` (a **synthesised
  oblique**: a face of its own whose outlines lean, borrowing the source's parse, cmap and kerning - none of the
  built-in faces has an italic cut, and a shear changes no advance, so nothing above the rasteriser knows about it;
  the same source and slant answer with the same face, a fallback is not inherited, and a pixel font has none),
  `emboldened_face(context, source, weight)` (a **synthesised bold**, the same outlines dilated by `weight` as a
  fraction of the em - a fill and a stroke of one outline composited with `max()` - borrowing what the oblique borrows
  and differing in the one way that matters: **a dilation changes advances**, so it owns an advance table per size, a
  bold run is wider than the regular one and breaks in different places, and `metrics` carries the dilation too. A
  glyph with no outline is not dilated, so a space keeps its width. One canonical face per (source, weight, slant):
  emboldening an oblique is refused and `oblique_face(emboldened_face(f, w), s)` is the way to a bold italic),
  `is_valid(context, face)`, `pixel_font(context, face)`,
  `set_fallback(context, face, fallback)`, `face_draws(context, face, codepoint) -> bool` (whether text in
  the face draws it, by the shaper's own choice - the face, its fallback chain, the system's cascade unless
  `no_system_fallback`; false for what draws nothing), `face_metrics_t { ascent, descent, line_gap, cap_height,
  x_height, underline_position, underline_thickness, monospace, advance }`, `metrics(context, face, pixel_size)`.
- `text_style_t { face, pixel_size, kerning (opt-in; GPOS pair adjustment read by pyco base, stb's kern table as the
  fallback), grid (on a monospace face's cells: a grapheme takes 2, 1 or 0 of them by East Asian Width and its
  presentation, centred in them), letter_spacing, tab_width (spaces; 0 -> 4) }`.
- Codepoints: `REPLACEMENT_CHARACTER`, `decode(text, offset, &codepoint) -> next offset` (an invalid sequence is
  U+FFFD, one byte), `encode(codepoint, buffer[4]) -> bytes`, `utf8_valid_end(text, offset) -> offset` - the first
  byte from `offset` that begins no well-formed sequence (the one `decode` reads as U+FFFD alone), or `text.length`:
  a run checked at once, eight ASCII bytes a step and a sequence by its bytes' ranges (the Unicode Standard's Table
  3-7), no code point built - what a reader that only asks "is this UTF-8" calls. `character_class(codepoint) ->
  character_class_t { kind: character_kind_t { other, letter, digit }, letter_case: letter_case_t { none, lowercase,
  uppercase } }` and `simple_uppercase(codepoint)`: General_Category's letters (L*, cased by Lu and Ll; Lt,
  Lm and Lo have none) and decimal digits (Nd), and Simple_Uppercase_Mapping, one code point to one with no locale and
  no expansion, or itself - from Unicode 16.0.0's UnicodeData.txt, generated; any thread, no context.
  `general_category(codepoint) -> general_category_t`: every one of Unicode's 30 General_Category values, in
  its long names lowercased and its order - `unassigned` (Cn, 0: past U+10FFFF and anything not assigned),
  `uppercase_letter` ... `other_letter`, the marks (`nonspacing_mark`, `spacing_mark`, `enclosing_mark`), the numbers,
  the seven punctuations, the four symbols, the three separators, `control`, `format`, `surrogate` and `private_use` -
  from the same file, one table, which `character_class` is derived from and answers exactly as before; any thread.
  `MAXIMUM_CASE_FOLD_CODEPOINTS` (3), `case_fold(codepoint, folded[3]) -> count` and `case_fold_compare(first, second)
  -> <0, 0, >0`: CaseFolding.txt's full folding (C and F, never S or T), generated; the comparison by the
  folded code points, a strict weak ordering, 0 exactly when the texts fold equal, each read within its length, nothing
  allocated, a malformed byte a unit of its own above every code point (equal only byte for byte); any thread.
- Shaping: `glyph_t { glyph, cluster, advance, pixel_size, offset, face, style_face }`, `run_t { glyphs, count,
  capacity, width }`, `shape(context, style, text, allocator)`, `free_run(&run, allocator)`. One glyph per codepoint: a
  control character is a zero-advance glyph that draws nothing, a tab advances to the next stop. `face` supplies the
  outline (the style's, or a fallback's); `style_face` is the face of the style it was shaped under, and sets its
  line's height and decoration.
- Lines: `wrap_t { none, word, character, word_then_character }`, `truncate_t { none, end, middle }`, `align_t
  { left, center, right }`, `span_t { byte_begin, byte_end, style }`, `layout_options_t { wrap, truncate, width (0 =
  unconstrained), constrained, align, spans, span_count, maximum_lines }` (**`constrained`**: the lines are held to
  `width` even where it is 0 - said by a caller whose width is computed, so that no room is a width and not "no width
  at all"; 0 is then the limit of small widths, a paragraph wrapping as at one pixel and **a truncating line drawing
  nothing where its mark itself does not fit**, which is the rule at every width) (**`maximum_lines`**, 0 = no limit: the paragraph keeps at
  most that many lines and the line at the limit is the rest of its own hard line laid out unwrapped and cut by
  `truncate` - `truncate`'s own rule with a number, so a limit of 1 is the truncated line glyph for glyph; with
  `truncate_t::none` it is wrapped like any other and ends; what follows it is no part of the paragraph, and **the
  line at the limit carries the mark whenever text follows it** - a hard break past it included, a trailing newline
  alone not - at its end where it fits, cut back from there where the two do not fit together) (**`line_height`**:
  a multiple of the pixel size, CSS's unitless line-height; 0 = the face's own advance, every paragraph as it was; set,
  a line's box is that multiple of its largest size and never less than its glyph box, the leading split half above and
  half below, the boxes meeting with no gap; no number, negative or past `LINE_HEIGHT_MAXIMUM` (8) is 0, said once a
  context), `line_t { byte_begin, byte_end, width (trailing spaces hang), ascent,
  descent, top, glyph_begin, glyph_end, hard_break, box_top, box_height }` (`top` the glyph box's, the baseline at
  `top + ascent`; the box what the hit tests answer by and a range's rectangles fill - with no line height the glyph
  box itself), `paragraph_t { lines, line_count, glyphs, glyph_count, size,
  minimum_width, width, align, face, pixel_size, glyph_capacity, line_capacity }` (`face` and `pixel_size`: the style it
  was laid out under, what an empty line and `ui::add_text`'s paragraph decoration take, never a glyph's; `minimum_width`
  the mode's floor - the widest piece between opportunities, the widest grapheme under the two per-grapheme modes); `layout(context, style, text, options, allocator)`,
  `free_paragraph(&paragraph, allocator)`, `measure(context, style, text, line_height = 0)` (what `layout` with no
  options but that line height reports as `size`, to the bit, without the lines or the glyphs kept: the widest of the lines its hard breaks make of it, each
  line's trailing spaces hanging, and those lines' heights - in any face, a monospace one shaped like every other),
  `minimum_width(context, style, text)` (word pieces: the floor `word` wrapping has),
  `line_position(paragraph, line)`. **Not laid out is `{}`, its `lines` null**: an invalid context, a style
  with no face or size, or a refused room - its glyphs, its lines, its scratch - said by `error()`; a laid-out paragraph
  always has a line (an empty text's is one empty line), so `.lines` is what a caller asks, and `{}` frees and reads as
  nothing. `shape` answers `{}` the same way. `measure` shapes a text of up to `MEASURE_STACK_GLYPHS` (64, new
  configuration) code points on the stack and is never refused there; a longer one's refused room is `{0, 0}`, said -
  which no text measures to, an empty one being one line tall. `minimum_width` answers 0, said.
- Boundaries (bytes, at cluster boundaries): `next_grapheme` / `previous_grapheme` (UAX #29's practical rules, exact
  through a run of any length), `grapheme_cells(text, offset, &next)` (the grid's cells with no font: 2, 1 or 0),
  `next_word` / `previous_word` (the editor's runs of letters, punctuation, whitespace), `word_at(text, offset, &begin,
  &end)` (the word at an offset, never the one before it across whitespace: a double click's selection), `line_begin` /
  `line_end`.
- The fuzzy scorer (for a quick open): `fuzzy_score(text, pattern, flags = 0, spans, span_capacity, &span_count)`.
  - It is a case-insensitive subsequence by grapheme, ranked by the start, word boundaries, runs and capped gaps.
    `FUZZY_NO_MATCH` (INT32_MIN) means no match, and so does a pattern past `FUZZY_PATTERN_MAXIMUM` (1024 bytes). An
    empty pattern answers 0.
  - `FUZZY_PATH`: the file name is weighted over its folders, and a pattern with no separator is matched from the end.
  - `match_span_t { begin, end }` are runs of matched clusters, written into the caller's room.
  - `fuzzy_letters(text)`: the scorer's cheap reject, one bit per ASCII byte folded as the scorer folds (a to z, 0 to
    9 each their own, other ASCII sharing 28 bits, nothing past 0x80). A pattern whose letters a text lacks never
    matches it, in either mode, so a list keeps each name's letters and scores only those that pass.
  - The completion popup orders by it. It replaces the ui's internal `_fuzzy_score`.
- The word query (find in files' words mode; not the scorer above, which ranks one pattern against one name):
  `word_query_parse(query, ignore_case, &word_query_t, &reason)`, `word_search_begin(&word_search_t, word_scope_t
  (identifier / line), from)`, `word_search_step(query, &search, text, allowance, &begin, &end) -> word_search_state_t`
  (none / found / paused; a found's next step goes on past it; `steps` the work so far), and
  `word_query_letters(query, text, spans, capacity)` (the letters a window lights in an excerpt, `match_span_t` runs:
  a term held in a word lights its letters there, one held only by a run lights that run, its `_` unlit).
  - **Words**: an identifier is a run of `find`'s word bytes (ASCII letters, digits, `_`, every byte from 0x80); `_`
    parts words and is no word's; a capital after a lowercase letter, a digit or a byte from 0x80 begins a word
    (`parse|Header`, `utf8|Decode`), and so does the last capital of a run before a lowercase letter (`HTTP|Server`);
    a digit joins the word it follows (`Base64|Encode`); a byte from 0x80 is a letter with no case.
  - **The query is split by the same rule** - spaces, `_`, punctuation, humps - so "prs hdr", "hdr prs",
    "parse_header" and "parseHeader" are two terms each and "prshdr" one. **A term is held two ways**: in a word, when
    its code points occur in it in order, anywhere; or by a **run**, when they occur one after another in an identifier,
    across its words, its `_` passed over ("parseheader" and "seheader", folded, are held by parseHeader and
    parse_header). Each code point is compared whole (never half a sequence past ASCII); two terms may be held in one
    word. A run is found by a failure table a term (Knuth, Morris and Pratt, made at the parse), so the walk never goes
    back in the text.
  - **The promise**: a query of one term finds every identifier in which `find` (the same `ignore_case`) finds it,
    for a text and a term of valid UTF-8 - the words mode never finds less than the exact search for such a query.
  - **Refused, with a sentence a window shows as it stands** (never `error()`): no word byte in the query,
    more than `WORD_QUERY_TERMS` (16) terms, a term past `WORD_QUERY_TERM_BYTES` (256).
  - **Each term's key** is the byte of its rarest code point (the last byte past ASCII: a lead byte names only a
    block) and its other case under `ignore_case`, by a table of byte frequencies in source text that orders only
    speed; the rarest key is the anchor's. Allocates nothing; any thread.
- Hit testing: `offset_at(paragraph, text, point)` (the nearest caret position, at a grapheme boundary of the text the paragraph was laid out from), `caret_rectangle(paragraph, offset)`, `line_of(paragraph, offset)`, `cluster_at(paragraph, text, point, &begin, &end)` (the grapheme under the point, or false), `range_rectangles(paragraph, text, begin, end, out, capacity)` (a byte range's pieces, snapped to grapheme stops, the count needed answered by snprintf's rule; one a line on today's logical-order layout, several where visual runs split a line; a line covered by its hard break alone a piece of no width).
- Quads: `NO_PAGE`, `glyph_quad_t { rectangle, page, uv_minimum, uv_maximum, color }` (`color`: the page is a color
  page, premultiplied RGBA, drawn in its own colors at the text's opacity; a color glyph is fitted to its style - the
  face's 😀 ink as tall as the style's ascent plus descent, centred - in its quad and its advance alike), `glyph_quad(context, glyph, pen,
  &quad)` (the pen at the baseline, snapped; three sub-pixel phases below 32 px, one for a pixel font),
  `glyph_quads(context, glyphs, count, pen, quads) -> drawn` (a run under one lock), `icon_quad(context, figure_set,
  index, pixel_size, position, &quad)` (the square, unturned icon in one entry; `ui::add_icon` draws any, through the
  same rasteriser and under the same key for this one). **A glyph the atlas was refused room for** - a
  page, a shelf, an entry, a color glyph's pixels - is not drawn that frame: the quad answers false (`NO_PAGE`), it is
  said and counted, nothing of it is kept, and the next frame asks again. A refused glyph-map key leaves the entry
  drawn and unkeyed until eviction takes it.
- The atlas: `begin_frame(context)` / `end_frame(context)` (a consumer holds a frame from its first quad to its
  draw), `compact(context)` (between frames, false while one is open; under pressure evicts the entries untouched
  for `ATLAS_EVICTION_FRAMES` calls and repacks, each set of pages on its own; **a repack refused its room** leaves every
  page and entry as it was, said, and is owed to the next compaction), `atlas_page_size`, `atlas_page_count`,
  `atlas_page(context, page, &version)`, `atlas_color_page_count`, `atlas_color_page(context, page, &version)` (page_size
  squared times 4 bytes, premultiplied RGBA; none until the first color glyph). The keyed seam for path masks (`_atlas_find` / `_atlas_insert`) and the solver's seam (`_shape_text` /
  `_break_lines`) are in `pyco_base/src/internal.h`.
- Editing, the buffer: `line_ending_t { line_feed, carriage_return_line_feed }`, `detect_line_ending(text)`;
  `piece_t` / `piece_node_t` / `buffer_t` (a piece table: the original plus an append-only add buffer, the pieces in
  a red-black tree over arrays keyed by byte offset and augmented with line feeds); `buffer_set(&buffer, text,
  allocator, copy)` (copy for anything that may change behind it, false borrows an immutable original),
  `buffer_free`, `buffer_clear` (allocates nothing, so is never refused), `buffer_insert(&buffer, offset, text)`,
  `buffer_erase(&buffer, begin, end) -> bool`, `buffer_replace(&buffer, begin, end, text)` (one edit and one journal
  record), `buffer_normalise(&buffer, ending)` - each writer answers false, the buffer untouched,
  past `BUFFER_MAXIMUM_LENGTH` (2^32 - 2 bytes) **or when its room is refused** (everything an
  edit needs - the pieces, the add buffer, the feeds, the journal - is reserved before it changes anything, and the
  refusal is said by `error()`) - `buffer_length`, `buffer_line_count`, `buffer_line_offset(buffer, line)`,
  `buffer_line_of(buffer, offset)`, `buffer_read(buffer, begin, end, bytes, capacity)`, `buffer_text(buffer, begin,
  end, allocator)`, `buffer_line(buffer, line, allocator)` (a refused copy is a **null text**, `{}`, told apart from an
  empty range's `""`, and said), `buffer_at(buffer, offset)`; `buffer_cursor_t`,
  `buffer_chunks(buffer, begin, end)` / `buffer_next_chunk(&cursor, &chunk)` (the pieces of a range without
  copying); `find_options_t { ignore_case, whole_word, backwards, to }` (`to`: where a match may end at most, 0 = the end - the bound on the work of a search spread over frames), `buffer_find(buffer, needle, from, options,
  &at)`; **new**: `find(text, needle, from, options, &at)`, the same rules and options over a plain string the caller
  holds. Both find the places a match can begin through the needle's rarest byte, sixteen bytes at a time - `buffer_find`
  a chunk at a time where the pieces lie - never a byte past the text. The version never goes backwards, a set included.
- Editing, the edit journal: `edit_record_t { offset, removed_length, inserted_length, line,
  removed_lines, inserted_lines, version }`, `buffer_edits_since(buffer, watermark, &records, &count)` (false: the
  watermark has fallen off what is kept - more than `EDIT_JOURNAL_ENTRIES` edits, or a set / clear - and the consumer
  resynchronises; the records are valid until the next edit); `map_side_t { before, after }`, `map_offset(records,
  count, offset, side)`, `map_line(records, count, line)`, `map_range(records, count, &begin, &end)` (false: the range
  was removed). Every insert and erase leaves one record and undo and redo journal through them, so a breakpoint, a
  find match, a squiggle and a highlighter's line states are *moved* by what happened rather than re-derived.
  **New**: `edit_span(records, count, old_length, new_length, &span) -> bool`, `edit_span_t { old_begin, old_end,
  new_begin, new_end }`: the records as the one change they make, so the old text with its span replaced by the new
  text's is the new text (an LSP client's `didChange`); no records answer an empty span, and records that do not chain
  are refused.
- Editing, the editor: `caret_t { anchor, head, desired_x }`, `filter_t { accept(user_data, inserted, &replacement,
  scratch) -> filter_answer_t, user_data }` (scratch is the thread's temporary allocator; `filter_answer_t { accepted,
  declined, refused }` - `refused` is the filter's room refused, and the command is refused whole), `editor_options_t { single_line, read_only,
  maximum_length, filter, line_ending, undo_coalesce_interval, undo_limit, indent, comment, auto_indent, pairs }`
  (`auto_indent` carries a line's indentation onto the next and opens a bracket into the shape every editor
  makes; `pairs` is openers and closers alternating - an opener writes its closer, an opener over a selection wraps
  it, Backspace between the two takes both, and the closer typed over one *the rule wrote* steps past it), `undo_kind_t`,
  `undo_edit_t` / `undo_transaction_t` (with `set`, the set it was made for) / `undo_t`, `composition_t`,
  `caret_set_t { index, generation }` (one view's carets, preedit and closers, attached to an editor; a handle
  by the anchor's rule, its generation from one counter for the whole process, so a stale one and another editor's are
  refused; `= {}` is no set), `editor_t` (the buffer, the undo and the options every view shares; the sets are its own);
  `edit_command_t` (insert, delete,
  every motion with its `select_` twin, `select_all` / `_word` / `_line`, the caret commands, undo / redo, cut /
  copy / paste, `paste_text` (`arguments.text`: what a paste inserts from somewhere that is not the clipboard - a drag
  let go on the text; `paste` is that function after the clipboard has been read), transpose, indent / outdent /
  toggle_comment, and the code editor's own: move_lines_up /
  move_lines_down, duplicate, delete_to_line_begin / delete_to_line_end, join_lines), `line_layout_t { line(user_data,
  line, &text), user_data }`,
  `edit_arguments_t { text, page_lines, layout, time }`; `editor_init(&editor, allocator, options = {})`,
  `editor_free` (every set with it), `attach_carets(&editor) -> set` (one caret at the start) / `detach_carets` /
  `carets_attached`, `carets_version(editor, set)` (moves for the set's own consumed commands and for another set's edit
  that moved one of its carets or its preedit; `buffer.version` is the text's), `carets_placed_version(editor, set)`
  (moves only when the set's carets were put somewhere - its own command, or the app placing them - never for another
  set's edit that carried them: what a view reveals on), `editor_set_options` (options are not a version: a field applies the caller's every frame, and a
  version that moved for it is a caret that never blinks), `editor_set_text(&editor, text, copy = true)` (a field
  copies, because its caller's array may change behind the buffer; a large immutable original - a file a code editor
  opened - is borrowed, which is what a piece table is for, and the caller keeps those bytes until the next set_text
  or `editor_free`; every set back to one caret at the start; false, the editor as it was, past `BUFFER_MAXIMUM_LENGTH`),
  `editor_text`, `apply(&editor, set, command, arguments = {}) -> consumed` (for an attached set, with no default; every
  other set is moved through what the command wrote before it returns - a selection's ends on opposite sides, a bare
  caret `before` - then sorted and merged and its closers cleared; undo is the editor's: for the set that made the step
  its carets come back exactly, for any other set, a step made for none or one made for a detached set the acting set
  collapses at the change), `editor_caret_count(editor, set)` / `editor_caret(editor, set, index)` / `editor_set_carets`
  / `editor_set_selection` / `editor_has_selection` / `editor_selected_text` (each with the set),
  `editor_undo_mark` / `editor_revert_to(&editor, set, mark)` / `editor_can_undo` /
  `editor_can_redo`, `editor_group_begin` / `editor_group_end` (several applies as one step back, nested groups folded
  into the outer one and an empty group recording nothing),
  `editor_replace(&editor, set, begin, end, text)` (an edit from something that is not the person, made for `set` -
  the maker its undo records, `{}` for none: every set's carets are **mapped** through it rather than placed at it, so an agent editing line 400 leaves a caret on line 12 where it is;
  refused on a read-only editor and refused rather than truncated when `maximum_length` has no room, since cutting an
  agent's text silently is worse than declining it; nothing coalesces onto it), `set_composition -> bool` /
  `commit_composition -> bool` / `clear_composition` / `editor_composition(editor, set)` (the preedit is the set's; a
  refused set keeps the preedit it had, a refused commit keeps the preedit and the text),
  `editor_line_text(editor, set, line, allocator, &composition_begin, &composition_end)`.
- **A command is whole with its undo, or not made**: every command `apply` runs, `editor_replace`,
  `editor_apply_diff`, `proposal_apply` and an undo step reserve all they need - the buffer's room, the history's,
  the settle's workspace (`editor_t::_settle`) and the batch's records - before they write, so a refused allocation
  answers false, says so, and leaves the text, the history, every set's carets and every mark as they were. A cut
  deletes before it writes the clipboard, so a refused cut is never a copy. The readers - `editor_text`,
  `editor_selected_text`, `editor_line_text` - answer a null text, as `buffer_text` does. **A bridge refused room is
  ended**: the live map is every bridge's, so a fold refused part way ends every bridge, said, and the edit stands. A
  line the cache was refused room for answers null, as one past its end does, and is built when it is next asked; a
  cache refused its room at `line_cache_init` lays out nothing. `highlighter_ensure` stops its walk at a refused room,
  said, and the next call goes on from there.
- Proposals, an edit written against a version that has moved (see text.md "Proposals"):
  `proposed_edit_t { begin, end, text, expected, anchored }`, `proposal_status_t { applicable, moved, conflicted,
  unreachable, refused }` (`refused`: the room to rebase was refused, said, and every hunk is as the caller
  wrote it - never the status an earlier rebase left), `proposal_conflict_t { none, edited, removed, missing, ambiguous, overlapping }`,
  `proposal_t { version, edits, status, conflicted_index, conflict, rebased }`;
  `proposal_rebase(buffer, &proposal) -> status`, `proposal_apply(&editor, set, proposal) -> applied` (one command:
  one undo step made for `set`, `{}` for no view, and one move of every set).
  A diagnostic maps and hopes; a proposal maps and **verifies** - *a mapped position says where the text went, it
  does not say the text is still what it was*, and a decoration needs only the first while anything that writes needs
  both. A **positioned** hunk goes through the edit journal (`map_range`, the pass an anchor and a fold take) and is
  then checked against `expected`; an **anchored** hunk carries no offsets and is *located* by `expected`, which must
  occur exactly once, because that is how every agent tool addresses an edit. When the journal no longer reaches the
  proposal's version a positioned hunk carrying `expected` falls back to being located the same way, so `unreachable`
  means only that a hunk gave nothing to find it by. `rebased` is required by the apply and the version alone cannot
  stand in for it: a proposal written against the version the buffer is already at carries a matching version by
  construction, which is exactly where verification is the only check there is. Applying is one undo step, last hunk
  first, all or nothing - per-hunk accept is one-hunk proposals. Nothing here knows what an agent is: a formatter's
  output, a refactoring, a patch and a language server's edit are the same shape.
- Conflict regions (for git's conflict buttons): `conflicts(text, conflict_options_t { marker_size }, out,
  capacity, &scan) -> bool` answers `conflict_region_t { begin, end, ours, base, theirs, ours_marker, base_marker,
  theirs_marker, end_marker, ours_label, base_label, theirs_label, has_base }` in bytes, written up to `capacity` and
  every one counted in `conflict_scan_t { count, damaged, damaged_at }`. A marker line is `git diff --check`'s:
  exactly `marker_size` (CONFLICT_MARKER_SIZE, 7) copies at a line's start, then white space or the line's end.
  Outside a region only `<` counts. A marker out of order inside one, or a region never closed, stops the scan as
  damage, the regions before it answered: never guessed. One pass, no allocation, any thread.
  `conflict_resolution(text, region, conflict_choice_t { ours, theirs, ours_then_theirs, theirs_then_ours }, out)
  -> count` writes at most CONFLICT_RESOLUTION_HUNKS proposal hunks: deletions and at most one move, every removed
  byte an `expected`, the kept side in none, so `proposal_rebase` and `proposal_apply` resolve it as one undo step.
- Editing, the keymap and the view: `binding_t { key, modifiers, command }`, `keymap_t { bindings, count }`,
  `default_keymap(multi_line = false)`, `lookup(keymap, key, modifiers)` (a chord with no binding is not consumed
  and routes onward); `span_provider_t`, `token_provider_t` (the highlighter's seam: a line's tokens are built with
  its paragraph, keyed by the same version, and never rebuilt on a scroll), `line_cache_entry_t`, `line_cache_t`,
  `line_cache_init(&cache, allocator, limit = 0)`, `line_cache_free`, `line_cache_begin(&cache)`,
  `cached_line(&cache, context, editor, set, line, style, options, spans, tokens = {})` (one view's: its set's preedit),
  `cached_line_tokens(cache, line, &count)`, `cached_paragraph_text(cache, paragraph)`, `cached_row(&cache, context, editor, set, line, begin, end, last, style,
  options, tokens = {})` (a row of a long line), `cached_row_tokens(cache, line, begin, &count)`,
  `cached_long_line_tokens(cache, line, version, &count)`.
- Languages (see text.md "Languages"): `token_kind_t` (plain, keyword, type, function, variable,
  parameter, field, constant, number, string, escape, comment, documentation, operator_token, punctuation, bracket,
  preprocessor, attribute, label, error, and markup's heading, emphasis, strong, link, link_target, code, quote -
  what a markup language marks in prose, its marks themselves `punctuation`), `token_t { byte_begin, byte_end, kind }` (sorted, never overlapping; a byte
  no token covers is plain), `tokenize_t(user_data, line, entry_state, tokens, capacity, &count, states) -> exit state`
  (`states`: the highlighter's `state_table_t`, or null - `state_intern(table, bytes) -> id` and
  `state_bytes(table, id)`, what a lexer keeps of a line that does not fit in four bytes, exact, so equal states
  still mean the same; `state_table_clear` and `state_table_free` for a table of an app's own, `= {}` usable - its
  first intern takes the default allocator);
  `language_spec_t { keywords, types, functions, constants, line_comment, block_comment_open / _close,
  string_delimiters, string_escape, multi_line_strings, preprocessor, attribute_prefix, case_insensitive,
  string_forms, string_form_count, line_comment_alternate, line_comment_after_blank, block_comment_nests,
  block_comment_counted, variable_prefix }` (the last seven zero as before; **layout change**, at the
  end, so a spec filled in by position keeps its fields) with `language_string_t { open, close, escape, counted, flags }`
  and `STRING_MULTI_LINE` / `STRING_DOUBLED` / `STRING_SHORT`, configuration `SPEC_STRING_FORMS` (32),
  `SPEC_RUN_MAXIMUM` (255), `SPEC_COMMENT_DEPTH` (255) and `SPEC_SHORT_BYTES` (16), and
  `spec_tokenize(..., states = nullptr)` (the declarative scanner; the word tables are searched by bisection and must
  be sorted);
  `language_t { name, extensions, tokenize, tokenize_user_data, line_comment, block_comment_open / _close, pairs,
  brackets, indent, completion_triggers, signature_triggers, auto_indent, fold_by_indentation, aliases }`,
  `language_plain()` / `language_psl()` / `language_pdoc()`, `language_for_path(path, languages, count)`,
  `language_named(string_t name, languages, count)` (by `name` or an alias - a markdown fence's info string,
  a byte range of the document read to its length - ASCII letters folded, the caller's list first; plain on a miss,
  past `LANGUAGE_NAME_MAXIMUM` (never a cut prefix) and for a range holding a zero byte).
- What a lexer is built from (an app's real lexer is made of what pyco base's are): `is_digit`,
  `is_identifier_start` (a-z A-Z _ and any byte past ASCII), `is_identifier_byte`, `is_line_space` (space, tab,
  `\r`) - constexpr; `word_table_contains(table, count, word, case_insensitive = false)` by bisection and
  `word_table_sorted(table, count, case_insensitive = false)`, what an app asserts of its own tables once;
  `token_writer_t { tokens, capacity, count, full }` (`= {}` a full writer) and `token_write(&writer, begin, end, kind)`
  - in order, never overlapping, plain past the capacity.
- The highlighter: `highlighter_t`, `highlighter_init(&highlighter, allocator, language) -> bool` (false, nothing held,
  when its state table's room is refused), `highlighter_free`,
  `highlighter_set_language` (drops every state), `highlighter_ensure(&highlighter, buffer, line, budget = 0)`
  (splices the per-line states through the edit journal, advances the frontier by at most `budget` lines and stops
  as soon as the chain rejoins; false when `line` is not chained yet), `highlighter_tokens(highlighter, line,
  line_text, tokens, capacity, &count)`.
- Config: `text::MAXIMUM_CONTEXTS` (4), `MAXIMUM_FACES` (128), `ATLAS_EVICTION_FRAMES` (600; a face is drawn at any
  number of sizes), `MAXIMUM_CARETS` (1024), `UNDO_COALESCE_INTERVAL` (0.7 s), `UNDO_LIMIT` (8 MB), `LINE_CACHE_ENTRIES` (256),
  `MAXIMUM_SPANS_PER_LINE` (256), `BUFFER_FEED_SCAN_LIMIT` (64), `EDIT_JOURNAL_ENTRIES` (4096),
  `HIGHLIGHT_BUDGET_LINES` (20 000), `TOKENIZE_LINE_BYTES` (20 000).

## audio

See `audio.md` for the model.

- Context: `description_t { sample_rate, channels, distance_scale, headless, allocator }`,
  `create(description = {}) -> context_t`, `destroy(mixer)`, `is_valid(mixer)`. Every other
  function takes the mixer first (omitted below). `update(mixer)` (called by every iteration of application's loop),
  `set_master_volume` / `master_volume`, `sample_rate()`, `channels()`.
- Sounds: `sound_description_t { path | data+data_size | raw, stream, label }`, `make_sound`,
  `load_sound(path)`, `destroy(sound)`, `is_valid(sound)`, `duration(sound)`.
  `raw_audio_t { samples, size, sample_rate, channels, format }`, `sample_format_t { float32, int16, uint8 }`.
- Decoding: `decoded_audio_t { samples, frame_count, channels, sample_rate, allocator }`,
  `decode(description, allocator, &out)` - the whole sound as interleaved float32 at the file's own rate
  and channels, through the decoder the mixer plays it with; false, one logged error and `out`
  untouched on a buffer that is no sound; worker-safe - and `free(&decoded)`.
- Playing: `play_description_t { sound, volume, pitch, pan, loops, fade_in, start_at,
  positional, position, bus, priority, paused }`, `play(description)`, `play(sound)`,
  `play_at(sound, world_position)`.
- Instances (`sound_instance_t`): `stop(instance, fade_out)`, `pause`, `resume`, `set_volume`,
  `set_pitch`, `set_pan`, `set_position`, `seek`, `is_playing`, `is_paused`, `elapsed`,
  `set_dsp(instance, function, user_data)`.
- Listener: `set_listener(position, forward, up)`.
- Buses (`bus_t`): `make_bus(name)`, `destroy(bus)`, `set_volume(bus, volume)` / `volume(bus)`,
  `pause(bus)`, `resume(bus)`, `stop(bus, fade_out)`, `set_dsp(bus, function, user_data)`.
- Music: `set_music(sound, crossfade, bus)`, `music()`.
- DSP: `set_dsp`'s function is a `dsp_function_t`, `void (*)(user_data, samples, frame_count, channels, sample_rate)` over
  interleaved float32 - it runs on the audio thread: no pyco base calls, no allocation.
- Headless: `render(out_samples, frame_count)` (interleaved float32).

## jobs

Worker threads with a bounded queue, wait groups, helping waits and main-thread delivery. See `docs/jobs.md`
for the model and which pyco base calls are worker-safe.

- `jobs::context_t`; `create(description_t { worker_count (0 -> cores - 1), name, allocator, temporary_arena_size,
  queue_capacity, main_queue_capacity })`, `destroy(jobs)` (executes what is queued, waits for jobs in flight,
  delivers the main-thread queue, joins), `is_valid`, `worker_count`.
- `job_t { function, user_data }` with `job_function_t = void (*)(void *user_data, uint32_t worker_index)`;
  `worker_index` is 1..`worker_count` on the context's workers, 0 on any other thread that executes its jobs.
- `wait_group_t` (caller-owned, `= {}` is done): `run(jobs, job, &group = nullptr)`, `run(jobs, jobs_array, count, &group)`
  (all or nothing; false + `error()` when the queue is full), `wait(jobs, &group)` (runs other jobs meanwhile),
  `is_done(&group)`, `pending(&group)`.
- `parallel_for(jobs, count, batch_size, range_function, user_data)` with
  `range_function_t = void (*)(void *user_data, uint32_t begin, uint32_t end, uint32_t worker_index)`; blocks, the
  caller works too.
- `run_on_main(jobs, job)` queues a job for `update(jobs)`, which every iteration of application's loop calls for every context,
  and which runs what was queued when it began: **a job queued from a main-thread job runs at the next iteration**,
  the loop turning for it, so one that hands on a chunk of work - or queues itself - never holds the main
  thread; `destroy` delivers until nothing is left. `main_pending(jobs)`.
- Config: `jobs::MAXIMUM_CONTEXTS`, `MAXIMUM_WORKERS`, `QUEUE_CAPACITY`, `MAIN_QUEUE_CAPACITY`, `WAIT_SPIN_ITERATIONS`,
  `WAIT_SLEEP_MICROSECONDS`.

## process

Running other programs (built for macOS): a context, one I/O thread a context, each child its own process
group. See `docs/process.md`.

- `process::context_t`; `create(description_t { allocator, name, maximum_processes }, bool *refused = nullptr)` (invalid
  + error(); `*refused` true only where its processes' pool was refused), `destroy(context)` (kills every
  group, reaps every child, joins the thread), `is_valid`.
- `process_t spawn(context, spawn_description_t { arguments, argument_count, environment, environment_count,
  replace_environment, path_as_given, directory, input, output, error, timeout }, int32_t *system_error = nullptr)`: the
  program found on the child's `PATH`, its absolute entries alone (empty and relative ones passed over and counted in the
  error); `"NAME=value"` over the app's environment (without `=` a removal) or, replaced, alone, applied in
  order - a later entry for a name replaces an earlier one; the child handed its `PATH`'s absolute entries alone, `PATH`
  removed when none is left - unless `path_as_given`, a terminal's;
  `stream_mode_t { null, inherit, pipe, merged }` (merged: error into wherever output goes); `output_bytes`, `input_bytes`
  (0 -> the config's); an invalid handle + `error()` and errno's name (`ENOENT`, `EACCES`, `ENOEXEC`,
  `EINVAL`, `EAGAIN`, and `ENOMEM` for a room of the context's allocator refused: nothing started) when it
  cannot be started.
- `char *find_program(allocator, program, int32_t *system_error = nullptr)`: the absolute path a program
  resolves to for this process - a name on our `PATH`'s absolute entries, with `PATHEXT` on Windows; a path made absolute
  against our working directory - allocated (length + 1); null + `error()` ("no `name` found on PATH; N empty or relative
  entries were not searched") and errno's name when none can be started.
- `exit_t { code, signal, timed_out, stalled }`; `exited(context, process, &result)`, `wait(context, process, seconds, &result)`
  (blocks: never on a jobs worker), `pid(context, process)` (its group's id too), `release(context, process)` (whatever
  of its group still runs is killed, after the child's exit too, and the child reaped: its zombie is held until then).
- Pipes: `stream_t { output, error }`; `read(context, process, stream, bytes, capacity)` (takes what has come,
  never blocks), `readable`, `at_end` (every writer gone and nothing waiting), `refused(context, process, stream)`
  (the thread had no room for its bytes and closed it there - at_end true, and no end of the child's output),
  `wait_output(context, process, seconds)` (bytes waiting or every piped stream at its end; never at the exit, which is
  wait's), `write(context, process, bytes, bool *refused_room = nullptr)` (copied, written by the thread; refused whole
  past `input_bytes`, and false with `*refused_room` for a refused room), `writing`, `close_input` (once what was
  written is taken). Memory follows what waits; at the bound the reading stops and the child blocks.
- Stopping: `signal_t { terminate, interrupt, hang_up, kill }`; `signal(context, process, kind)` (to the group,
  after the child's exit too; true when a living member took it, false when another waitpid took the exit),
  `stop(context, process, grace = 0)` (terminate now, kill whatever of the group lives at the grace's end; 0 ->
  `STOP_GRACE_SECONDS`; a second stop never lengthens it).
- `set_stall_limit(context, process, seconds)`: the group killed after `seconds` with no byte on any
  piped output, `exit_t::stalled` set; the clock restarts at every byte and stands still while a stream waits at its
  bound; 0 clears it; nothing for a child that has exited.
- The terminal: `spawn_description_t::terminal` and `terminal_size_t { columns, rows, width, height }` (a
  pseudo-terminal, the child's controlling one and all three streams: leave them null; read on `stream_t::output`, written
  through its line discipline); `resize(context, process, size)`; `close_input` refused on a terminal (its end-of-file
  character is written); `stop` hangs a terminal's child up first.
- Config: `process::MAXIMUM_CONTEXTS`, `MAXIMUM_PROCESSES`, `MAXIMUM_ARGUMENTS`, `OUTPUT_BUFFER_BYTES`, `INPUT_QUEUE_BYTES`,
  `PIPE_CHUNK_BYTES`, `STOP_GRACE_SECONDS`, `TERMINAL_COLUMNS`, `TERMINAL_ROWS`.

## shaders (`pyco_shaders.h`, `libpyco-shaders.a`)

See `shader-language.md`. Everything in `pyco::shaders`.

- `compile(compile_description_t{source, name, stage, target, entry_point, defines, define_count, allocator}) -> result_t`;
  `free(&result)`. `result_t{ok, entry_point_missing, text, text_length, entry_point, reflection, messages, cpp_uniforms}`.
- `reflection_t`: `uniform_blocks[]` (`name, slot, size, members[] {name, type, offset, size, array_stride}`),
  `textures[]` (`name, slot, texel`), `samplers[]` (`name, slot`), `storage_buffers[]` (`name, slot, readwrite, element, element_size, members[]`),
  `storage_textures[]` (`name, slot, readwrite, texel`), `inputs[]` (`name, location, type`), `outputs[]` (`name, target, type`),
  `uniform_buffer_slot_count`, `sampler_slot_count`, `storage_texture/buffer_slot_count` (read-only),
  `readwrite_storage_texture/buffer_slot_count`, `threadgroup_size[3]` (the counts `graphics::make_shader` /
  `make_compute_pipeline` need).
- Enums: `stage_t { vertex, fragment, compute }`, `target_t { msl, hlsl }`, `scalar_t { none, boolean, int32, uint32, float32, structure }`.
- The symbol table, filled when `program_description_t::symbols` asks:
  `symbols_t { symbols[], symbol_count, references[], reference_count }`;
  `symbol_t { kind, name, type, owner, parameters[], parameter_count, slot, offset, size, has_slot, has_offset, line, column }`
  with `symbol_kind_t { none, structure, member, swizzle, uniform_block, resource, shared, function, parameter, variable, constant, intrinsic }`;
  `symbol_reference_t { line, column, length, symbol, declaration }` - one per identifier the checker **resolved**,
  sorted by position, with `reference_at(symbols, line, column)` (both 1-based) as the lookup. A name is not a symbol:
  the table is asked about a position, so a word in a comment is answered with nothing and two members spelled alike
  are two answers. Produced even when the compile failed, so an editor's hover survives a half-typed file; not
  produced by `compile()`, which is one entry point rather than a module. `shaders::editor_provider` answers `hover`,
  `definition` and `signature` from it.
- Tools: `pyco-shaderc` (CLI), `pyco_add_shaders(target SHADERS ...)` (CMake), `pyco-shaders-tests`.
- Programs (one `.psl`, every entry point, one parse): `entry_point_t { stage, name, optional }`, `program_description_t { source,
  name, label, entry_points, entry_point_count (0 -> vertex_main / fragment_main / compute_main, whichever exist; listed
  ones must exist), defines, define_count, allocator, symbols }`, `compile_program(target, description) -> program_t { ok, target,
  label, entries (a result_t per entry point), entry_count, messages, symbols }` (any thread), `free(&program)`,
  `find_entry(program, stage, name = 0)`, `device_target(gpu, &target)`. Programs, sets and results are caller-owned
  values with a `free()`, not handles: nothing but the caller references them, so `find_entry` / `variant` return
  pointers into the value, valid until it is freed. `make_shader(gpu, program, vertex_entry = 0,
  fragment_entry = 0)` and `make_compute_pipeline(gpu, program, entry = 0)` create the graphics objects on the main
  thread; `make_shader(gpu, description, ...)` / `make_compute_pipeline(gpu, description, entry = 0)` compile for the
  device and create in one call. Compile on a worker and hand the program to the main thread with `jobs::run_on_main`
  (the `hot_reload_jobs` example); several kernels of one file are one program.
- The graphics-side artifact: `shader_description(program, vertex_entry = 0, fragment_entry = 0) ->
  graphics::shader_description_t` and `compute_pipeline_description(program, entry = 0)` - the same structs a generated
  header's `description()` / `compute_description()` return, so precompiled and runtime shaders meet `graphics::make_shader`
  / `graphics::reload` the same way. `reload(gpu, shader, program, ...)` / `reload(gpu, compute_pipeline, program, entry)`
  swap the code under the same handles (every pipeline made from the shader is rebuilt).
- Variants: `feature_t { name, value_count (0 -> boolean) }`, `variant_set_description_t { program, features, feature_count,
  filter, filter_user_data }`, `compile_variants(target, description, jobs = {}) -> variant_set_t { ok, features, programs
  (variant_count, variant_index order), compiled_count, messages }` (one job per variant on `jobs`, else the calling thread),
  `free(&set)`, `variant(set, values)`, `variant_count / variant_index / variant_values / variant_defines`. Config:
  `shaders::MAXIMUM_FEATURES`, `MAXIMUM_FEATURE_VALUES`, `MAXIMUM_VARIANTS` (4,096: `variant_count` and `variant_index`
  answer 0 past it, and `compile_variants` refuses with "compile_variants: more than 4096 variants").
- Generated headers (`pyco-shaderc --header`, `pyco_add_shaders`) contain the MSL / HLSL text, `*_ENTRY_POINT`,
  `description()` / `compute_description()`, the padded C++ uniform structs with `*_SLOT` constants, and
  `VERTEX_REFLECTION` / `FRAGMENT_REFLECTION` / `COMPUTE_REFLECTION` (`reflection_t` as data). They include
  `pyco_shaders.h` for the types only; no link against `libpyco-shaders` is needed.

## svg (`pyco_svg.h`, `libpyco-svg.a`)

SVG text in, `shapes::figure_t` out. A strict subset; anything outside it is a hard error
with a line and column. Full notes in `svg.md`.

- `description_t { source, length (0 -> strlen), name (diagnostics), allocator }`.
- `result_t { ok, figure, messages, _arena }` - `messages` is never null and holds
  `name:line:column: error: ...` one per line. On failure the figure is empty: whole or
  not at all.
- `parse(description)`, `load(path, allocator = 0)`, `free(&result)`.
- `pyco-svgc` is the CLI over it: `--header <out.h>`, `--namespace <name>`,
  `--list <file> [--root <dir>]` (names one per line, `#` comments), `--check`, `--png <dir>`,
  `--sheet <file.png>`, `--size N`, `--columns N`. **What it is handed**:
  - **A list line is a name inside the root, read through no link.** The root is `--root`, or the list's own folder.
    A line must be relative, with no `..` and no empty part (a drive or a `\..\` refused too), or it is refused, said
    with its line number, and nothing is read for it. Its `<line>.svg` is then read by `filesystem::read_beneath`:
a link on the way, a FIFO or a folder is refused and said the same way, and a list line is never
    walked. Every line is kept: no count drops one. A file or folder named on the command line is the developer's own
    word, read as given.
  - **`--size` and `--columns`:** `--size` is a whole number from 1 to 4096, and `--columns` one of at least 1.
  - **A sheet whose side would pass 16384** (a texture's side every SDL_GPU backend guarantees) is refused, said, and
    not written.
  - **A PNG that could not be written** is said and counted.
  - **pyco-sheetc:** its `imagePath` asks the same rule and is read the same way, beneath the XML's folder through no
    link; its `--size` the same bound. Its `--tile`,
    `--spacing` and `--margin` are whole numbers up to 16384.

  **Outside bytes**: an icon's name - any byte but
  `/` and NUL - is written into NAMES through the tools' literal writer (`tools/generated_text.h`) and reads back
  exactly; two names that make one identifier (`arrow-up`, `arrow_up`) and a namespace that is no C++ identifier are
  refused, said; a folder is walked by pyco base's own walk, so a symbolic link in it - to a folder or a file - is not
  followed, and said with its count.

## tests

- `pyco-shaders-tests` - the shader compiler (golden files, Metal compile, diagnostics, pixel test).
- `pyco-base-tests` - headless: log sinks, random, tracking allocator, filesystem, path helpers, watcher,
  threads, jobs and processes (whose children are `pyco-process-child`, built with it). Every allocation runs through a tracking allocator; a leak fails the run. Build it with the
  `tsan` preset for a ThreadSanitizer run (`docs/building.md`).
- `pyco-nodes-benchmark` - what the nodes module's doors cost on synthetic trees: `--quick`, `--rows N`;
  judged at the release preset, run alone.
- `pyco-ui-tests` - the ui's golden pages on the software and the gpu backend: `--update` rewrites the goldens,
  `--software` / `--gpu` run one backend, and `--page <name>` runs one page (its golden name, or the name before a
  scale suffix) - with `--update`, that page is recorded and no other golden is touched. A page with no golden yet
  writes its picture where a failure's goes (`<page>.<backend>.actual.png`), so a first recording is looked at
  before it is made.

## pyco_sdl.h (escape hatches)

All take the owning context / window: `application::sdl_window(window)`, `graphics::sdl_device(gpu)`,
`sdl_command_buffer(gpu)`, `sdl_render_pass(gpu)`, `sdl_compute_pass(gpu)`, `sdl_texture(gpu, texture)`,
`sdl_buffer(gpu, buffer)`, `filesystem::sdl_stream(file)`, `audio::sdl_mixer(mixer)`, `sdl_track(mixer, instance)`,
`sdl_audio(mixer, sound)`, `sdl_group(mixer, bus)`.

`application::sdl_window()`, `graphics::sdl_device()`, `graphics::sdl_command_buffer()`,
`graphics::sdl_render_pass()`, `graphics::sdl_texture(texture)`, `graphics::sdl_buffer(buffer)`,
`graphics::sdl_texture_format(format)`, `audio::sdl_mixer()`, `audio::sdl_track(instance)`,
`audio::sdl_audio(sound)`, `audio::sdl_group(bus)`.
