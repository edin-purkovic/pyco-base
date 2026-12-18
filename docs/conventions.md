# Conventions

The rules are few but strict. They exist so that every part of the codebase reads the same
way and so that memory and lifetimes are always visible.

## Language subset

Allowed:
- `struct`s with public data only.
- Free functions. Default arguments. Overloads that differ by handle type
  (`graphics::destroy(buffer_t)`, `graphics::destroy(texture_t)`, `audio::stop(sound_instance_t)`,
  `audio::stop(bus_t)`).
- Templates for containers and pools (`list_t<T>`, `map_t<K,V>`, `pool_t<T>`),
  restricted to trivially-copyable `T`. Nothing clever.
- `constexpr` functions and constants. `static_assert`.
- `enum class` with an explicit `uint32_t` underlying type (see below).
- C++20 designated initialisers: `graphics::make_buffer({ .usage = ..., .size = ... })`.
- References for "non-null, not retained" parameters (`const description_t& description`),
  pointers for "written to" or "may be null" parameters, handles for resources.
- Operator overloading - with one exception only: the math value types (`vector2_t`,
  `vector3_t`, `vector4_t`, `quaternion_t`, `matrix4_t`, `color_t`) define `+ - * /`, the
  compound forms, unary `-` and `== !=`, so `position + velocity * delta_time` reads as
  math. Every operator is a thin wrapper over the named function (`vector3_add`, ...),
  which stays available. Nothing else overloads operators.

Not allowed:
- Classes, member functions, inheritance, virtual functions.
- Constructors, destructors, RAII, smart pointers, lambdas.
- Exceptions, RTTI, `dynamic_cast`, STL containers / strings / iostreams.
- Macros for configuration or constants. Macros are only used where the preprocessor is
  genuinely required: `PYCO_ASSERT` (needs `#expression`, `__FILE__`, `__LINE__`),
  `PYCO_COUNT_OF`, `PYCO_UNUSED`, compiler-attribute wrappers.

## Namespaces instead of prefixes

Everything lives in `namespace pyco`; each module is a nested namespace:
`pyco::application`, `pyco::filesystem`, `pyco::document`, `pyco::nodes`, `pyco::diagram`,
`pyco::shapes`, `pyco::text`, `pyco::graphics`, `pyco::ui` (with `pyco::ui::game`),
`pyco::audio`, `pyco::jobs`, and in their own libraries `pyco::shaders` and `pyco::svg`. Core
things (types, allocators, containers, math, image, log) sit directly in `pyco`.

There is no `pyco_` prefix: the namespace is the collision protection. Tools either qualify
(`pyco::graphics::make_buffer`) or write `using namespace pyco;` and then
`graphics::make_buffer`, `audio::play`, `list_t<int32_t>`. Only macros are prefixed,
because macros cannot be namespaced (`PYCO_*`).

Module-local types drop the module from their name: it is `graphics::buffer_description_t`,
not `graphics::graphics_buffer_description_t`. The init descriptor of every module is just
`description_t` (`application::description_t`, `audio::description_t`).

## Enums

Every enum is `enum class name_t : uint32_t`. Strongly typed: a `load_action_t` cannot be
passed where a `filter_t` is expected, and no enumerator leaks into the enclosing scope.

- Enumerators are lowercase: `load_action_t::clear`, `texture_format_t::rgba8`,
  `key_t::escape`, `mouse_button_t::left`.
- Value 0 is always a valid, sensible default (see "Zero is valid"): `filter_t::linear`,
  `wrap_t::repeat`, `compare_t::unset`, `texture_format_t::none`, `key_t::none`.
- Sets of flags that are combined with `|` are **not** enums - they are `constexpr uint32_t`
  constants (`TEXTURE_USAGE_SAMPLED | TEXTURE_USAGE_COLOR_TARGET`, `MODIFIER_SHIFT`,
  `SHADER_FORMAT_SPIRV`) held in a `uint32_t`. Bit-twiddling an `enum class` would need
  operator overloads for every type, which is exactly the noise strong typing should remove.
- Casting to the underlying type is explicit and rare (`(uint32_t)key` to index a table).

## Zero is valid

Every struct must be fully usable after `foo_t foo = {};`. Consequences:
- Enum value 0 is the default.
- `texture_format_t::none` reads as "unused" or "auto" depending on context.
- A zero `handle_t` is invalid (generation 0 is reserved). That includes contexts and windows:
  `graphics::context_t gpu = {};` is a well-defined invalid device.
- Containers with a null allocator pick the default allocator on first growth.
- Free slots in pools are zeroed. Code may rely on "pointer is null == slot is free".
- `audio::play_description_t::volume == 0` means "default 1.0"; runtime setters take literal values.

## Memory

- Anything that allocates takes an `allocator_t*`. There are no hidden allocations.
- `allocator_default()` - malloc/free. `allocator_temporary()` - per-frame arena, never
  freed by the caller, rewound by every iteration of application's loop (`poll()`, `run`). `arena_t` - build your own.
- `free` may receive `size == 0` when the caller doesn't know it.
- Pass `old_size` to `reallocate` so arena-backed allocators can copy correctly.

## Naming

| kind          | style                          | example |
|---------------|--------------------------------|---------|
| namespace     | `pyco::module`              | `pyco::graphics` |
| type          | `snake_t`                      | `buffer_description_t` |
| function      | `module::verb_object()`        | `graphics::make_buffer()`, `list_push()` |
| constant      | `UPPER`                        | `graphics::MAXIMUM_COLOR_TARGETS`, `PI` |
| enum          | `enum class name_t`, lowercase enumerators | `load_action_t::clear` |
| flags         | `UPPER` constants in a `uint32_t` | `TEXTURE_USAGE_SAMPLED` |
| macro         | `PYCO_UPPER`                | `PYCO_ASSERT` |
| internal      | leading underscore             | `graphics::_device()`, `_texture_slot()`, member `_pending` |
| callback context | `void *user_data`           | `job_function_t(void *user_data, ...)` |

The leading underscore marks anything that is not part of the public surface: file-local
helpers, private members of public structs (`thread_t::_sdl`), generated shader identifiers
and one-off temporaries. Keep such names inside a namespace (`pyco`, or an anonymous one
in examples and tools): C++ reserves `_lowercase` names in the global namespace only, so
that is the one place the convention would collide with the standard. The convention was
switched from a trailing to a leading underscore early on and the whole tree,
including the shader emitter's generated names (`_stage_in`, `_vertex_main`, `_pad_N`),
was converted the day after. Callback context pointers are named `user_data`.

Only long-term, high-quality, industry-grade solutions go in. No quick fixes, hacks,
workarounds or short-term patches - if the proper solution is larger, that is the one to
build (or to plan), never the smaller one "for now". Fix causes, not symptoms.

Every `if` / `else` / `for` / `while` body is braced, including single statements and `else`
arms; there are no one-line braceless bodies anywhere (`.clang-format` has `InsertBraces: true`
and adds them, but write them yourself).

Descriptor structs are `*_description_t` and are passed by const reference. Handles are
wrapped in a one-field struct per resource type (`buffer_t { handle_t handle; }`) so the
compiler catches a texture passed where a buffer is expected - and so overloads like
`destroy(gpu, buffer_t)` / `destroy(gpu, texture_t)` work.

### Contexts, not singletons

Systems are values too: `graphics::context_t` (a device), `audio::context_t` (a mixer),
`ui::context_t` (a ui context bound to one window), `text::context_t` (faces and an atlas,
shared by the ui contexts of a group), `jobs::context_t` (a worker pool) and
`application::window_t`. They are
created by `create()` / `make_window()`, destroyed by `destroy()`, and passed **first** to
every function of their module: `graphics::make_buffer(gpu, {...})`,
`audio::play(mixer, beep)`, `application::key_down(window, key_t::w)`. Only `application`
itself is process-wide (SDL, the event pump, time), because SDL is.

A context's slot index is stamped into the top `HANDLE_CONTEXT_BITS` of every handle it
hands out, so a buffer from one device used with another fails its generation check and
reports "invalid handle" instead of indexing the wrong pool. Name the variables short and
consistently: `gpu`, `mixer`, `panel`, `window`.

### Full words, always

Identifiers are written out. Long is fine; unclear is not.

- `context`, not `ctx`. `description`, not `desc`. `command_buffer`, not `cmd`.
  `allocator`, not `alloc`. `length`/`capacity`, not `len`/`cap`. `format`, not `fmt`.
  `graphics`, not `gfx`. `application`, not `app`. `vector3`, not `vec3`. `matrix4`, not
  `mat4`. `minimum`/`maximum`, not `min`/`max`. `sampler_count`, not `num_samplers`.
- Loop counters are named after what they count: `slot_index`, `byte_index`,
  `event_index`, `column`, `row` - never `i`, `j`, `k`.
- Function parameters have real names: `first`/`second` for symmetric binary operations,
  `vector`, `factor`, `amount`, `handle`, `pool`, `list`, `map`.

Allowed exceptions, because they *are* the full name in their domain:

- Coordinates and components: `x y z w`, `r g b a`, `u v`, and their products in math
  (`xx`, `xy`, ...). Grid loops may use `x` / `y` / `z` as counters. Key names in
  `application::key_t` are the key caps (`key_t::a`, `key_t::f5`).
- The standard integer and size types (`uint32_t`, `int64_t`, `size_t`, `ptrdiff_t`, ...)
  and pyco base's `float32_t` / `float64_t`.
- Acronyms and proper names: `dpi`, `png`, `gpu`, `ui`, `sdl`, `msl`, `spirv`, `dxil`, `svg`.
- Third-party identifiers are used as-is (`SDL_GPUBuffer`, `stbtt_fontinfo`). C interfaces are
  wrapped, not copied: `int main(int argument_count, char** arguments)`.

## Formatting

`.clang-format` at the repository root is the authority; format on save. In words:
Allman braces (`{` on its own line, also for functions and namespaces), 4-space indent,
namespaces indent their contents, pointer star binds to the name (`char *name`), no
column limit (a long line is a long line), short functions may stay on one line, an `if`
body always goes on its own line, `case` labels are not indented, includes are never
re-sorted (their order is deliberate), and closing braces of non-trivial namespaces get a
`// namespace x` comment.

```cpp
namespace pyco
{
    namespace graphics
    {
        struct buffer_description_t
        {
            uint32_t usage;
            uint32_t size;
        };

        bool is_valid(buffer_t buffer) { return _buffer_slot(buffer) != nullptr; }
    } // namespace graphics
} // namespace pyco
```

## Error handling

Functions that can fail return `bool` or an invalid handle and set a message retrievable
via `error()`. The message is also logged. `PYCO_ASSERT` is for programmer errors
(calling `graphics::draw()` outside a pass), never for runtime conditions.

## Files

- Public API lives in `pyco_base.h` only. Implementation may be split freely under `src/`.
- `src/internal.h` is the only header shared between implementation files.
