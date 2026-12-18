# Shaders

Shaders are written in pyco base's own language (`docs/shader-language.md`) and compiled by
`pyco-shaders` to the text form each backend accepts. SDL_GPU takes:

| backend | format          | `SHADER_FORMAT_*`     | produced by |
|---------|-----------------|-----------------------|-------------|
| Metal   | MSL source      | `SHADER_FORMAT_MSL`   | `shaders::compile(target_t::msl)` |
| D3D12   | DXBC (SM 5.1)   | `SHADER_FORMAT_DXBC`  | `shaders::compile(target_t::hlsl)`, compiled by `graphics::make_shader` with the system `d3dcompiler_47.dll` |
| D3D12   | DXIL            | `SHADER_FORMAT_DXIL`  | external tools only |
| Vulkan  | SPIR-V          | `SHADER_FORMAT_SPIRV` | not yet |

`graphics::shader_stage_description_t` takes all of them (`spirv`, `dxil`, `msl`, `hlsl`
as `{data, size}`); `graphics::make_shader()` picks the first one the device supports
(`graphics::shader_formats()`), MSL and HLSL being source text. The generated header
from `pyco_add_shaders()` fills both `msl` and `hlsl`, so app code never branches on
the platform.

## Draw ids

SDL_GPU documents `first_vertex` / `first_instance` as incompatible with the builtin ids:
Metal's `[[instance_id]]` includes the base instance, D3D12's `SV_InstanceID` does not, and
SM 5 has no way to read the start instance. pyco base therefore defines `@instance_id` as the
instance within the draw, from 0 (the MSL emitter subtracts `[[base_instance]]`), and delivers
a draw's record index as a **per-instance vertex attribute** (`@record_index`, location
`RECORD_INDEX_LOCATION`, fed from a context-wide index buffer at vertex buffer slot
`RECORD_INDEX_VERTEX_BUFFER`): vertex fetch honours `first_instance` on every API, and an
indirect command's `first_instance` works the same way. Nothing in a shader or an app depends
on the platform; `graphics.md` (Records) has the API.

## Workflows

- **Build time**: `pyco_add_shaders(target SHADERS a.psl)` runs `pyco-shaderc` and
  produces `a_shader.h` with the MSL / HLSL text, the resource counts, the uniform
  structs padded to the shader layout (with `static_assert`s on every offset) and
  `a_shader::description()` for `graphics::make_shader`, and `VERTEX_REFLECTION` /
  `FRAGMENT_REFLECTION` / `COMPUTE_REFLECTION` (the compiler's `reflection_t` as data, for tools
  that inspect precompiled shaders). The examples do this.
- **Runtime**: `shaders::make_shader(gpu, {.source = ...})` compiles both stages for the
  current device and creates the shader. `shaders::compile_program(target, {...})` compiles every entry point of a
  file from one parse, on any thread (the `hot_reload_jobs` example runs it on a jobs worker) and
  `shaders::make_shader(gpu, program)` creates from it; `shaders::compile()` gives one stage's text and the
  reflection for anything more elaborate (the editor's shader variations).

## Resource binding rules (what the compiler emits)

SDL_GPU is strict about where resources live. The compiler places everything; this is
what the annotations turn into:

| annotation          | vertex                              | fragment                            | MSL |
|---------------------|-------------------------------------|-------------------------------------|-----|
| `@uniform(n)`       | `cbuffer : register(b<n>, space1)`  | `register(b<n>, space3)`            | `[[buffer(n)]]` |
| `@texture(n)`       | `Texture2D : register(t<n>, space0)`| `register(t<n>, space2)`            | `[[texture(n)]]` |
| `@sampler(n)`       | `SamplerState : register(s<n>, space0)` | `register(s<n>, space2)`        | `[[sampler(n)]]` |
| `@location(n)`      | `TEXCOORD<n>`                        | -                                   | `[[attribute(n)]]` |
| varyings            | `TEXCOORD<k>` by declaration order  | same                                | `[[user(locn<k>)]]` |
| `@position`         | `SV_Position`                        | `SV_Position` (pixel coordinates)   | `[[position]]` |
| `@target(n)`        | -                                    | `SV_Target<n>`                      | `[[color(n)]]` |

| `@storage_texture(n)` | `t<samplers + n>, space0` (read-only) | `t<samplers + n>, space2` | `[[texture(samplers + n)]]` |
| `@storage_buffer(n)`  | `t<samplers + storage textures + n>, space0` | same, `space2` | `[[buffer(uniforms + n)]]` |
| compute: `@uniform(n)` / read-write `@storage_texture(n)` / `@storage_buffer(n)` | `b<n>, space2` / `u<n>, space1` / `u<rw textures + n>, space1` | | `[[buffer(n)]]` / `[[texture(samplers + ro textures + n)]]` / `[[buffer(uniforms + ro buffers + n)]]` |

Texture and sampler slot `n` are bound together (`SDL_GPUTextureSamplerBinding`); the
counts in `graphics::shader_stage_description_t` / `compute_pipeline_description_t`
(`sampler_count`, `uniform_buffer_count`, ...) are "highest used slot + 1" and come from
reflection. SDL numbers registers consecutively across categories; the compiler adds
the offsets so that the language's per-category slots map straight onto
`graphics::stage_bindings_t` and `compute_pass_description_t`.
Uniforms are pushed per slot with `graphics::apply_uniforms(stage, slot, data, size)`;
there are `MAXIMUM_UNIFORM_SLOTS` (4) per stage. Vertex attribute `n` is
`graphics::vertex_attribute_t::location`.

Only resources the entry point actually reaches are declared, so a vertex stage that
never touches a texture reports `sampler_count == 0`.

## Matrices

`pyco::matrix4_t` is column-major and so is the language. The HLSL backend emits
`#pragma pack_matrix(column_major)` and `mul(M, v)`, MSL uses `M * v`; the same bytes
are correct on both. Never transpose on the CPU side.

## Coordinate system reminders

- Clip space: x,y in [-1, 1] with +y up; z in [0, 1] with 0 at the near plane.
- Viewport and texture coordinates: (0, 0) top-left, +y down.
- SDL flips internally for Vulkan/OpenGL; the compiler does not flip anything either.

## Editor support

`shaders::editor_provider(&provider, target, jobs = {}, allocator = nullptr)` is the compiler
behind `text::language_provider_t` (see "Providers" in `docs/text.md`), so
`ui::set_code_provider(&document, &provider.provider)` on a `.psl` a person is editing puts the
compiler's own diagnostics under the words they are about. `analyse` runs `compile_program` and
publishes what came out: every message in `name:line:column: severity: text` form becomes a
diagnostic with the point **widened to the word it sits in** - widened here rather than in the
editor, because this is the only side that has the text the column was measured in - plus the
source's brace fold ranges, counted outside its strings and comments.

Given a `jobs` context it compiles on a worker and hands the result back under a lock of its
own, published on the main thread at the editor's next query - never from the worker, and with
no `jobs::update` needed for it to arrive - so a file that takes twenty milliseconds costs the
frame nothing; without one it compiles inside `analyse`. Either way the answer names the version it was computed at and the editor maps it to
the present, which is what makes an asynchronous compiler correct rather than merely tolerable.
`completions` are answered from the **reflection** and the compiler's own word tables - keywords,
type names, resource types, constants and the intrinsics, the same tables `_check_name` rejects a
declaration against - so an editor cannot offer a word the compiler does not have; the program's
own names are offered above them, because a person completing in their own shader means their own
name far more often than `saturate`.

`hover`, `definition` and `signature` are answered from **the symbol table** (see below): the
provider's compile asks for it, so every question is about the thing at a *position* rather than
about the word there. `free_editor_provider` waits for a compilation in flight before it releases
anything.

A hover's and a signature's texts are **whole**: built at their own length in
the scratch the query is handed, never cut at a buffer, and a signature's parameter ranges are
where each parameter sits in the text as written - so a long name, owner or struct type is shown
in full and the active parameter is always the one lit. A room the scratch refuses is no answer,
said once ("shader provider: the room for a query's text was refused"), never a cut one.

## The symbol table

`program_description_t::symbols` fills `program_t::symbols` with what the checker resolved:

- **`symbol_t`** - one per declared thing: struct, member, uniform block, resource, shared,
  function, parameter, local, global constant, and one per intrinsic the file uses. Its name, the
  type spelled out, its owner, the slot / offset / size where those exist, a function's parameters,
  and the line and column of its **own name** (0 for a symbol declared nowhere).
  A **swizzle** (`.xyz`) is one too, though it declares nothing: what it *is* - a `float3` of a
  `float4` - is the one thing its use does not show, and one symbol serves every occurrence of the
  same combination. Built-in type names are not: the word is already the answer.
- **`symbol_reference_t`** - one per identifier occurrence the checker resolved, the declaration
  included, sorted by position. `reference_at(symbols, line, column)` is the lookup; both counts
  are 1-based, as a diagnostic's are.

**A name is not a symbol**, which is the whole reason this is a table of occurrences rather than
of names. Two structs may both have a `position`; a local may spell a global's name; and a word in
a comment is not an identifier at all, so a position inside one has no reference and is answered
with nothing. Matching names against the reflection - what the provider did before this - answered
all three wrongly, and could say nothing whatever about a struct, a function or a local, none of
which is a binding.

**It is whole or not handed out**: a room the program's allocator refuses while
the table is made fails the program, saying "the compiled shader could not be held", with no
table - never one a row short, never a use naming another's symbol. Only a compile that asks for
symbols makes those asks, so only one can fail this way; the previous program's table is not kept
in its place, since its lines and columns are the old text's.

It is produced only when asked (a runtime compile pays nothing) and produced **even when the
compile failed**, as long as there was a module to walk: an editor's hover must not go dark for
the seconds a file is half-typed. `compile()` does not produce it - a symbol table is a fact about
a module, and `compile_program` is the call that has one.

## Variants

One file, several programs: a `feature_t` is a macro with a value range (`{"SHADOWS", 0}` is
a boolean - undefined or `1`; `{"LIGHTS", 3}` is defined as `0`, `1` or `2`), and a variant
set is every combination, indexed mixed-radix (`variant_index(features, count, values)`, the
first feature varies fastest). `compile_variants(target, {.program = {...}, .features = ...},
jobs)` compiles one job per variant on a jobs context (or serially without one), with the
feature defines on top of the program's own; a `filter` callback drops combinations that
make no sense before they are compiled. Each variant is a full `program_t` with its values
in the label (`"lit [SHADOWS=1 LIGHTS=2]"`), so pipelines are labelled by variant in the
debugger. A failing variant fails the set and reports under a `variant N (...)` line; the
others stay usable. `variant(set, values)` returns the program, or null when filtered out.
A set holds at most `MAXIMUM_VARIANTS` (4,096) combinations, the product made in 64 bits:
past it `variant_count` answers 0 and the set is refused - `ok` false, no program, its
`messages` "compile_variants: more than 4096 variants" - and so is a set whose own room is
refused ("the variant set could not be held"), never half built.

Use variants for what changes the program's *shape* - a vertex layout, the outputs, the
resource set. For anything the GPU can decide per draw, prefer a uniform branch in one
program: modern GPUs branch cheaply on uniform values and one pipeline is one pipeline.
The `variants` example compiles a `PALETTE` x `GRID` set and switches between the six.
