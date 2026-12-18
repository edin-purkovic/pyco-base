# graphics

A thin layer over SDL_GPU, in `namespace pyco::graphics`. It puts resources and command
buffers behind generational handles and hides swapchain acquisition, transfer buffers and
copy passes. Everything else maps one-to-one onto SDL_GPU concepts, so the SDL_GPU
documentation applies. Examples assume `using namespace pyco;`, a `graphics::context_t gpu`
(creation, queries, destruction take it first) and a `graphics::commands_t` for everything
that records GPU work.

## Context and windows

`graphics::context_t gpu = graphics::create({.debug = true})` is one device. It presents
to any number of windows: `graphics::claim(gpu, window, {.depth_format = ...})` creates the
swapchain (present mode, optional depth buffer, multisampling) for an `application::window_t`;
`release(gpu, window)` drops it before the window is destroyed. `destroy(gpu)` releases
every resource and window still attached. Resources carry the context that created them
in their handle; using one with another context is an error, not undefined behaviour.

A window is either claimed by a graphics context or presented by a software `ui` context
(`ui::backend_t::software`, `ui::present`), never both: `claim` refuses a window a software
panel owns and `ui::create` refuses `software` on a claimed window. That is what lets a tool
fall back to the CPU-rasterised UI when `graphics::create` fails (see `api.md`, ui).

`description_t::low_power` asks for the low-power device where there are several (an
integrated GPU beside a discrete one); a hint, which a Mac with one GPU answers with that
GPU. `device_info(gpu)` says what the device says of itself - `name`, `driver` (the SDL
backend), `driver_version` and `driver_info` - each "" where the backend is silent (Metal says
the name alone) and all "" for an invalid context; the context logs the same line at
`create`. `debug` is validation, and on Metal SDL turns Metal's API validation on for the
whole process with it: a mismatch the layer sees aborts.

**SDL's assertions are said, and the program goes on**. SDL_GPU's debug mode checks
each call with `SDL_assert_release`, on in every SDL build, and SDL's own handler answers one with
a message box while video is up. pyco base installs a handler of its own, once a process, before
the first SDL call of `application::init`, `graphics::create` and `audio::create`, and only while
SDL's own is the one there - an application that set one earlier keeps it, and one that wants
SDL's box back sets it after init through `pyco_sdl.h`. Each assertion is said in the log as an
error the first time its site fires (condition, function, file, line), counted, and answered:
`SDL_ASSERT` in the environment as SDL maps it when the person set it (`SDL_ASSERT=break` stops at
SDL's line under a debugger, `abort` ends the program); else the application's assert handler
(`set_assert_handler`), called with the condition marked `SDL: ...`, and then on; else on. The call
SDL refused does nothing, as in an SDL built without its assertions. The handler runs on the
asserting thread with SDL's assertion mutex held: an assert handler that SDL's assertions reach
does not wait on another thread.

`statistics(gpu)` says what the last ended frame cost the layer, in its own counts, and what
is alive now - from any thread:

- the frame (`frame` is how many have ended): render, compute and copy passes; draws (an
  indirect call counts its `draw_count`) and the direct draws' instances; dispatches;
  pipelines and bindings applied, and the pipeline shapes built where they were met; bytes
  uploaded, the staging rings' cycles and the uploads too large for a ring; reads requested;
  commands submitted. A frame's counts are those of every commands
  submitted since the frame before ended, on any thread, its own included - a job's
  commands submitted between frames count into the next one;
- alive: each pool's `count` and `capacity` (`pool_usage_t`), and the bytes of the live
  buffers, the live textures (every level, times layers - a 3D texture's depth halving with
  its levels - times samples, by the format's blocks) and the staging rings held.

Counted where each call is recorded, by the thread recording it, summed at the submit and
moved to the frame at `end_frame`. The `cube` example's panel shows it.

## Resources

| handle       | created by       | notes |
|--------------|------------------|-------|
| `buffer_t`   | `make_buffer`    | vertex / index / storage / indirect; optional initial data |
| `texture_t`  | `make_texture`   | `texture_type_t` 2D / 2D array / cube / 3D with `layers`; usage flags; optional level-0 data (one layer or all); `generate_mipmaps` fills the other levels; `texture_info` reports it all |
| `sampler_t`  | `make_sampler`   | filter / wrap / anisotropy / compare |
| `shader_t`   | `make_shader`    | vertex + fragment stage; MSL / HLSL source (from `pyco-shaders`), SPIR-V and DXIL bytecode accepted |
| `pipeline_t` | `make_pipeline`  | vertex layout, raster/depth/blend state, target formats; remembers its description |
| `compute_pipeline_t` | `make_compute_pipeline` | compute shader code, resource counts, threadgroup size |
| `records_t`  | `make_records`   | per-frame records for many draws: `append` on the CPU, one storage buffer upload per frame, grows; `records_buffer` to bind |

**A pipeline follows the pass it is applied in.** What its description sets - a color
target's format, the depth format, the sample count - the pass must agree with: a
disagreement is an `error()` that names both, and the draws after it are refused until a
pipeline applies. What it leaves unset follows the pass, targets 1..3 included (the pass's
color count is the pipeline's), and so does the depth target of a pipeline that tests no
depth. `apply_pipeline` finds the open pass's shape (color formats, depth format, samples)
among those the pipeline was built for, or builds it there - on any thread, a hitch the
first time, which `statistics` counts as `pipeline_shapes_built` - up to
`MAXIMUM_PIPELINE_SHAPES` (16) a pipeline - four swapchain compositions times a pass with and
without depth times two sample counts, since nothing says which window a built shape was for
and `set_composition` leaves the old format's built - one past it refused rather than an
older one evicted.
`make_pipeline` builds the first shape where every part is known - the description's own,
the unset parts from a claimed window (the frame's current one, else the first claimed) -
so a wrong description fails where it is made; with no window claimed and a part unset it
checks what needs no pass and builds nothing yet. `prepare(gpu, pipeline, pass_info)` builds
a shape ahead of its first use. A shader destroyed while pipelines made from it live stays
theirs: they hold its stages, released with the last of them.

`reload(gpu, shader, description)` replaces a shader's code under the same handle and
rebuilds every shape of every pipeline made from it (all or nothing: on failure the old code
and pipelines stay), never while another thread records with them;
`reload(gpu, compute_pipeline, description)` does the same for a compute pipeline.
Handles never change, so an editor keeps them forever and hot-reloads underneath. A reload
carries everything the new code declares: its binding counts, which `apply_bindings`
checks, and `@record_index` - a reload that adds it makes the index buffer and its
pipelines bind it. A label reaches pipelines, compute pipelines and samplers in a frame
capture on Metal and Vulkan, shaders on Vulkan alone; buffers and textures everywhere.

All `make_*` functions return an invalid (zero) handle on failure and set `error()`.
`destroy()` is overloaded per handle type and is a no-op on an invalid or stale handle.
Pool capacities are in `pyco_base_config.h`; exhausting one is reported as an error, not a
crash. Handles are validated on every use (type + generation), so a stale handle is caught
rather than dereferenced.

## Descriptor defaults

Zero means default everywhere:

- `texture_description_t`: 2D, format `rgba8`, usage `TEXTURE_USAGE_SAMPLED`, 1 layer, 1 mip, 1 sample.
  `update(texture, data, size, texture_region_t)` writes a box of one level / layer (zero
  sizes mean "to the end"); `read_texture(..., region)` reads one back.
- `sampler_description_t`: linear filtering, repeat wrap, no anisotropy, no compare, every
  mip level reachable. `minimum_mipmap_level` / `maximum_mipmap_level` (0 = no limit) clamp
  which levels the sampler may reach and `mipmap_bias` shifts the level the hardware picks
  before that clamp - streaming from what is resident, pinning one level, sharpening.
- `pipeline_description_t`: triangles, no culling, counter-clockwise front face, depth
  compare `less`; target formats, depth format and samples follow the pass it is applied in.
- `blend_t{ .enabled = true }` with all factors `unset` = standard alpha blending
  (`source_alpha, one_minus_source_alpha`, alpha `one, one_minus_source_alpha`).
- `blend_t::write_mask` picks the channels a target keeps: `COLOR_WRITE_RED` / `GREEN` /
  `BLUE` / `ALPHA` combined with `|`, or `COLOR_WRITE_ALL`. It works with blending off, and
  0 means all four - so writing nothing is `COLOR_WRITE_NONE`, which needs its own bit
  because 0 is already the default. Integer targets refuse blending but mask fine.
- `pass_color_target_t`: texture unset at index 0 = backbuffer; `load_action_t::clear`
  clears to the given color (zero = transparent black; set it if you care). `mipmap_level` /
  `layer` pick where to render (a cube face, an array slice, a 3D plane, a mip). A
  multisample target names its single-sample `resolve` texture (and level / layer);
  `discard` keeps only the resolved result. A target that is cleared or discarded is
  *cycled* (a fresh backing while the GPU may still read the old one) only when it is the
  texture's one layer and one level: SDL cycles the whole texture, so a layer, face, plane
  or level of a larger one is written in place and the rest of it is kept.
- `pass_depth_target_t`: `load_action_t::clear` clears depth to 1.0 and stencil to 0.
  `load_action_t::clear_exact` uses `clear_depth` / `clear_stencil` verbatim (reverse-Z friendly).
- `pass_description_t::depth_only`: a pass of depth alone - a shadow map, a depth prepass - with
  no color target at all, not the backbuffer either, in a window or out of one. `depth.texture`
  is required and every color target left unset (one set is refused, said). `pass_info` says
  `color_count` 0 and the depth target's level size and samples, by which `viewport` and
  `scissor` judge; a pipeline whose color formats are unset follows the pass to none (one with
  a color format set is refused there), and its fragment stage may return nothing - a `void
  fragment_main` with no `@target`, which the shader compiler takes and Metal builds with no
  color attachment.
- `viewport` and `scissor` are judged by the open pass's target - the level drawn into, as
  `pass_info` says it - debug on or off: a viewport reaching past it is refused with
  `error()` and the one before stays; a scissor is cut to it (the pixels drawn are the same),
  and one that holds nothing makes the draws after it draw nothing until the next scissor or
  pass. SDL judges them only with debug on, against a limit kept on the device.
- Depth bias: `pipeline_description_t.depth_bias_constant` / `depth_bias_slope` /
  `depth_bias_clamp` offset a polygon's depth before the test and the write - shadow-map
  acne, decals and coplanar overlays. A non-zero constant or slope enables it, so `= {}` is
  off; `constant` is flat (in units of the format's smallest resolvable difference where a
  backend quantises it), `slope` is scaled by the polygon's depth gradient, and `clamp`
  bounds the total (0 = unbounded). `depth_clamp` turns near / far clipping into clamping,
  so a shadow caster behind the light's near plane is kept rather than dropped.
- Stencil: `pipeline_description_t.stencil_test` with `stencil_front` / `stencil_back`
  (`compare` unset = always, ops - `stencil_operation_t` - default to `keep`; `stencil_two_sided` selects the back
  state, else front is used for both) and `stencil_read_mask` / `stencil_write_mask`
  (0 = 0xff). The reference value is `apply_stencil_reference(commands, value)` inside the
  pass (0 until set). Needs a `depth24_stencil8` / `depth32f_stencil8` target; a pipeline
  with `stencil_test` but no `depth_format` takes the window's depth format, which must
  then have been claimed with stencil.

## Frame captures

`pass_description_t::label` is pushed as a GPU debug group around the pass, so a capture in
Xcode, RenderDoc or PIX shows passes by name instead of a flat list of draws.
`push_debug_group(commands, name)` / `pop_debug_group(commands)` group anything else - a
whole shadow cascade, one object's draws - and `insert_debug_label(commands, text)` marks a
single point. Push and pop must balance on a command buffer, and both take the thread that
began it; either placement works, around a pass or inside one.

## Commands

Everything that records GPU work takes a `commands_t`: one SDL command buffer behind a
handle that carries its context (a handle from another context, or one already submitted,
is rejected with `error()`). Three kinds exist, all recorded with the same calls:

- **the frame's**: `begin_frame(gpu)` returns them; `begin_window` / `end_window` and the
  backbuffer live on them; `end_frame(frame)` submits.
- **yours**: `begin_commands(gpu)` on any thread, `submit(commands)` on that same thread.
  `submit` sends the thread's pending upload commands first, so whatever the
  thread made with data or uploaded through the context overloads outside its open frame is
  on the GPU before your commands run - `begin_frame`'s promise, kept for commands of your own.
  An upload made inside the thread's open frame is the frame's, submitted at `end_frame`:
  commands submitted before then run before it and record their own `update` when they need
  the data. `submit`, `end_frame` and `flush` answer false, `error()` saying why, when SDL
  refused the submit - `submit` when it refused the uploads too, the commands submitted either
  way; the handle is dead either way. Nothing warns on an answer ignored.
  A job records a pass into its own commands (a shadow map, a composite into an atlas) while
  the main thread records the frame.
- **implicit**: what `update(gpu, ...)`, `make_*` with data and the context overloads of the
  texture operations record into - this thread's open frame commands if it owns one (ordered
  before the frame's later passes), else the thread's upload commands, begun on demand and
  submitted by `flush(gpu)`, by `begin_frame`, by the thread's `submit` of commands of its own
  (before them) and when a jobs worker finishes a top-level job.

SDL's rules, enforced with asserts: commands are recorded and submitted on the thread that
began them; several may be open per thread (`MAXIMUM_COMMANDS` per context: yours and the
frame - each thread's implicit upload commands have a room of their own, so an upload on a
worker is never refused for commands an app holds open, and `MAXIMUM_UPLOAD_THREADS` covers
one jobs context's every worker and the main thread); **GPU order is submit order**. So a
worker's commands the frame consumes must be submitted before `end_frame` (`jobs::wait` on
the job's group first), and anything uploaded through *another* thread's implicit commands must
be flushed by that thread before commands that read it are submitted - the `jobs` example
flushes its atlas fill before the workers composite into it (a thread's own are sent by its
`submit`). A resource referenced by
unsubmitted commands must not be destroyed; a resource referenced by *submitted* ones may
be, SDL defers the release. `destroy(gpu)` cancels commands still open, but a frame that
acquired a window's swapchain texture is ended and submitted - SDL never cancels one - when
it is the calling thread's; destroy a context on its frame's thread.

## Frame and passes

```
graphics::commands_t frame = graphics::begin_frame(gpu)   the frame's commands; invalid handle -> skip the frame
  graphics::begin_window(frame, window)  acquire that window's swapchain; false if nobody can see it (minimised, occluded) - repeat per window
    graphics::begin_pass(frame, ...)     one or more times; never nested; color target 0 unset -> this window's backbuffer
      apply_pipeline / apply_bindings / apply_uniforms / viewport / scissor / draw   (frame, ...)
    graphics::end_pass(frame)
    ui::draw(panel, frame)               optional; its own pass over the backbuffer
  graphics::end_window(frame)            blit backbuffer -> swapchain
graphics::end_frame(frame)               submit, optional screenshots
```

Compute passes and uploads can go anywhere in the frame outside a pass; passes that
target the backbuffer must be inside `begin_window` / `end_window`. `current_window(frame)`
tells which window that is. One frame per context at a time, on the window's thread.

- Uploads (`update(commands, buffer, ...)`, `update(commands, texture, ...)`, creation with
  data) copy through the calling thread's **staging ring** - one `STAGING_BUFFER_SIZE`
  transfer buffer (8 MB) per thread that uploads, claimed on first use - into the commands'
  copy pass. The pass stays open until the commands need a render / compute pass, a blit or
  the submit, so any number of consecutive updates cost one copy pass and no allocations.
  The ring cycles to a fresh backing only when it wraps or after a submit referenced it
  (the GPU may still read the old one); an upload larger than the ring gets a dedicated
  transfer buffer. Uploads are **not** allowed inside a pass.
- `update(buffer, ...)` with the whole buffer *cycles* the buffer (SDL_GPU's
  double-buffering mechanism) so overwriting data the GPU may still be reading does not
  stall. Partial updates don't cycle.
- Uniforms are pushed, not bound: `apply_uniforms(commands, shader_stage_t::vertex, slot, data, size)`
  with 4 slots per stage (`compute` too). The data is copied immediately.
- Indirect draws: `draw_indirect(commands, buffer, offset, draw_count)` and
  `draw_indexed_indirect` read `indirect_draw_t` / `indirect_indexed_draw_t` records from a
  buffer created with `BUFFER_USAGE_INDIRECT` (add `BUFFER_USAGE_STORAGE_WRITE` when a
  compute shader fills it - the `compute` example builds its draw from atomics that way).
  The records must lie inside the buffer, from an offset that is a multiple of four - the
  backends' own rule, which SDL passes through unchecked; `draw_indirect`,
  `draw_indexed_indirect` and `dispatch_indirect` refuse anything else and say it.
  What a compute pass wrote into them is the GPU's to trust: the count and the offset are
  checked, the records' contents cannot be.
- Texture operations, outside passes: `copy_texture(commands, from, to, texture_copy_t)`
  (same format, any level / layer / rectangle, joins the commands' copy pass),
  `blit_texture(commands, from, to, texture_blit_t)` (scales and converts; source sampled,
  destination color target; a pass of its own) and `generate_mipmaps(commands, texture)`
  (levels 1.. from level 0; the texture needs `TEXTURE_USAGE_SAMPLED | TEXTURE_USAGE_COLOR_TARGET`).
  The `(gpu, ...)` overloads record into the implicit commands.

## Compute passes

```
graphics::begin_compute_pass(commands, {.readwrite_buffers = {{particles}}, .readwrite_textures = {{output}}})
    graphics::apply_compute_pipeline(commands, pipeline)
    graphics::apply_compute_bindings(commands, {.storage_buffers = {forces}})      // read-only: textures+samplers, storage textures, storage buffers
    graphics::apply_uniforms(commands, shader_stage_t::compute, 0, &settings, sizeof(settings))
    graphics::dispatch(commands, groups_x, groups_y, groups_z)                     // threadgroups, not threads
    graphics::dispatch_indirect(commands, indirect_buffer, offset)                 // an indirect_dispatch_t record, BUFFER_USAGE_INDIRECT
graphics::end_compute_pass(commands)
```

Never inside a render pass. Read-write resources are fixed for the whole pass (SDL binds
them at begin; `cycle` works like buffer updates), read-only ones are applied per dispatch.
Buffers written by compute need `BUFFER_USAGE_STORAGE_WRITE`, textures
`TEXTURE_USAGE_STORAGE_WRITE`; the generated `*_shader.h` provides `compute_description()`
for `make_compute_pipeline`.

## Texture formats

`texture_format_t` covers 8-bit unorm / snorm / sRGB (`r8` .. `bgra8_srgb`, `rgba8_snorm`),
16-bit unorm / snorm / float (`r16`, `rgba16_snorm`, `rgba16f`, ...), 32-bit float and
the integer families (`r8u` .. `rgba32u`, `r8i` .. `rgba32i`), the packed `rgb10a2` and `r11g11b10f`, five depth / stencil formats and the
block-compressed families: BC1-7 (`bc1`, `bc3_srgb`, `bc5`, `bc6h`, `bc7`, ...) and ASTC in
every block size from `astc_4x4` to `astc_12x12`, each in unorm, `_srgb` and `_float`
(HDR). Support is per device - `texture_format_supported(gpu, format, usage)` says (ASTC is
Apple and mobile, BC is desktop; the pixel test in `pyco-shaders-tests` samples one
hand-encoded BC1 and one ASTC block and falls back to `rgba8` where a format is missing).

Compressed payloads come from a file, not from pixels: `load_texture(gpu, path)` reads a
`.ktx2` (the Khronos container) with its format, mip levels, array layers and cube faces
already in the GPU's layout, which is the only way BC and ASTC data gets in. Files that are
not KTX2 go through `image_load` (PNG / BMP) and upload as rgba8, so one call covers both.
Supercompressed KTX2 (Basis Universal, zstd) needs a transcoder and is refused with an
error naming the scheme - write them out uncompressed (`toktx` without `--encode` /
`--zcmp`).

Sizes come from the format's block: `texture_format_block(format)` is the texels one block
covers and its bytes (1x1 for uncompressed formats, 0 bytes for depth),
`texture_format_level_size(format, width, height)` the tightly packed bytes of one layer /
plane of a level (whole blocks, so a 5x5 BC1 level is 2x2 blocks = 32 bytes), and
`texture_format_bytes_per_pixel` is 0 for depth and compressed formats. `make_texture` data
and `update` regions are that size; a region of a compressed texture starts on a block
boundary and ends on one or at the level's edge (`update` rejects the rest). Compressed
formats are sampled only: no color targets, no `generate_mipmaps` (upload every level).
Integer formats (`texture_format_is_integer`) hold texel-exact uint / int data: sampled
with `load()` as `texture2d_t<uint4>` / `<int4>`, rendered with `uint4` / `int4` fragment
outputs - no filtering, no blending (`make_pipeline` refuses it), no `generate_mipmaps`.
`read_texture` converts 8-bit RGBA / BGRA, `rgba16f`, `rgba32f` and `rgb10a2` to an RGBA8
`image_t` - plain values clamped to 0..1, no transfer function; the raw overload
(`&data, &size`) reads any non-depth format back as its tightly packed bytes.

## Backbuffer and depth

`begin_window()` keeps a backbuffer texture (swapchain format, color target + sampled) and,
if `swapchain_description_t::depth_format` was requested, a depth texture, both sized to the
swapchain and recreated on resize. `backbuffer(frame)` and `swapchain_depth(frame)` return
their handles for the frame's current window. Passes that leave `color_targets[0].texture`
unset render to that backbuffer; the depth attachment is always explicit
(`pass.depth.texture = graphics::swapchain_depth(frame)`).

If the requested depth format is unsupported the nearest supported one is chosen
(`depth32f -> depth24 -> depth16`, stencil variants first when stencil was asked for) and
a warning is logged.

Present mode: `swapchain_description_t::present_mode` (`vsync` capped to the refresh rate,
`mailbox` uncapped without tearing, `immediate` uncapped and may tear; `no_vertical_sync` is
shorthand for mailbox). Unsupported modes fall back mailbox -> immediate -> vsync with a
warning (Metal has no mailbox); `present_mode(gpu, window)` reports what is in effect and
`set_present_mode` changes it between frames (outside `begin_frame` / `end_frame`; SDL waits
for the GPU first, expect a hitch). The claim-time modes are verified on Metal:
`cube --no-vsync --present-mode immediate --close-after 800` logs ~2100 fps against 120 with
vsync on the 120 Hz display, and the cube panel's "present mode" combo next to the fps readout
switches at runtime (verified on a visible window; frame-rate readings from a window on a
Space that is not on screen are meaningless, an undisplayed CAMetalLayer is not paced).

Composition: `swapchain_description_t::composition` decides what the swapchain holds and
how the compositor reads it, and with it the swapchain format everything follows:
`sdr` (`bgra8`, values taken as sRGB-encoded, the default), `sdr_linear` (`bgra8_srgb`: the
shader writes linear values, the hardware encodes them), `hdr_extended_linear` (`rgba16f`,
linear, 1.0 is SDR white and larger values reach the display's headroom - Metal's extended
dynamic range) and `hdr10_st2084` (`rgb10a2`, the PQ transfer and BT.2020 primaries encoded
by the shader). Unsupported ones fall back to `sdr` with a warning; `composition(gpu, window)`
reports what is in effect, `composition_supported` asks (a claimed window). `set_composition`
switches between frames: it waits for the GPU and recreates the backbuffer (and the
multisample texture) in the new format; a pipeline whose color target is left unset meets the
new format as a new pass shape and builds it there (or with `prepare` ahead), and one whose
color format is set to the old format is refused in the new pass, said. The ui's colors are written as they are, so on `sdr_linear` and the HDR
compositions the panel comes out lighter than on `sdr`. A screenshot
of an HDR window is its values clipped to 0..1 without a transfer function (see
`read_texture`). `cube --composition <name>` claims with one and the cube panel's combo
switches at runtime; `pyco-shaders-tests` renders 0.5 through all four and checks the
bytes that come back (188 sRGB-encoded, 128 linear).

Multisampling: claim the window with `sample_count` (2 / 4 / 8, checked with
`sample_count_supported` for the swapchain and depth formats, else 1 with a warning).
Passes whose color target 0 is the backbuffer then render into a multisample texture of
that count and resolve into the backbuffer at `end_pass`; `swapchain_depth()` is
multisample too, and pipelines whose `sample_count` and formats are left unset follow the
pass. `backbuffer(frame)` is always the resolved, single-sample texture - that is
what `ui::draw`, `screenshot` and `read_texture` see. Explicit targets do the same with
`pass_color_target_t::resolve`. A texture of more than one sample needs a target usage
(`TEXTURE_USAGE_COLOR_TARGET` or `TEXTURE_USAGE_DEPTH_TARGET`): `make_texture` refuses one
made to be sampled alone, which is what the default usage would make. A depth target holds
at most 255 layers, as SDL binds no more; `make_texture` refuses one with more.

## Bindings

`bindings_t` mirrors sokol's `sg_bindings`: vertex buffers, each bound at its own slot - a
slot may be left empty, as a pipeline's layout may pass one over (`pitch` 0) - optional index
buffer, and per stage (`vertex` / `fragment`) texture+sampler pairs, storage textures and
storage buffers, each consecutive from slot 0. The same `stage_bindings_t` is what
`apply_compute_bindings` takes. `apply_bindings()` issues the `SDL_BindGPU*` calls in the
order SDL requires. A texture without a sampler uses the default linear/clamp sampler. A
multisample texture in a sampler slot is refused with `error()`: it is drawn into and
resolved, and the single-sample texture it resolves into is the one to sample.

The counts must agree with what the shader declared in `shader_stage_description_t`
(`sampler_count`, `storage_texture_count`, `storage_buffer_count`, `uniform_buffer_count`).
The generated `*_shader.h` headers fill them from reflection; see `shaders.md` and
`shader-language.md`.

## Records

Per-draw data without a push per draw: `records_t` is a storage buffer pyco base fills from a
CPU arena, one upload per frame.

```cpp
graphics::records_t transforms = graphics::make_records(gpu, {.stride = sizeof(scene_shader::record_t), .capacity = 4096, .label = "transforms"});
// per frame, between passes (main thread)
uint32_t first = graphics::append(gpu, transforms, records, count * sizeof(records[0])); // the first record's index
bindings.vertex.storage_buffers[0] = graphics::records_buffer(gpu, transforms);           // bound once
graphics::draw_indexed(frame, 0, 36, 0, 1, first + object);                                // one draw per record ...
graphics::draw_indexed(frame, 0, 36, 0, count, first);                                     // ... or one instanced draw over them
```

The shader declares the same element (`storage_buffer_t<record_t> records @storage_buffer(0)`,
the uniform layout rules; the generated header's `record_t` is the C++ twin with
`static_assert`s) and names its record with a `uint record @record_index` vertex input:
`records[input.record]`. `first_instance` is the record index; an instanced draw's instances
get consecutive records from it, and `@instance_id` is the instance within the draw, from 0,
on every backend.

Behind `@record_index` is a per-instance vertex attribute (location `RECORD_INDEX_LOCATION`,
vertex buffer slot `RECORD_INDEX_VERTEX_BUFFER`, above what `bindings_t` reaches) fed from
one index buffer per context - `make_pipeline` adds the attribute when the shader reads it,
`apply_pipeline` binds the buffer, `draw` rejects `first_instance + instances` beyond
`RECORD_INDEX_CAPACITY`. The attribute rather than the builtin instance id because SDL's
backends disagree on the builtin (Metal's includes the base instance, D3D12's does not; SDL
documents `first_instance` as incompatible with it) while vertex fetch honours
`first_instance` everywhere; see `shaders.md`.

Lifetime: records live one frame. `end_frame` resets every set, so records appended before
`begin_frame` (an update phase) are the coming frame's. Every pass of the frame sees what was
appended before it - the not yet uploaded tail joins the frame's copy pass at `begin_pass` /
`begin_compute_pass`, cycling the buffer at the first upload after a submit (the previous frame
may still read the old backing) and appending after that. Appending inside a pass is an error.
The set grows when `append` exceeds its capacity: a larger SDL buffer under the same
`buffer_t`, so `records_buffer` never changes. `records_count` says how many are appended this
frame. `append` is main-thread only; workers fill arrays (`parallel_for`) and the main thread
appends them in one call. A compute pass that writes records for `draw_indirect` uses a plain
`BUFFER_USAGE_STORAGE_WRITE` buffer and `first_instance` in the indirect command instead.

`many_draws` draws 10 000 cubes from one `append` per frame, per draw or instanced;
`pyco-shaders-tests` renders eight records into a set made for two.

## Readback

`read_texture(texture, allocator, &image, region)` downloads a convertible color texture
into an RGBA8 `image_t` (one 2D plane); `read_texture(texture, allocator, &data, &size,
region)` downloads the region as its format's tightly packed bytes (any non-depth format -
how a tool reads an integer picking target; the `picking` example reads a 1x1 region per
click, and the whole loop). Both take `update`'s `texture_region_t`: zero sizes mean the
whole level, `layer` selects an array slice or cube face and `z` the plane of a 3D texture.
`read_buffer(buffer, allocator, &data, &size, offset, length)` downloads a byte range of a
buffer (length 0 = to the end) into the allocator; a room the allocator refuses is answered
false, `error()` saying so, the out-parameters cleared. Both submit commands of their own
and wait for them, so they see everything submitted before them (the calling thread's
implicit uploads are flushed first; uploads recorded into a still-open frame are not visible
yet) and stall the caller meanwhile: tools, tests, thumbnails. `screenshot(path)` saves a PNG
of the backbuffer: its download is recorded into the frame before the frame's submit and
waited for after it.

**A read that does not wait** is asked and collected. `request_read(commands, texture,
region)` / `request_read(commands, buffer, offset, length)` record the download into those
commands' copy pass - so it reads what they made up to that point, outside a pass as
`update` is - into a transfer buffer of the request's own; the `(gpu, ...)` overloads use the
implicit commands. The submit of the commands gives every request on them one fence.
`read_ready(gpu, request)` asks it and never waits; `read_wait` waits, submitting this
thread's implicit upload commands first when the request rides on them, and refuses one on
any other commands not yet submitted (the open frame, commands begun and held), since that
wait would never end; `read_take(gpu, request, allocator, &data, &size)` (or `&image`, RGBA8
as `read_texture` converts) refuses a request that is not ready, else copies the bytes out
and frees it - a refused room keeps it, to take again. `destroy(gpu, request)` drops one never
taken; `destroy(gpu)` frees the rest and says how many. Any thread may hold a request, one
thread at a time for all of its calls: a `read_ready` or `read_wait` on one thread while
another takes or destroys the same request would ask a fence being released. The texture or buffer read may be destroyed as soon as `request_read` returns: the
download is recorded. At most `MAXIMUM_READ_REQUESTS` (64) are untaken at once. The `picking`
example asks at the click and takes the id when it is ready, a frame or two later.

## Escape hatches

`pyco_sdl.h` gives you `graphics::sdl_device(gpu)`, `sdl_command_buffer(commands)`,
`sdl_render_pass(commands)`, `sdl_compute_pass(commands)` and the SDL objects behind any
resource handle. Anything SDL_GPU can do that the layer does not expose can be done through
them while still living inside pyco base's frame.
