// resources.cpp - buffers, textures, samplers, shaders and pipelines: make, reload, destroy,
// and the questions asked of a live one. A pipeline keeps its description so a shader reload
// can rebuild it under the same handle.

#include "internal.h"
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3dcompiler.h>
#endif

namespace pyco
{
    namespace graphics
    {

        // What a texture holds, as statistics counts it: every level by its format's blocks, times the layers
        // (a 3D texture's depth halves with its levels as its width and height do), times the samples. In 64 bits, where a
        // level alone can pass 4 GiB (texture_format_level_size answers 32).
        uint64_t _texture_bytes(texture_format_t format, uint32_t width, uint32_t height, uint32_t layers, texture_type_t type, uint32_t levels, uint32_t samples)
        {
            texture_block_t block = texture_format_block(format);
            if (texture_format_is_depth(format))
            {
                // The block table answers 0 bytes for depth, which has no uploads to size: what each holds is what SDL's
                // backends store (Metal: Depth16Unorm, Depth24Unorm_Stencil8 for both 24-bit formats, Depth32Float,
                // Depth32Float_Stencil8 at eight bytes).
                block.bytes = format == texture_format_t::depth16 ? 2 : format == texture_format_t::depth32f_stencil8 ? 8
                                                                                                                      : 4;
            }
            uint64_t bytes = 0;
            for (uint32_t level = 0; level < levels; level++)
            {
                uint64_t level_width = maximum(width >> level, 1u);
                uint64_t level_height = maximum(height >> level, 1u);
                uint64_t level_layers = type == texture_type_t::three_d ? maximum(layers >> level, 1u) : layers;
                uint64_t blocks = ((level_width + block.width - 1) / block.width) * ((level_height + block.height - 1) / block.height);
                bytes += blocks * block.bytes * level_layers;
            }
            return bytes * samples;
        }

        buffer_t make_buffer(context_t context, const buffer_description_t &description)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("make_buffer: invalid graphics context");
                return {};
            }
            PYCO_ASSERT(state->initialized);
            uint32_t size = description.size ? description.size : description.data_size;
            if (size == 0)
            {
                set_error("make_buffer: size is 0");
                return {};
            }
            SDL_GPUBufferCreateInfo info = {};
            info.size = size;
            uint32_t usage = description.usage ? description.usage : BUFFER_USAGE_VERTEX;
            if (usage & BUFFER_USAGE_VERTEX)
            {
                info.usage |= SDL_GPU_BUFFERUSAGE_VERTEX;
            }
            if (usage & BUFFER_USAGE_INDEX)
            {
                info.usage |= SDL_GPU_BUFFERUSAGE_INDEX;
            }
            if (usage & BUFFER_USAGE_STORAGE)
            {
                info.usage |= SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ;
            }
            if (usage & BUFFER_USAGE_STORAGE_WRITE)
            {
                info.usage |= SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
            }
            if (usage & BUFFER_USAGE_INDIRECT)
            {
                info.usage |= SDL_GPU_BUFFERUSAGE_INDIRECT;
            }
            SDL_GPUBuffer *buffer = SDL_CreateGPUBuffer(state->device, &info);
            if (!buffer)
            {
                set_error("SDL_CreateGPUBuffer failed: %s", SDL_GetError());
                return {};
            }
            if (description.label)
            {
                SDL_SetGPUBufferName(state->device, buffer, description.label);
            }

            _lock(state);
            handle_t handle = pool_alloc(&state->buffers);
            state->buffer_bytes += handle_is_valid(handle) ? size : 0; // statistics
            _unlock(state);
            if (!handle_is_valid(handle))
            {
                set_error("make_buffer: pool exhausted (POOL_BUFFERS = %u)", POOL_BUFFERS);
                SDL_ReleaseGPUBuffer(state->device, buffer);
                return {};
            }
            buffer_slot_t *slot = pool_get(&state->buffers, handle);
            slot->buffer = buffer;
            slot->size = size;
            slot->usage = usage; // as defaulted, as the texture keeps its own: usage 0 made a vertex buffer

            if (description.data && description.data_size)
            {
                PYCO_ASSERT(description.data_size <= size);
                commands_slot_t *commands = _implicit_commands(state);
                if (!commands || !_upload_buffer(state, commands, buffer, 0, description.data, description.data_size, false))
                {
                    destroy(state->self, buffer_t{handle});
                    return {};
                }
            }
            return {handle};
        }

        texture_t make_texture(context_t context, const texture_description_t &description)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("make_texture: invalid graphics context");
                return {};
            }
            PYCO_ASSERT(state->initialized);
            if (description.width == 0 || description.height == 0)
            {
                set_error("make_texture: zero size");
                return {};
            }
            texture_format_t format = description.format != texture_format_t::none ? description.format : texture_format_t::rgba8;
            uint32_t usage = description.usage ? description.usage : TEXTURE_USAGE_SAMPLED;
            uint32_t layers = description.type == texture_type_t::cube ? 6 : description.type == texture_type_t::two_d ? 1
                                                                                                                       : (description.layers ? description.layers : 1);
            if (description.type == texture_type_t::cube && description.width != description.height)
            {
                set_error("make_texture: a cube texture must be square (%ux%u)", description.width, description.height);
                return {};
            }
            if (description.type != texture_type_t::two_d && description.sample_count > 1)
            {
                set_error("make_texture: only 2D textures can be multisampled");
                return {};
            }
            // A multisample texture is drawn into and resolved, never sampled: SDL 3.4.20 makes one
            // with only a sampler's usage where 3.4.14 refused, and the default usage is exactly that.
            if (description.sample_count > 1 && !(usage & (TEXTURE_USAGE_COLOR_TARGET | TEXTURE_USAGE_DEPTH_TARGET)))
            {
                set_error("make_texture(%s): %u samples need a target usage (TEXTURE_USAGE_COLOR_TARGET or TEXTURE_USAGE_DEPTH_TARGET): a multisample texture is drawn into and resolved, not sampled", description.label ? description.label : "?", description.sample_count);
                return {};
            }
            // SDL binds no depth target of more than 255 layers (SDL_gpu.c, "Cannot bind a depth texture with more than
            // 255 layers!": an assertion with debug on - a message box while video is up - and without it the target's
            // eight-bit layer cuts the index): refused where it is made, so no pass ever meets one.
            if ((usage & TEXTURE_USAGE_DEPTH_TARGET) && layers > UINT8_MAX)
            {
                set_error("make_texture(%s): a depth target holds at most %u layers, %u were asked for", description.label ? description.label : "?", (uint32_t)UINT8_MAX, layers);
                return {};
            }

            SDL_GPUTextureCreateInfo info = {};
            info.type = _texture_type_to_sdl(description.type);
            info.format = _texture_format_to_sdl(format);
            info.width = description.width;
            info.height = description.height;
            info.layer_count_or_depth = layers;
            info.num_levels = description.mipmap_levels ? description.mipmap_levels : 1;
            info.sample_count = _sample_count_to_sdl(description.sample_count);
            if (usage & TEXTURE_USAGE_SAMPLED)
            {
                info.usage |= SDL_GPU_TEXTUREUSAGE_SAMPLER;
            }
            if (usage & TEXTURE_USAGE_COLOR_TARGET)
            {
                info.usage |= SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
            }
            if (usage & TEXTURE_USAGE_DEPTH_TARGET)
            {
                info.usage |= SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
            }
            if (usage & TEXTURE_USAGE_STORAGE_READ)
            {
                info.usage |= SDL_GPU_TEXTUREUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ;
            }
            if (usage & TEXTURE_USAGE_STORAGE_WRITE)
            {
                info.usage |= SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
            }

            SDL_GPUTexture *texture = SDL_CreateGPUTexture(state->device, &info);
            if (!texture)
            {
                set_error("SDL_CreateGPUTexture failed: %s", SDL_GetError());
                return {};
            }
            if (description.label)
            {
                SDL_SetGPUTextureName(state->device, texture, description.label);
            }

            uint64_t bytes = _texture_bytes(format, description.width, description.height, layers, description.type, info.num_levels, description.sample_count ? description.sample_count : 1);
            _lock(state);
            handle_t handle = pool_alloc(&state->textures);
            state->texture_bytes += handle_is_valid(handle) ? bytes : 0; // statistics
            _unlock(state);
            if (!handle_is_valid(handle))
            {
                set_error("make_texture: pool exhausted (POOL_TEXTURES = %u)", POOL_TEXTURES);
                SDL_ReleaseGPUTexture(state->device, texture);
                return {};
            }
            texture_slot_t *slot = pool_get(&state->textures, handle);
            slot->texture = texture;
            slot->width = description.width;
            slot->height = description.height;
            slot->layers = layers;
            slot->type = description.type;
            slot->format = format;
            slot->usage = usage;
            slot->mipmap_levels = info.num_levels;
            slot->sample_count = description.sample_count ? description.sample_count : 1;
            slot->bytes = bytes;

            if (description.data && description.data_size)
            {
                commands_slot_t *commands = _implicit_commands(state);
                if (!commands || !_upload_texture(state, commands, slot, description.data, description.data_size))
                {
                    destroy(state->self, texture_t{handle});
                    return {};
                }
            }
            return {handle};
        }

        // **A name into a frame capture**: a label reaches an object through its create properties, which
        // the backends read for pipelines, compute pipelines, samplers (Metal, Vulkan) and shaders (Vulkan alone) - no
        // backend reads one for a transfer buffer. 0 for no label; destroyed again once the object is made.
        static SDL_PropertiesID _name_properties(const char *property, const char *label)
        {
            if (!label || !label[0])
            {
                return 0;
            }
            SDL_PropertiesID properties = SDL_CreateProperties();
            if (properties)
            {
                SDL_SetStringProperty(properties, property, label);
            }
            return properties;
        }

        sampler_t make_sampler(context_t context, const sampler_description_t &description)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("make_sampler: invalid graphics context");
                return {};
            }
            PYCO_ASSERT(state->initialized);
            SDL_GPUSamplerCreateInfo info = {};
            info.min_filter = _filter_to_sdl(description.minification_filter);
            info.mag_filter = _filter_to_sdl(description.magnification_filter);
            info.mipmap_mode = description.mipmap_filter == filter_t::nearest ? SDL_GPU_SAMPLERMIPMAPMODE_NEAREST : SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
            info.address_mode_u = _wrap_to_sdl(description.wrap_u);
            info.address_mode_v = _wrap_to_sdl(description.wrap_v);
            info.address_mode_w = _wrap_to_sdl(description.wrap_w);
            info.max_anisotropy = description.maximum_anisotropy;
            info.enable_anisotropy = description.maximum_anisotropy > 1.0f;
            info.compare_op = _compare_to_sdl(description.compare, SDL_GPU_COMPAREOP_NEVER);
            info.enable_compare = description.compare != compare_t::unset;
            info.min_lod = description.minimum_mipmap_level;
            info.max_lod = description.maximum_mipmap_level > 0.0f ? description.maximum_mipmap_level : 1000.0f; // 0 -> no limit
            info.mip_lod_bias = description.mipmap_bias;
            info.props = _name_properties(SDL_PROP_GPU_SAMPLER_CREATE_NAME_STRING, description.label);

            SDL_GPUSampler *sampler = SDL_CreateGPUSampler(state->device, &info);
            SDL_DestroyProperties(info.props);
            if (!sampler)
            {
                set_error("SDL_CreateGPUSampler failed: %s", SDL_GetError());
                return {};
            }
            _lock(state);
            handle_t handle = pool_alloc(&state->samplers);
            _unlock(state);
            if (!handle_is_valid(handle))
            {
                set_error("make_sampler: pool exhausted (POOL_SAMPLERS = %u)", POOL_SAMPLERS);
                SDL_ReleaseGPUSampler(state->device, sampler);
                return {};
            }
            pool_get(&state->samplers, handle)->sampler = sampler;
            return {handle};
        }

#if defined(_WIN32)
        // HLSL -> DXBC through the d3dcompiler_47.dll every Windows 10+ install has. Loaded
        // at runtime so nothing links against it.
        typedef HRESULT(WINAPI *d3d_compile_function_t)(LPCVOID source, SIZE_T source_size, LPCSTR source_name, const D3D_SHADER_MACRO *defines, ID3DInclude *include, LPCSTR entry_point, LPCSTR target, UINT flags1, UINT flags2, ID3DBlob **code, ID3DBlob **errors);

        static ID3DBlob *_compile_hlsl(graphics_context_t *state, shader_code_t hlsl, SDL_GPUShaderStage sdl_stage, bool compute, const char *entry_point, const char *label)
        {
            static d3d_compile_function_t d3d_compile = nullptr;
            if (!d3d_compile)
            {
                HMODULE module = LoadLibraryA("d3dcompiler_47.dll");
                if (module)
                {
                    d3d_compile = (d3d_compile_function_t)GetProcAddress(module, "D3DCompile");
                }
                if (!d3d_compile)
                {
                    set_error("make_shader(%s): d3dcompiler_47.dll is not available", label ? label : "?");
                    return nullptr;
                }
            }
            ID3DBlob *code = nullptr;
            ID3DBlob *errors = nullptr;
            UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
            const char *profile = compute ? "cs_5_1" : (sdl_stage == SDL_GPU_SHADERSTAGE_VERTEX ? "vs_5_1" : "ps_5_1");
            HRESULT result = d3d_compile(hlsl.data, hlsl.size, label, nullptr, nullptr, entry_point, profile, flags, 0, &code, &errors);
            if (FAILED(result))
            {
                set_error("make_shader(%s): HLSL compilation failed:\n%s", label ? label : "?", errors ? (const char *)errors->GetBufferPointer() : "unknown error");
                if (errors)
                {
                    errors->Release();
                }
                return nullptr;
            }
            if (errors)
            {
                errors->Release();
            }
            return code;
        }
#endif

        // Picks the code the device can take, compiling HLSL on Windows. `dxbc` must be
        // released by the caller after the SDL object is created.
        struct selected_code_t
        {
            SDL_GPUShaderFormat format;
            const Uint8 *code;
            size_t size;
            const char *default_entry_point;
#if defined(_WIN32)
            ID3DBlob *dxbc;
#endif
        };

        static bool _select_shader_code(graphics_context_t *state, selected_code_t *selected, shader_code_t spirv, shader_code_t dxil, shader_code_t msl, shader_code_t hlsl, const char *entry_point, SDL_GPUShaderStage sdl_stage, bool compute, const char *label)
        {
            *selected = {};
            selected->default_entry_point = "main";
            if ((state->shader_formats & SHADER_FORMAT_MSL) && msl.data)
            {
                selected->format = SDL_GPU_SHADERFORMAT_MSL;
                selected->code = (const Uint8 *)msl.data;
                selected->size = msl.size;
                selected->default_entry_point = "main0"; // SDL_shadercross convention
                return true;
            }
#if defined(_WIN32)
            if ((state->shader_formats & SHADER_FORMAT_DXBC) && hlsl.data)
            {
                selected->dxbc = _compile_hlsl(state, hlsl, sdl_stage, compute, entry_point ? entry_point : "main", label);
                if (!selected->dxbc)
                {
                    return false;
                }
                selected->format = SDL_GPU_SHADERFORMAT_DXBC;
                selected->code = (const Uint8 *)selected->dxbc->GetBufferPointer();
                selected->size = selected->dxbc->GetBufferSize();
                return true;
            }
#else
            PYCO_UNUSED(hlsl);
            PYCO_UNUSED(entry_point);
            PYCO_UNUSED(sdl_stage);
            PYCO_UNUSED(compute);
#endif
            if ((state->shader_formats & SHADER_FORMAT_DXIL) && dxil.data)
            {
                selected->format = SDL_GPU_SHADERFORMAT_DXIL;
                selected->code = (const Uint8 *)dxil.data;
                selected->size = dxil.size;
                return true;
            }
            if ((state->shader_formats & SHADER_FORMAT_SPIRV) && spirv.data)
            {
                selected->format = SDL_GPU_SHADERFORMAT_SPIRV;
                selected->code = (const Uint8 *)spirv.data;
                selected->size = spirv.size;
                return true;
            }
            set_error("%s(%s): no shader code for a supported format (device supports 0x%x)", compute ? "make_compute_pipeline" : "make_shader", label ? label : "?", state->shader_formats);
            return false;
        }

        static void _release_selected_code(selected_code_t *selected)
        {
#if defined(_WIN32)
            if (selected->dxbc)
            {
                selected->dxbc->Release();
            }
#endif
            *selected = {};
        }

        static SDL_GPUShader *_make_shader_stage(graphics_context_t *state, const shader_stage_description_t &stage, SDL_GPUShaderStage sdl_stage, const char *label)
        {
            selected_code_t selected = {};
            if (!_select_shader_code(state, &selected, stage.spirv, stage.dxil, stage.msl, stage.hlsl, stage.entry_point, sdl_stage, false, label))
            {
                return nullptr;
            }
            SDL_GPUShaderCreateInfo info = {};
            info.format = selected.format;
            info.code = selected.code;
            info.code_size = selected.size;
            info.entrypoint = stage.entry_point ? stage.entry_point : selected.default_entry_point;
            info.stage = sdl_stage;
            info.num_samplers = stage.sampler_count;
            info.num_storage_textures = stage.storage_texture_count;
            info.num_storage_buffers = stage.storage_buffer_count;
            info.num_uniform_buffers = stage.uniform_buffer_count;
            info.props = _name_properties(SDL_PROP_GPU_SHADER_CREATE_NAME_STRING, label);

            SDL_GPUShader *shader = SDL_CreateGPUShader(state->device, &info);
            SDL_DestroyProperties(info.props);
            if (!shader)
            {
                set_error("SDL_CreateGPUShader(%s) failed: %s", label ? label : "?", SDL_GetError());
            }
            _release_selected_code(&selected);
            return shader;
        }

        // A shader's two stages and what they declare, counted, its one holder the shader's handle.
        static shader_stages_t *_make_stages(graphics_context_t *state, const shader_description_t &description)
        {
            SDL_GPUShader *vertex = _make_shader_stage(state, description.vertex, SDL_GPU_SHADERSTAGE_VERTEX, description.label);
            if (!vertex)
            {
                return nullptr;
            }
            SDL_GPUShader *fragment = _make_shader_stage(state, description.fragment, SDL_GPU_SHADERSTAGE_FRAGMENT, description.label);
            if (!fragment)
            {
                SDL_ReleaseGPUShader(state->device, vertex);
                return nullptr;
            }
            shader_stages_t *stages = allocate_struct<shader_stages_t>(state->allocator);
            if (!stages)
            {
                set_error("make_shader(%s): the room for its stages was refused", description.label ? description.label : "?");
                SDL_ReleaseGPUShader(state->device, vertex);
                SDL_ReleaseGPUShader(state->device, fragment);
                return nullptr;
            }
            *stages = {};
            stages->vertex = vertex;
            stages->fragment = fragment;
            stages->record_index = description.vertex.record_index;
            stages->vertex_counts = {description.vertex.sampler_count, description.vertex.storage_texture_count, description.vertex.storage_buffer_count};
            stages->fragment_counts = {description.fragment.sampler_count, description.fragment.storage_texture_count, description.fragment.storage_buffer_count};
            stages->holders = 1;
            return stages;
        }

        void _release_stages(graphics_context_t *state, shader_stages_t *stages)
        {
            if (!stages)
            {
                return;
            }
            _lock(state);
            bool last = --stages->holders == 0;
            _unlock(state);
            if (!last)
            {
                return;
            }
            SDL_ReleaseGPUShader(state->device, stages->vertex);
            SDL_ReleaseGPUShader(state->device, stages->fragment);
            free(state->allocator, stages, sizeof(*stages));
        }

        static void _hold_stages(graphics_context_t *state, shader_stages_t *stages)
        {
            _lock(state);
            stages->holders++;
            _unlock(state);
        }

        shader_t make_shader(context_t context, const shader_description_t &description)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("make_shader: invalid graphics context");
                return {};
            }
            PYCO_ASSERT(state->initialized);
            shader_stages_t *stages = _make_stages(state, description);
            if (!stages)
            {
                return {};
            }
            _lock(state);
            handle_t handle = pool_alloc(&state->shaders);
            _unlock(state);
            if (!handle_is_valid(handle))
            {
                set_error("make_shader: pool exhausted (POOL_SHADERS = %u)", POOL_SHADERS);
                _release_stages(state, stages);
                return {};
            }
            pool_get(&state->shaders, handle)->stages = stages;
            return {handle};
        }

        pass_shape_t _pass_shape(const pass_info_t &info)
        {
            pass_shape_t shape = {};
            shape.color_count = minimum(info.color_count, MAXIMUM_COLOR_TARGETS);
            for (uint32_t slot_index = 0; slot_index < shape.color_count; slot_index++)
            {
                shape.color_formats[slot_index] = info.color_formats[slot_index];
            }
            shape.depth_format = info.depth_format;
            shape.sample_count = info.sample_count ? info.sample_count : 1;
            return shape;
        }

        static bool _shapes_equal(const pass_shape_t &first, const pass_shape_t &second)
        {
            if (first.color_count != second.color_count || first.depth_format != second.depth_format || first.sample_count != second.sample_count)
            {
                return false;
            }
            for (uint32_t slot_index = 0; slot_index < first.color_count; slot_index++)
            {
                if (first.color_formats[slot_index] != second.color_formats[slot_index])
                {
                    return false;
                }
            }
            return true;
        }

        // A shape in words, for the errors that name one: "2 color target(s) of format 5, 5, depth format 26, 4 sample(s)".
        static const char *_shape_words(const pass_shape_t &shape)
        {
            char colors[64] = "";
            uint32_t written = 0;
            for (uint32_t slot_index = 0; slot_index < shape.color_count && written < sizeof(colors); slot_index++)
            {
                int length = snprintf(colors + written, sizeof(colors) - written, "%s%u", slot_index ? ", " : "", (uint32_t)shape.color_formats[slot_index]);
                written += length > 0 ? (uint32_t)length : 0;
            }
            return string_format(allocator_temporary(), "%u color target(s)%s%s, depth format %u, %u sample(s)", shape.color_count, shape.color_count ? " of format " : "", colors, (uint32_t)shape.depth_format, shape.sample_count);
        }

        // **What the description sets must agree with the pass; what it leaves unset follows it**. False
        // + error() naming both where they disagree: such a pipeline draws nothing in that pass.
        static bool _description_fits(const pipeline_description_t &description, const pass_shape_t &shape, const char *function)
        {
            const char *label = description.label ? description.label : "?";
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_COLOR_TARGETS; slot_index++)
            {
                texture_format_t format = description.color_target_formats[slot_index];
                if (format == texture_format_t::none)
                {
                    continue;
                }
                if (slot_index >= shape.color_count)
                {
                    set_error("%s(%s): color target %u is set (format %u) but the pass has %s", function, label, slot_index, (uint32_t)format, _shape_words(shape));
                    return false;
                }
                if (format != shape.color_formats[slot_index])
                {
                    set_error("%s(%s): color target %u is format %u, the pass's is %u (%s)", function, label, slot_index, (uint32_t)format, (uint32_t)shape.color_formats[slot_index], _shape_words(shape));
                    return false;
                }
            }
            if (description.depth_format != texture_format_t::none && description.depth_format != shape.depth_format)
            {
                set_error("%s(%s): the depth format is %u, the pass's is %u (%s)", function, label, (uint32_t)description.depth_format, (uint32_t)shape.depth_format, _shape_words(shape));
                return false;
            }
            if ((description.depth_test || description.stencil_test) && shape.depth_format == texture_format_t::none)
            {
                set_error("%s(%s): %s needs a depth target, and the pass has none (%s)", function, label, description.depth_test ? "depth_test" : "stencil_test", _shape_words(shape));
                return false;
            }
            if (description.stencil_test && shape.depth_format != texture_format_t::depth24_stencil8 && shape.depth_format != texture_format_t::depth32f_stencil8)
            {
                set_error("%s(%s): stencil_test needs a depth format with stencil (depth24_stencil8 / depth32f_stencil8), the pass's is %u", function, label, (uint32_t)shape.depth_format);
                return false;
            }
            if (description.sample_count && description.sample_count != shape.sample_count)
            {
                set_error("%s(%s): the sample count is %u, the pass's is %u (%s)", function, label, description.sample_count, shape.sample_count, _shape_words(shape));
                return false;
            }
            return true;
        }

        // The SDL pipeline for a description over the given stages in one pass shape; null + error() on failure. The
        // shape is the pass's, the description already found to fit it.
        static SDL_GPUGraphicsPipeline *_create_pipeline(graphics_context_t *state, const pipeline_description_t &description, const shader_stages_t *stages, const pass_shape_t &shape)
        {
            SDL_GPUVertexBufferDescription vertex_buffer_descriptions[MAXIMUM_VERTEX_BUFFERS + 1]; // + the record index
            uint32_t vertex_buffer_count = 0;
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_VERTEX_BUFFERS; slot_index++)
            {
                const vertex_buffer_layout_t &layout = description.vertex_buffers[slot_index];
                if (layout.pitch == 0)
                {
                    continue;
                }
                vertex_buffer_descriptions[vertex_buffer_count].slot = slot_index;
                vertex_buffer_descriptions[vertex_buffer_count].pitch = layout.pitch;
                vertex_buffer_descriptions[vertex_buffer_count].input_rate = layout.per_instance ? SDL_GPU_VERTEXINPUTRATE_INSTANCE : SDL_GPU_VERTEXINPUTRATE_VERTEX;
                vertex_buffer_descriptions[vertex_buffer_count].instance_step_rate = 0;
                vertex_buffer_count++;
            }

            SDL_GPUVertexAttribute attributes[MAXIMUM_VERTEX_ATTRIBUTES + 1]; // + the record index
            uint32_t attribute_count = 0;
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_VERTEX_ATTRIBUTES; slot_index++)
            {
                const vertex_attribute_t &attr = description.vertex_attributes[slot_index];
                if (attr.format == vertex_format_t::none)
                {
                    continue;
                }
                attributes[attribute_count].location = attr.location;
                attributes[attribute_count].buffer_slot = attr.buffer_slot;
                attributes[attribute_count].format = _vertex_format_to_sdl(attr.format);
                attributes[attribute_count].offset = attr.offset;
                attribute_count++;
            }
            if (stages->record_index)
            {
                // the draw's record index, one uint per instance from the context's index buffer (records_t)
                vertex_buffer_descriptions[vertex_buffer_count].slot = RECORD_INDEX_VERTEX_BUFFER;
                vertex_buffer_descriptions[vertex_buffer_count].pitch = sizeof(uint32_t);
                vertex_buffer_descriptions[vertex_buffer_count].input_rate = SDL_GPU_VERTEXINPUTRATE_INSTANCE;
                vertex_buffer_descriptions[vertex_buffer_count].instance_step_rate = 0;
                vertex_buffer_count++;
                attributes[attribute_count].location = RECORD_INDEX_LOCATION;
                attributes[attribute_count].buffer_slot = RECORD_INDEX_VERTEX_BUFFER;
                attributes[attribute_count].format = SDL_GPU_VERTEXELEMENTFORMAT_UINT;
                attributes[attribute_count].offset = 0;
                attribute_count++;
            }

            SDL_GPUColorTargetDescription color_targets[MAXIMUM_COLOR_TARGETS];
            for (uint32_t slot_index = 0; slot_index < shape.color_count; slot_index++)
            {
                texture_format_t format = shape.color_formats[slot_index];
                SDL_GPUColorTargetDescription &color_target = color_targets[slot_index];
                color_target = {};
                color_target.format = _texture_format_to_sdl(format);
                const blend_t &blend = description.blend[slot_index];
                if (blend.enabled && texture_format_is_integer(format))
                {
                    set_error("make_pipeline(%s): blending needs a float-typed color target, target %u has integer format %u", description.label ? description.label : "?", slot_index, (uint32_t)format);
                    return nullptr;
                }
                color_target.blend_state.enable_blend = blend.enabled;
                color_target.blend_state.src_color_blendfactor = _blend_factor_to_sdl(blend.source_color, SDL_GPU_BLENDFACTOR_SRC_ALPHA);
                color_target.blend_state.dst_color_blendfactor = _blend_factor_to_sdl(blend.destination_color, SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA);
                color_target.blend_state.color_blend_op = _blend_op_to_sdl(blend.color_operation);
                color_target.blend_state.src_alpha_blendfactor = _blend_factor_to_sdl(blend.source_alpha, SDL_GPU_BLENDFACTOR_ONE);
                color_target.blend_state.dst_alpha_blendfactor = _blend_factor_to_sdl(blend.destination_alpha, SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA);
                color_target.blend_state.alpha_blend_op = _blend_op_to_sdl(blend.alpha_operation);
                // SDL applies the mask only when it is enabled, so an unset (0) mask stays "write
                // everything" by leaving it off; COLOR_WRITE_NONE is a real mask of no channels.
                if (blend.write_mask)
                {
                    SDL_GPUColorComponentFlags mask = 0;
                    mask |= (blend.write_mask & COLOR_WRITE_RED) ? SDL_GPU_COLORCOMPONENT_R : 0;
                    mask |= (blend.write_mask & COLOR_WRITE_GREEN) ? SDL_GPU_COLORCOMPONENT_G : 0;
                    mask |= (blend.write_mask & COLOR_WRITE_BLUE) ? SDL_GPU_COLORCOMPONENT_B : 0;
                    mask |= (blend.write_mask & COLOR_WRITE_ALPHA) ? SDL_GPU_COLORCOMPONENT_A : 0;
                    color_target.blend_state.enable_color_write_mask = true;
                    color_target.blend_state.color_write_mask = mask;
                }
            }

            SDL_GPUGraphicsPipelineCreateInfo info = {};
            info.vertex_shader = stages->vertex;
            info.fragment_shader = stages->fragment;
            info.vertex_input_state.vertex_buffer_descriptions = vertex_buffer_descriptions;
            info.vertex_input_state.num_vertex_buffers = vertex_buffer_count;
            info.vertex_input_state.vertex_attributes = attributes;
            info.vertex_input_state.num_vertex_attributes = attribute_count;
            info.primitive_type = _primitive_to_sdl(description.primitive);
            info.rasterizer_state.fill_mode = description.wireframe ? SDL_GPU_FILLMODE_LINE : SDL_GPU_FILLMODE_FILL;
            info.rasterizer_state.cull_mode = description.cull == cull_t::back ? SDL_GPU_CULLMODE_BACK : description.cull == cull_t::front ? SDL_GPU_CULLMODE_FRONT
                                                                                                                                           : SDL_GPU_CULLMODE_NONE;
            info.rasterizer_state.front_face = description.front_face == face_t::clockwise ? SDL_GPU_FRONTFACE_CLOCKWISE : SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
            info.rasterizer_state.enable_depth_bias = description.depth_bias_constant != 0.0f || description.depth_bias_slope != 0.0f;
            info.rasterizer_state.depth_bias_constant_factor = description.depth_bias_constant;
            info.rasterizer_state.depth_bias_slope_factor = description.depth_bias_slope;
            info.rasterizer_state.depth_bias_clamp = description.depth_bias_clamp;
            info.rasterizer_state.enable_depth_clip = !description.depth_clamp;
            info.multisample_state.sample_count = _sample_count_to_sdl(shape.sample_count);
            info.depth_stencil_state.enable_depth_test = description.depth_test;
            info.depth_stencil_state.enable_depth_write = description.depth_write;
            info.depth_stencil_state.compare_op = _compare_to_sdl(description.depth_compare, SDL_GPU_COMPAREOP_LESS);
            info.depth_stencil_state.enable_stencil_test = description.stencil_test;
            if (description.stencil_test)
            {
                info.depth_stencil_state.front_stencil_state = _stencil_face_to_sdl(description.stencil_front);
                info.depth_stencil_state.back_stencil_state = _stencil_face_to_sdl(description.stencil_two_sided ? description.stencil_back : description.stencil_front);
                info.depth_stencil_state.compare_mask = description.stencil_read_mask ? description.stencil_read_mask : 0xff;
                info.depth_stencil_state.write_mask = description.stencil_write_mask ? description.stencil_write_mask : 0xff;
            }
            info.target_info.color_target_descriptions = color_targets;
            info.target_info.num_color_targets = shape.color_count;
            info.target_info.has_depth_stencil_target = shape.depth_format != texture_format_t::none;
            info.target_info.depth_stencil_format = _texture_format_to_sdl(shape.depth_format);

            info.props = _name_properties(SDL_PROP_GPU_GRAPHICSPIPELINE_CREATE_NAME_STRING, description.label);
            SDL_GPUGraphicsPipeline *pipeline = SDL_CreateGPUGraphicsPipeline(state->device, &info);
            SDL_DestroyProperties(info.props);
            if (!pipeline)
            {
                set_error("SDL_CreateGPUGraphicsPipeline(%s) failed for %s: %s", description.label ? description.label : "?", _shape_words(shape), SDL_GetError());
            }
            return pipeline;
        }

        SDL_GPUGraphicsPipeline *_pipeline_for_shape(graphics_context_t *state, pipeline_slot_t *slot, const pass_shape_t &shape, const char *function, bool *built)
        {
            *built = false;
            int32_t count = atomic_load(&slot->shape_count);
            for (int32_t shape_index = 0; shape_index < count; shape_index++)
            {
                if (_shapes_equal(slot->shapes[shape_index].shape, shape))
                {
                    return slot->shapes[shape_index].pipeline;
                }
            }
            if (!_description_fits(slot->description, shape, function))
            {
                return nullptr;
            }
            // Built under the lock, looked for again first: two threads meeting one new shape build it once.
            _lock(state);
            SDL_GPUGraphicsPipeline *pipeline = nullptr;
            count = atomic_load(&slot->shape_count);
            for (int32_t shape_index = 0; shape_index < count && !pipeline; shape_index++)
            {
                if (_shapes_equal(slot->shapes[shape_index].shape, shape))
                {
                    pipeline = slot->shapes[shape_index].pipeline;
                }
            }
            if (!pipeline && (uint32_t)count >= MAXIMUM_PIPELINE_SHAPES)
            {
                set_error("%s(%s): the pipeline is built for MAXIMUM_PIPELINE_SHAPES (%u) pass shapes already, and this pass is another: %s", function, slot->label, MAXIMUM_PIPELINE_SHAPES, _shape_words(shape));
            }
            else if (!pipeline)
            {
                pipeline = _create_pipeline(state, slot->description, slot->stages, shape);
                if (pipeline)
                {
                    slot->shapes[count] = {shape, pipeline};
                    atomic_store(&slot->shape_count, count + 1); // after the entry: a reader that sees the count sees it
                    *built = true;
                }
            }
            _unlock(state);
            return pipeline;
        }

        // **The first shape, where every part of it is known**: the description's own, the
        // unset parts from a claimed window - the frame's current one on its thread, else the first claimed - when there
        // is one. A color target past 0 left unset below a set one, or no target 0 with no window, leaves the shape
        // unknown, and nothing is built until a pass shows it. A depth left unset with no depth or stencil test is none,
        // samples left unset are the window's for a backbuffer pipeline and 1 otherwise: neither can make a build fail
        // that the real pass would not, and a pass of another shape builds its own.
        static bool _first_shape(graphics_context_t *state, const pipeline_description_t &description, pass_shape_t *shape)
        {
            window_state_t *window = _format_window(state);
            *shape = {};
            uint32_t count = 0;
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_COLOR_TARGETS; slot_index++)
            {
                count = description.color_target_formats[slot_index] != texture_format_t::none ? slot_index + 1 : count;
            }
            if (!count && window)
            {
                count = 1; // the backbuffer
            }
            if (!count)
            {
                return false;
            }
            shape->color_count = count;
            for (uint32_t slot_index = 0; slot_index < count; slot_index++)
            {
                texture_format_t format = description.color_target_formats[slot_index];
                if (format == texture_format_t::none)
                {
                    if (slot_index != 0 || !window)
                    {
                        return false;
                    }
                    format = window->swapchain_format;
                }
                shape->color_formats[slot_index] = format;
            }
            shape->depth_format = description.depth_format;
            if (shape->depth_format == texture_format_t::none && (description.depth_test || description.stencil_test))
            {
                if (!window || window->depth_format == texture_format_t::none)
                {
                    return false;
                }
                shape->depth_format = window->depth_format;
            }
            shape->sample_count = description.sample_count ? description.sample_count : description.color_target_formats[0] == texture_format_t::none && window ? window->sample_count
                                                                                                                                                                : 1;
            return true;
        }

        pipeline_t make_pipeline(context_t context, const pipeline_description_t &description)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("make_pipeline: invalid graphics context");
                return {};
            }
            PYCO_ASSERT(state->initialized);
            const char *label = description.label ? description.label : "?";
            shader_slot_t *shader = _shader_slot(state, description.shader);
            if (!shader)
            {
                set_error("make_pipeline(%s): invalid shader handle", label);
                return {};
            }
            // pyco base's own checks, which need no pass
            if (shader->stages->record_index)
            {
                for (uint32_t slot_index = 0; slot_index < MAXIMUM_VERTEX_ATTRIBUTES; slot_index++)
                {
                    if (description.vertex_attributes[slot_index].format != vertex_format_t::none && description.vertex_attributes[slot_index].location == RECORD_INDEX_LOCATION)
                    {
                        set_error("make_pipeline(%s): attribute location %u is reserved for @record_index", label, RECORD_INDEX_LOCATION);
                        return {};
                    }
                }
            }
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_COLOR_TARGETS; slot_index++)
            {
                if (description.blend[slot_index].enabled && texture_format_is_integer(description.color_target_formats[slot_index]))
                {
                    set_error("make_pipeline(%s): blending needs a float-typed color target, target %u has integer format %u", label, slot_index, (uint32_t)description.color_target_formats[slot_index]);
                    return {};
                }
            }
            if (description.stencil_test && description.depth_format != texture_format_t::none && description.depth_format != texture_format_t::depth24_stencil8 && description.depth_format != texture_format_t::depth32f_stencil8)
            {
                set_error("make_pipeline(%s): stencil_test needs a depth format with stencil (depth24_stencil8 / depth32f_stencil8), got %u", label, (uint32_t)description.depth_format);
                return {};
            }
            if (shader->stages->record_index && !_ensure_record_indices(state))
            {
                return {};
            }
            _lock(state);
            handle_t handle = pool_alloc(&state->pipelines);
            _unlock(state);
            if (!handle_is_valid(handle))
            {
                set_error("make_pipeline: pool exhausted (POOL_PIPELINES = %u)", POOL_PIPELINES);
                return {};
            }
            pipeline_slot_t *slot = pool_get(&state->pipelines, handle);
            slot->description = description;
            snprintf(slot->label, sizeof(slot->label), "%s", description.label ? description.label : "");
            slot->description.label = slot->label;
            slot->stages = shader->stages;
            _hold_stages(state, slot->stages);
            pass_shape_t first = {};
            bool built = false;
            if (_first_shape(state, description, &first) && !_pipeline_for_shape(state, slot, first, "make_pipeline", &built))
            {
                destroy(context, pipeline_t{handle}); // the description is wrong for the shape it names: refused where it is made
                return {};
            }
            return {handle};
        }

        bool prepare(context_t context, pipeline_t pipeline, const pass_info_t &pass)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("prepare: invalid graphics context");
                return false;
            }
            pipeline_slot_t *slot = _pipeline_slot(state, pipeline);
            if (!slot)
            {
                set_error("prepare: invalid pipeline handle");
                return false;
            }
            bool built = false;
            return _pipeline_for_shape(state, slot, _pass_shape(pass), "prepare", &built) != nullptr;
        }

        // Replaces the shader's stages under the same handle and rebuilds every shape of every pipeline made from it. All
        // or nothing: on any failure the old stages and pipelines stay. Never while another thread records with them.
        bool reload(context_t context, shader_t shader, const shader_description_t &description)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("reload: invalid graphics context");
                return false;
            }
            shader_slot_t *slot = _shader_slot(state, shader);
            if (!slot)
            {
                set_error("reload(%s): invalid shader handle", description.label ? description.label : "?");
                return false;
            }
            // The counts and @record_index with the stages: apply_bindings checks the counts, and a
            // reload that adds @record_index needs the index buffer its pipelines will declare.
            shader_stages_t *fresh = _make_stages(state, description);
            if (!fresh)
            {
                return false;
            }
            if (fresh->record_index && !_ensure_record_indices(state))
            {
                _release_stages(state, fresh);
                return false;
            }
            shader_stages_t *old = slot->stages;
            const uint32_t shapes = state->pipelines.capacity * MAXIMUM_PIPELINE_SHAPES;
            SDL_GPUGraphicsPipeline **rebuilt = allocate_array<SDL_GPUGraphicsPipeline *>(allocator_temporary(), shapes);
            if (!rebuilt)
            {
                set_error("reload(%s): the room to rebuild its pipelines was refused", description.label ? description.label : "?");
                _release_stages(state, fresh);
                return false;
            }
            memset(rebuilt, 0, sizeof(SDL_GPUGraphicsPipeline *) * shapes);
            bool ok = true;
            for (uint32_t slot_index = 0; slot_index < state->pipelines.capacity && ok; slot_index++)
            {
                pipeline_slot_t *pipeline_slot = &state->pipelines.items[slot_index];
                if (pipeline_slot->stages != old)
                {
                    continue;
                }
                int32_t count = atomic_load(&pipeline_slot->shape_count);
                for (int32_t shape_index = 0; shape_index < count && ok; shape_index++)
                {
                    SDL_GPUGraphicsPipeline *made = _create_pipeline(state, pipeline_slot->description, fresh, pipeline_slot->shapes[shape_index].shape);
                    rebuilt[slot_index * MAXIMUM_PIPELINE_SHAPES + shape_index] = made;
                    ok = made != nullptr;
                }
            }
            if (!ok)
            {
                for (uint32_t index = 0; index < shapes; index++)
                {
                    if (rebuilt[index])
                    {
                        SDL_ReleaseGPUGraphicsPipeline(state->device, rebuilt[index]);
                    }
                }
                _release_stages(state, fresh);
                return false;
            }
            for (uint32_t slot_index = 0; slot_index < state->pipelines.capacity; slot_index++)
            {
                pipeline_slot_t *pipeline_slot = &state->pipelines.items[slot_index];
                if (pipeline_slot->stages != old)
                {
                    continue;
                }
                int32_t count = atomic_load(&pipeline_slot->shape_count);
                for (int32_t shape_index = 0; shape_index < count; shape_index++)
                {
                    SDL_ReleaseGPUGraphicsPipeline(state->device, pipeline_slot->shapes[shape_index].pipeline); // SDL defers it until in-flight frames are done
                    pipeline_slot->shapes[shape_index].pipeline = rebuilt[slot_index * MAXIMUM_PIPELINE_SHAPES + shape_index];
                }
                pipeline_slot->stages = fresh;
                _hold_stages(state, fresh);
                _release_stages(state, old);
            }
            slot->stages = fresh; // the shader's own holding, made with the record
            _release_stages(state, old);
            return true;
        }

        void destroy(context_t context, buffer_t buffer)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("destroy: invalid graphics context");
                return;
            }
            buffer_slot_t *slot = _buffer_slot(state, buffer);
            if (!slot)
            {
                return;
            }
            SDL_ReleaseGPUBuffer(state->device, slot->buffer);
            _lock(state);
            state->buffer_bytes -= slot->size;
            pool_release(&state->buffers, buffer.handle);
            _unlock(state);
        }

        void destroy(context_t context, texture_t texture)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("destroy: invalid graphics context");
                return;
            }
            texture_slot_t *slot = _texture_slot(state, texture);
            if (!slot)
            {
                return;
            }
            SDL_ReleaseGPUTexture(state->device, slot->texture);
            _lock(state);
            state->texture_bytes -= slot->bytes;
            pool_release(&state->textures, texture.handle);
            _unlock(state);
        }

        void destroy(context_t context, sampler_t sampler)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("destroy: invalid graphics context");
                return;
            }
            sampler_slot_t *slot = _sampler_slot(state, sampler);
            if (!slot)
            {
                return;
            }
            SDL_ReleaseGPUSampler(state->device, slot->sampler);
            _lock(state);
            pool_release(&state->samplers, sampler.handle);
            _unlock(state);
        }

        void destroy(context_t context, shader_t shader)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("destroy: invalid graphics context");
                return;
            }
            shader_slot_t *slot = _shader_slot(state, shader);
            if (!slot)
            {
                return;
            }
            shader_stages_t *stages = slot->stages;
            _lock(state);
            pool_release(&state->shaders, shader.handle);
            _unlock(state);
            _release_stages(state, stages); // the pipelines made from it hold the stages on
        }

        void destroy(context_t context, pipeline_t pipeline)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("destroy: invalid graphics context");
                return;
            }
            pipeline_slot_t *slot = _pipeline_slot(state, pipeline);
            if (!slot)
            {
                return;
            }
            int32_t count = atomic_load(&slot->shape_count);
            for (int32_t shape_index = 0; shape_index < count; shape_index++)
            {
                SDL_ReleaseGPUGraphicsPipeline(state->device, slot->shapes[shape_index].pipeline);
            }
            shader_stages_t *stages = slot->stages;
            _lock(state);
            pool_release(&state->pipelines, pipeline.handle);
            _unlock(state);
            _release_stages(state, stages);
        }

        compute_pipeline_t make_compute_pipeline(context_t context, const compute_pipeline_description_t &description)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("make_compute_pipeline: invalid graphics context");
                return {};
            }
            PYCO_ASSERT(state->initialized);
            const char *label = description.label ? description.label : "?";
            selected_code_t selected = {};
            if (!_select_shader_code(state, &selected, description.spirv, description.dxil, description.msl, description.hlsl, description.entry_point, SDL_GPU_SHADERSTAGE_VERTEX, true, label))
            {
                return {};
            }
            SDL_GPUComputePipelineCreateInfo info = {};
            info.format = selected.format;
            info.code = selected.code;
            info.code_size = selected.size;
            info.entrypoint = description.entry_point ? description.entry_point : selected.default_entry_point;
            info.num_samplers = description.sampler_count;
            info.num_readonly_storage_textures = description.readonly_storage_texture_count;
            info.num_readonly_storage_buffers = description.readonly_storage_buffer_count;
            info.num_readwrite_storage_textures = description.readwrite_storage_texture_count;
            info.num_readwrite_storage_buffers = description.readwrite_storage_buffer_count;
            info.num_uniform_buffers = description.uniform_buffer_count;
            info.threadcount_x = description.threadgroup_size[0] ? description.threadgroup_size[0] : 1;
            info.threadcount_y = description.threadgroup_size[1] ? description.threadgroup_size[1] : 1;
            info.threadcount_z = description.threadgroup_size[2] ? description.threadgroup_size[2] : 1;
            info.props = _name_properties(SDL_PROP_GPU_COMPUTEPIPELINE_CREATE_NAME_STRING, description.label);
            SDL_GPUComputePipeline *pipeline = SDL_CreateGPUComputePipeline(state->device, &info);
            SDL_DestroyProperties(info.props);
            _release_selected_code(&selected);
            if (!pipeline)
            {
                set_error("SDL_CreateGPUComputePipeline(%s) failed: %s", label, SDL_GetError());
                return {};
            }
            _lock(state);
            handle_t handle = pool_alloc(&state->compute_pipelines);
            _unlock(state);
            if (!handle_is_valid(handle))
            {
                set_error("make_compute_pipeline: pool exhausted (POOL_COMPUTE_PIPELINES = %u)", POOL_COMPUTE_PIPELINES);
                SDL_ReleaseGPUComputePipeline(state->device, pipeline);
                return {};
            }
            pool_get(&state->compute_pipelines, handle)->pipeline = pipeline;
            return {handle};
        }

        bool reload(context_t context, compute_pipeline_t pipeline, const compute_pipeline_description_t &description)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("reload: invalid graphics context");
                return false;
            }
            compute_pipeline_slot_t *slot = pool_get(&state->compute_pipelines, pipeline.handle);
            if (!slot)
            {
                set_error("reload(%s): invalid compute pipeline handle", description.label ? description.label : "?");
                return false;
            }
            compute_pipeline_t fresh = make_compute_pipeline(context, description); // same validation and errors as a new one
            if (!handle_is_valid(fresh.handle))
            {
                return false;
            }
            compute_pipeline_slot_t *fresh_slot = pool_get(&state->compute_pipelines, fresh.handle);
            SDL_ReleaseGPUComputePipeline(state->device, slot->pipeline);
            slot->pipeline = fresh_slot->pipeline;
            fresh_slot->pipeline = nullptr;
            _lock(state);
            pool_release(&state->compute_pipelines, fresh.handle);
            _unlock(state);
            return true;
        }

        void destroy(context_t context, compute_pipeline_t pipeline)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("destroy: invalid graphics context");
                return;
            }
            compute_pipeline_slot_t *slot = _compute_pipeline_slot(state, pipeline);
            if (!slot)
            {
                return;
            }
            SDL_ReleaseGPUComputePipeline(state->device, slot->pipeline);
            _lock(state);
            pool_release(&state->compute_pipelines, pipeline.handle);
            _unlock(state);
        }

        bool is_valid(context_t context, buffer_t buffer)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("is_valid: invalid graphics context");
                return false;
            }
            return _buffer_slot(state, buffer) != nullptr;
        }
        bool is_valid(context_t context, texture_t texture)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("is_valid: invalid graphics context");
                return false;
            }
            return _texture_slot(state, texture) != nullptr;
        }

        bool texture_size(context_t context, texture_t texture, uint32_t *width, uint32_t *height)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("texture_size: invalid graphics context");
                return false;
            }
            texture_slot_t *slot = _texture_slot(state, texture);
            if (!slot)
            {
                return false;
            }
            if (width)
            {
                *width = slot->width;
            }
            if (height)
            {
                *height = slot->height;
            }
            return true;
        }

        bool texture_info(context_t context, texture_t texture, texture_info_t *info)
        {
            *info = {};
            graphics_context_t *state = _context_slot(context);
            texture_slot_t *slot = state ? _texture_slot(state, texture) : nullptr;
            if (!slot)
            {
                set_error("texture_info: invalid texture handle");
                return false;
            }
            info->width = slot->width;
            info->height = slot->height;
            info->layers = slot->layers;
            info->mipmap_levels = slot->mipmap_levels;
            info->sample_count = slot->sample_count;
            info->type = slot->type;
            info->format = slot->format;
            return true;
        }
    } // namespace graphics
} // namespace pyco
