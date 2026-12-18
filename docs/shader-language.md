# The pyco base shader language

pyco base shaders are written once in a small, HLSL-flavoured language (`.psl` files) and
compiled by `libpyco-shaders.a` (`namespace pyco::shaders`) to **MSL** for Metal
and **HLSL** for D3D12 (compiled to DXBC at runtime by the `d3dcompiler_47` that ships
with Windows). SPIR-V is planned. One file
holds both stages; the compiler is invoked per stage and per target and only emits what
the entry point reaches.

The language is a strict subset: anything outside it is rejected with a
`file:line:column: error:` diagnostic, nothing is silently miscompiled. There are **no
implicit conversions** (`1` is an `int`, `1.0` a `float`, `1u` a `uint`; write
`float(x)`), no overloading, no recursion, no method calls, no pointers.

```hlsl
uniform camera
{
    float4x4 view_projection;
    float3 eye;
    float time;
} @uniform(0);

texture2d_t albedo @texture(0);
sampler_t linear_sampler @sampler(0);

struct vertex_input_t
{
    float3 position @location(0);
    float2 uv @location(1);
};

struct vertex_output_t
{
    float4 position @position;
    float2 uv;
};

vertex_output_t vertex_main(vertex_input_t input)
{
    vertex_output_t output;
    output.position = view_projection * float4(input.position, 1.0);
    output.uv = input.uv;
    return output;
}

float4 fragment_main(vertex_output_t input) @target(0)
{
    return sample(albedo, linear_sampler, input.uv);
}
```

## Types

| kind        | names                                                       |
|-------------|-------------------------------------------------------------|
| scalars     | `bool`, `int` (32-bit), `uint`, `float`                     |
| vectors     | `bool2..4`, `int2..4`, `uint2..4`, `float2..4`              |
| matrices    | `float2x2`, `float3x3`, `float4x4` (square only)            |
| resources   | `texture2d_t`, `texture2d_array_t`, `texturecube_t`, `texture3d_t` (each optionally templated with the texel type: `<float4>` is the default spelled out, `<int4>` / `<uint4>` declare an integer texture, read with `load` only; a cube map cannot be integer), `depth_texture2d_t`, `depth_texture2d_array_t`, `depth_texturecube_t`, `sampler_t`, `compare_sampler_t`, `storage_buffer_t<T>`, `readwrite_storage_buffer_t<T>`, `[readwrite_]storage_texture2d_t<T>`, `[readwrite_]storage_texture2d_array_t<T>`, `[readwrite_]storage_texture3d_t<T>` (globals and function parameters only; the HLSL spellings `Texture2D` / `SamplerState` are rejected with a hint) |
| aggregates  | `struct`, fixed-size arrays `T name[N]` (no arrays of arrays, no array parameters) |

Literals: `12`, `0x1F` (`int`), `3u` (`uint`), `1.0`, `.5`, `1e-3`, `2f` (`float`),
`true` / `false`. Integer literals must fit their type.

Constructors are the only conversions:
- `float(i)`, `int(f)`, `uint(b)`: scalar to scalar.
- `float3(x)`: splat. `float3(int3_value)`: component-wise conversion.
- `float4(v3, 1.0)`, `float3(x, y, z)`: from components of the **same** scalar type.
- `float4x4(c0, c1, c2, c3)`: from **column** vectors. `float3x3(s0, ... s8)`: nine
  scalars in column-major order.
- Structs and arrays have no constructors; use `= {}` or `= { a, b }` in a declaration.

Vector members are swizzled with `.xyzw` or `.rgba` (not mixed); a swizzle without
repeated components is assignable (`v.xy = ...`). `v[i]` indexes a vector, `a[i]` an
array.

## Matrices

Storage is column-major and matches `pyco::matrix4_t` byte for byte. `M * v` is the
mathematical product (`v` a column vector), `v * M` treats `v` as a row vector, `A * B`
multiplies matrices. `M[c]` is column `c` (read-only), `M[c][r]` the element in row `r`,
column `c` (assignable). The HLSL backend emits `mul()` and swaps the indices; the MSL
backend passes everything through. Nothing is ever transposed by the app.

## Declarations

```hlsl
struct name_t { type member [@annotation]; ... };
uniform name { type member; ... } @uniform(slot);                  // slot 0..3, one per block
texture2d_t name @texture(slot);                                   // slot 0..7
texture2d_t<uint4> name @texture(slot);                            // integer texture (<int4> too; also the array / 3D kinds), read with load()
sampler_t name @sampler(slot);                                     // slot 0..7, bound together with texture `slot`
storage_buffer_t<T> name @storage_buffer(slot);                    // read-only, any stage
readwrite_storage_buffer_t<T> name @storage_buffer(slot);          // compute only
storage_texture2d_t<float4> name @storage_texture(slot);           // read-only, any stage
readwrite_storage_texture2d_t<float4> name @storage_texture(slot); // compute only, write-only in the shader
shared type name[N];                                               // threadgroup memory, compute only
const type NAME = constant_expression;                             // global constant; arrays with { ... }
return_type name([in|out|inout] type parameter, ...) [@target(n) | @compute(x, y, z)] { ... }
```

Slots are numbered from 0 within each category (uniforms, texture+sampler pairs,
read-only storage textures, read-only storage buffers, read-write storage textures,
read-write storage buffers) - exactly the slots of `graphics::stage_bindings_t`,
`compute_pass_description_t` and `apply_uniforms`. The compiler turns them into the
consecutive register numbers SDL_GPU expects.

- Uniform block members are referenced by their bare name, like HLSL `cbuffer` members.
- Everything at global scope (structs, uniform blocks and their members, resources,
  constants, functions) shares one namespace. Names ending in `_` are reserved for
  generated code.
- Functions may be called before their definition; recursion is an error. Parameters
  are by value unless `out` / `inout`. Textures and samplers can be passed to helpers.
- Types must be declared before use (struct order matters).

## Entry points and the stage interface

The compile call names the entry point (default `vertex_main` / `fragment_main`). An
entry point takes at most one struct parameter and cannot be called by other functions.

| annotation      | where                          | type            | meaning |
|-----------------|--------------------------------|-----------------|---------|
| `@location(n)`  | vertex input member            | float/int/uint scalar or vector | vertex attribute `n` (`graphics::vertex_attribute_t::location`) |
| `@vertex_id`, `@instance_id` | vertex input member | `uint`         | system values; `@instance_id` is the instance within the draw, from 0, on every backend (MSL subtracts the base instance) |
| `@record_index` | vertex input member            | `uint`          | the draw's record: `first_instance` of the draw, plus the instance - a per-instance attribute pyco base feeds (`graphics::records_t`), one per struct, location 15 reserved |
| `@position`     | vertex output / fragment input | `float4`        | clip position out; pixel coordinates in |
| `@front_facing` | fragment input member          | `bool`          | system value |
| `@target(n)`    | fragment output member, or the fragment function | float/int/uint scalar or vector | color target `n` |
| `@compute(x, y, z)` | compute function                | -               | threadgroup size (each ≥ 1, product ≤ 1024) |
| `@global_id`, `@local_id`, `@group_id` | compute input member | `uint3`   | thread position in the grid / threadgroup, threadgroup position |
| `@local_index`  | compute input member           | `uint`          | flat thread index within the threadgroup |

- **Vertex**: `output_t vertex_main(input_t)`; the output struct has exactly one
  `@position` member, every other member is a varying (interpolated; `int`/`uint`
  varyings are flat). Per-draw data comes from a storage buffer indexed by
  `@record_index` (`records[input.record]`; `graphics.md`, Records); the builtin
  `@instance_id` counts instances of one draw from 0 and is the portable choice only for
  that - never add `first_instance` to it yourself.
- **Fragment**: the input struct lists the varyings in the same order as the vertex
  output (normally it *is* the vertex output struct) plus optional `@position` /
  `@front_facing`. It returns `void`, a value with `@target(n)` on the function, or a
  struct whose members all carry `@target(n)`.
- Varyings are matched by declaration order (MSL `[[user(locnN)]]`, HLSL `TEXCOORDN`),
  so both structs must list them identically.
- **Compute**: `void compute_main(input_t) @compute(x, y, z)`; the input struct holds
  only the system values above. Dispatch with `graphics::dispatch(groups...)`.

## Storage resources and compute

```hlsl
struct particle_t { float4 position; float4 velocity; };
storage_buffer_t<particle_t> particles_in @storage_buffer(0);            // read: particles_in[i]
readwrite_storage_buffer_t<particle_t> particles_out @storage_buffer(0); // write: particles_out[i] = p; particles_out[i].position = ...
storage_texture2d_t<float4> heightmap @storage_texture(0);              // load(heightmap, uint2(x, y))
readwrite_storage_texture2d_t<float4> output @storage_texture(0);       // store(output, uint2(x, y), value)
shared float4 sums[64];                                                 // per threadgroup; barrier() to synchronise

struct compute_input_t { uint3 global_id @global_id; uint local_index @local_index; };

void compute_main(compute_input_t input) @compute(64, 1, 1)
{
    sums[input.local_index] = particles_in[input.global_id.x].velocity;
    barrier();
    ...
}
```

- Buffer elements use the uniform layout rules (structs are padded, `float3`, `bool`
  and small matrices are rejected) so `StructuredBuffer<T>` and `device T*` agree on
  the stride. `readwrite` buffers and textures, `shared` memory, `store()` and
  `barrier()` are compute-only; read-only storage resources and `load()` work in every
  stage. Read-write storage textures are write-only in the shader (no `load`); read the
  result in a later pass.
- `barrier()` is a full threadgroup + device memory barrier with group sync.
- Atomics work on `int` / `uint` elements of a readwrite storage buffer (`counters[i]`,
  `buckets[i].hits`, through a parameter) and on `shared` scalars, compute-only:
  `atomic_add / atomic_min / atomic_max / atomic_and / atomic_or / atomic_xor /
  atomic_exchange(target, value [, original])` and
  `atomic_compare_exchange(target, compare, value [, original])`. They are statements
  (no return value); the optional last argument receives the previous value, which is
  how compaction claims a slot: `atomic_add(count[0], 1u, slot); items[slot] = ...`.
  Relaxed ordering on every backend (Metal has nothing else); a `barrier()` orders them
  against plain loads and stores.
- **Metal quirk** (Apple GPUs, observed with macOS 15 / M4 Pro): the value returned by
  one atomic must not be fed *straight* into another atomic's operand
  (`atomic_add(a, 1u, slot); atomic_max(b, slot);`). Apple's compiler coalesces the
  wave's atomics and then treats `slot` as uniform, so `b` ends up with the group's base
  instead of the maximum (and a summed `slot` comes out as `base * lanes`). Indexing
  memory with the returned value is fine; so is anything that is not lane-linear.
  HLSL is unaffected. `pyco-shaders-tests` pins the working patterns.
- Storage resources can be passed to helper functions (`void integrate(readwrite_storage_buffer_t<particle_t> target, ...)`).
- CPU side: buffers need `BUFFER_USAGE_STORAGE` (+ `BUFFER_USAGE_STORAGE_WRITE` for
  read-write), textures `TEXTURE_USAGE_STORAGE_READ` / `TEXTURE_USAGE_STORAGE_WRITE`.

## Uniform layout

One layout for every backend, so the CPU struct is right everywhere:

| type                  | size | alignment |
|-----------------------|------|-----------|
| `int`, `uint`, `float`| 4    | 4  |
| `float2` (`int2`, `uint2`) | 8 | 8 |
| `float3` / `float4`   | 16 (a `float3` reserves 16) | 16 |
| `float4x4`            | 64   | 16 |
| struct                | rounded up to 16 | 16 |
| array                 | count × element size; the element size must be a multiple of 16 (`float4`, `int4`, `uint4`, `float4x4`, structs) | 16 |

Not allowed in uniform blocks: `bool` (no portable size), `float2x2` / `float3x3`
(pack differently per backend; use `float4x4` or `float4` columns), arrays of scalars,
`float2` or `float3`. The emitted MSL / HLSL / C++ structs contain explicit `_pad_N`
members wherever a backend's natural packing would deviate. `pyco-shaderc --header`
writes the C++ structs with `static_assert`s on every offset, and `reflection_t`
carries the offsets for runtime use.

## Operators

Arithmetic `+ - * /` on scalars, vectors (component-wise, scalar broadcast allowed) and
matrices; `%`, `& | ^ ~ << >>` on `int` / `uint` (use `fmod` for floats); `== !=` and
`< > <= >=` produce `bool` for scalars and `boolN` for vectors (`any` / `all` reduce
them); `&& || !` on `bool`; `cond ? a : b` with a scalar `bool` condition; assignment
and compound assignment; `++` / `--`. Precedence is C's.

## Intrinsics

One name per function; the backends spell them out (`frac` -> `fract`, `lerp` -> `mix`,
`ddx` -> `dfdx`, `round` -> `rint`, ...). `genF` = float scalar or vector, `genN` =
int/uint/float scalar or vector, `vecF` = float vector. Where a `genF` parameter
follows a `genF`, a scalar may be passed and is splatted.

| group | functions |
|-------|-----------|
| rounding | `floor ceil round trunc frac saturate` (`round` is round-to-nearest-even on every backend) |
| exponential | `sqrt rsqrt exp exp2 log log2 pow` |
| trigonometry | `sin cos tan asin acos atan atan2 sinh cosh tanh radians degrees` |
| interpolation | `lerp(a, b, t) smoothstep(edge0, edge1, x) step(edge, x) mad(a, b, c)` |
| range | `abs sign min max clamp fmod` (`abs sign min max clamp` also on ints) |
| geometry | `dot cross length distance normalize reflect refract` |
| matrix | `transpose determinant` |
| logic | `any all isnan isinf` |
| bits | `asfloat asint asuint`; on `uint` scalars / vectors `countbits reversebits firstbithigh firstbitlow` (the bit index, all ones for 0 - HLSL's contract on both backends; `asuint` an `int` first) |
| packing | `f32tof16(genF) -> genU` (the half's bits in the low 16), `f16tof32(genU) -> genF`; `pack_half2x16 / pack_unorm4x8 / pack_snorm4x8 / pack_unorm2x16 / pack_snorm2x16(floatN) -> uint` and the `unpack_*(uint) -> floatN` inverses (x in the low bits; unorm / snorm round to nearest and clamp; half rounding is the backend's) |
| out-arguments | `ldexp(genF, genI)` (a scalar exponent is splatted), `frexp(genF, out genI) -> genF` (C's contract: a signed mantissa in [0.5, 1) and an int exponent, (0, 0) for 0), `modf(genF, out genF integer) -> genF` (the fraction, both with x's sign), `sincos(genF, out genF sine, out genF cosine)` (a statement). An `out` argument is an assignable variable, array element or struct member of the exact type - not a vector component |
| texture | `sample(t, s, c)` (fragment only), `sample_level(t, s, c, level)`, `sample_bias(t, s, c, bias)` (fragment only; added to the implicit level), `sample_grad(t, s, c, ddx, ddy)` (any stage; the gradients are `float2` for 2D and arrays, `float3` for cube maps and 3D), `texture_size(t)`, `load(t, texel [, level])` -> texel (any stage, no sampler; `texel` is `uint2` for 2D, `uint3` for arrays (xy, layer) and 3D, `level` a `uint` mip, 0 if omitted; not cube maps or depth textures); on depth textures sampling returns `float`. Integer textures (`texture2d_t<int4>` / `<uint4>`) cannot be filtered - `load` and `texture_size` are their only reads. The coordinate `c` is `float2` for 2D, `float3` for arrays (uv, layer), cube maps (a direction) and 3D (uvw); `texture_size` is `uint2` for 2D and cube, `uint3` for arrays (z = layers) and 3D (z = depth) |
| gather | `gather(t, s, c [, component]) -> float4`: one component (an integer literal 0..3, default 0; depth textures have only 0) of the four texels around `c` - x = (-, +), y = (+, +), z = (+, -), w = (-, -) in uv, D3D's order on both backends. Level 0, no derivatives, any stage; 2D, arrays and cube maps, not 3D |
| shadow | `sample_compare(depth_texture, compare_sampler, uv, reference)` -> `float` (0..1, hardware-filtered `reference OP stored`; level 0 outside fragment shaders). Needs a `depth_texture2d_t` (`depth2d<float>` / `Texture2D<float>`) and a `compare_sampler_t` (`SamplerComparisonState`) bound to a sampler with `compare` set; `sample()` takes a `sampler_t` only |
| atomics | `atomic_add atomic_min atomic_max atomic_and atomic_or atomic_xor atomic_exchange (target, value [, original])`, `atomic_compare_exchange(target, compare, value [, original])` (compute; see above) |
| derivatives | `ddx ddy fwidth` (fragment only) |
| storage | `load(storage_texture, c)` -> texel, `store(readwrite_storage_texture, c, texel)` (compute), `barrier()` (compute); `c` is `uint2` for 2D, `uint3` for arrays (xy, layer) and 3D |

`discard;` is fragment-only. Stage-only features are diagnosed only when an entry point
of another stage *reaches* them, so shared helper functions compile for every stage.

## Statements

`type name [= init];` (`const` for locals too; uninitialised locals are zeroed),
expression statements, `if` / `else`, `for`, `while`, `do ... while`, `break`,
`continue`, `return`, `discard`, `{ }` blocks. No `switch`.

## Preprocessor

`#define NAME value` (object-like only), `#undef`, `#if` / `#ifdef` / `#ifndef` /
`#elif` / `#else` / `#endif` with C expressions and `defined()`, `#error`. Line numbers
are preserved.

**An `#if`'s arithmetic is C's, in 64 bits, defined for every operand**:
- Its numbers are C's spellings, not the language's literals: decimal, `0x` hex, and a leading `0` is octal (`010` is 8
  in an `#if`, where the literal `010` in code is 10), then any run of `u U l L`. A number past `INT64_MAX` is refused
  as "an #if number too large", never narrowed.
- `+`, `-`, `*` and unary `-` wrap in 64 bits; `INT64_MIN / -1` is `INT64_MIN` and `% -1` is 0; division truncates.
- A division by zero ("division by zero in #if") and a shift by a count outside 0..63 ("#if shift count outside
  0..63") are refused. As in C, only where the operand is evaluated: the right of a `&&` whose left is 0 or a `||` whose
  left is not, and the arm `?:` does not choose, are read but not judged - `#if defined(N) && 10 / N > 2` holds or not
  without N.
- A left shift is made in 64 bits; a right shift keeps the sign.

Predefined: `PYCO_TARGET_MSL` / `PYCO_TARGET_HLSL`, and nothing for the stage:
a file is preprocessed once and that one module serves every entry point in it, so a stage's
code is what its entry point reaches. Defines from the `compile()` call or
`-D NAME=value` on the command line are how the editor generates shader variations.

## Limits

**How deep a shader may nest**, each refused with a diagnostic at its place, never the stack's fault:
- `MAXIMUM_NESTING_DEPTH` (256): a function body's height - its statements and the expressions they hold, a level each
  (`a + b + c` is two, `f(g(x))` two, a block one) - a global constant's initializer, and a chain of structs, each
  holding the one before. Said as
  "nested too deeply". A type is never nested: `texture2d_t<texture2d_t<...>>` is refused by its texel's own rule at the
  second level.
- `MAXIMUM_CONDITION_DEPTH` (32): an `#if`'s parentheses, unary operators and `?:` arms. Said as "#if nested too deeply".
- `MAXIMUM_MACRO_DEPTH` (32): macros expanding macros, on one path; past it refused as "macros nested too deeply", at
  the use's line. As in C, a macro is never expanded inside its own expansion: `#define A A+1` makes
  `A+1`, `#define X X` makes `X`, and in a cycle `A` -> `B` -> `A` the use of `A` makes `A`. Two uses side by side expand
  both (`#define SQ T*T` expands both `T`s).
- `MAXIMUM_MACROS` (4,096): the macros one compile holds - the compile call's defines, the source's `#define`s and the
  predefined target together. Past it refused as "more than 4096 macros", at the `#define`'s line (1:1 for one handed
  in). Kept sorted, a lookup is 13 compares at the most, whatever names a file chooses.

pyco base's own shaders nest 13 at the most. The bound holds on a jobs worker's stack (`THREAD_STACK_BYTES`, 1 MiB) in
every build, Debug's included, and on any thread pyco base did not start - the main thread, or one an app starts
without `thread_create` - only while it has at least `THREAD_STACK_BYTES` (`docs/jobs.md`).

**How large a shader may be**, each counted where it is made and refused with a diagnostic there - never
narrowed, never left to the allocator:
- `MAXIMUM_SHADER_TEXT_BYTES` (1 MiB), each of these held to it:
  - the source as given: "the shader is larger than 1048576 bytes", at 1:1;
  - each define the compile call (or `pyco-shaderc -D`) hands in, its name and its value: "the define 'NAME' is larger
    than 1048576 bytes", at 1:1;
  - the text the preprocessor makes of it: "the shader's text grows past 1048576 bytes", at the line that made it.
    Macros double a level - 32 macros each naming the one before twice ask for 2^31 copies - and this is what holds
    them;
  - what every `#if` of the compile makes together, its macros expanded: "the shader's #if text grows past 1048576
    bytes".
- `MAXIMUM_COMPILED_TEXT_BYTES` (4 MiB): the MSL or HLSL a compile makes, and the C++ declarations of its uniform
  blocks. "the compiled shader grows past 4194304 bytes", at the entry point. HLSL writes a zero for every scalar of a
  zero-initialised array, about 3 bytes each.
- `MAXIMUM_SHADER_MESSAGES_BYTES` (1 MiB): the messages one compile writes. A line past it is not
  kept and is counted. Where the messages are handed out (a result's, a program's), the count is said in a line of its
  own: "N message(s) past the messages' bound of 1048576 bytes were not kept". A line whose room the allocator refused
  is counted too: "N message(s) could not be held".
- `MAXIMUM_TYPE_SCALARS` (65,536): one type's scalars - a vector's rows, a matrix's rows times columns, a struct's members
  together, an array's count times its element's. "'float4[16385]' holds 65540 scalars; a type holds 65536 at most", at
  the array's size, or at the struct's member that passes it. Every size a type is laid out at then fits 32 bits.
- `MAXIMUM_IDENTIFIER_BYTES` (255): one identifier's bytes, refused where the lexer reads it - "an
  identifier holds at most 255 bytes", at the name. Every spelling that takes a name (a type's in a message or a hover, a
  symbol's, an emitted name) is bounded by it, so a file of many errors naming one struct asks at most 255 bytes a line
  for its name.
- `MAXIMUM_REFLECTION_NAME_BYTES` (1 MiB): the flattened member names one result's reflection holds,
  summed - a nested member's name is its whole path (`light.position`), so they grow as leaves x depth x a name. "the
  reflection's member names grow past 1048576 bytes", at the entry point, and the result is a failed one.

pyco base's largest shader, `ui.psl`, is 27,918 bytes, and the largest array in any of its shaders is 64 `float4`s.

## Tooling

**Build time** (what the example does):

```cmake
pyco_add_shaders(my_app SHADERS shaders/cube.psl)   # -> cube_shader.h, namespace cube_shader
```

```cpp
#include "cube_shader.h"
graphics::shader_t shader = graphics::make_shader(gpu, cube_shader::description());
cube_shader::uniforms uniforms = {projection * view * model};   // padded to the shader layout
graphics::apply_uniforms(gpu, graphics::shader_stage_t::vertex, cube_shader::uniforms_SLOT, &uniforms, sizeof(uniforms));
```

`pyco-shaderc input.psl --header out.h [--namespace n] [--label l] [--targets msl,hlsl] [-D NAME=value]`
writes the header (a `compute_main` in the file adds `COMPUTE_*` and
`compute_description()` for `graphics::make_compute_pipeline`; a file may hold graphics
stages, a compute stage, or both); `pyco-shaderc input.psl --stage vertex|fragment|compute --target msl [-o out] [--reflect out.json]`
writes one stage. **Outside bytes**: the label - the input's path unless `--label` - is written through
the tools' literal writer and reads back exactly, the file's name in the header's comment with its line ends written
`?`, and a namespace that is no C++ identifier is refused, said. `pyco_add_shaders` makes the namespace from the file's
name (`<name>_shader`), so a shader named `blur-pass.psl` is refused: rename it (`blur_pass.psl`), or give a namespace.

**Runtime** (editor, shader variations):

```cpp
shaders::result_t result = shaders::compile({.source = text, .name = "fx.psl", .stage = shaders::stage_t::fragment, .target = shaders::target_t::msl});
if (!result.ok) log_error("%s", result.messages);
// result.text, result.reflection (uniform offsets, slots, counts), result.cpp_uniforms
shaders::free(&result);

graphics::shader_t shader = shaders::make_shader(gpu, {.source = text, .name = "fx.psl", .label = "fx"});  // both stages, that device
graphics::compute_pipeline_t simulate = shaders::make_compute_pipeline(gpu, {.source = text, .name = "sim.psl", .entry_point = "simulate_main"});
```

**Tests**: `build/debug/bin/pyco-shaders-tests` compiles `tests/shaders/cases/*.psl`
for both stages and targets, compares with the checked-in golden files
(`--update` rewrites them), compiles every MSL with the Metal driver, and checks that
`tests/shaders/errors/*.psl` fail with the expected message.
