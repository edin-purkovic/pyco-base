// formats.cpp - every enum pyco base has translated to SDL_GPU's and back, and the format
// arithmetic on top of them (block size, bytes per pixel, a mip level's size). Nothing here
// touches the device or a context: it is a table.

#include "internal.h"

namespace pyco
{
    namespace graphics
    {

        struct texture_format_info_t
        {
            SDL_GPUTextureFormat sdl;
            uint32_t block_width; // texels per block, 1 for uncompressed formats
            uint32_t block_height;
            uint32_t block_bytes; // 0 for depth
        };

        // In texture_format_t order.
        static const texture_format_info_t TEXTURE_FORMATS[(uint32_t)texture_format_t::count] = {
            {SDL_GPU_TEXTUREFORMAT_INVALID, 1, 1, 0},                  // none
            {SDL_GPU_TEXTUREFORMAT_R8_UNORM, 1, 1, 1},                 // r8
            {SDL_GPU_TEXTUREFORMAT_R8G8_UNORM, 1, 1, 2},               // rg8
            {SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, 1, 1, 4},           // rgba8
            {SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB, 1, 1, 4},      // rgba8_srgb
            {SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, 1, 1, 4},           // bgra8
            {SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB, 1, 1, 4},      // bgra8_srgb
            {SDL_GPU_TEXTUREFORMAT_R8_SNORM, 1, 1, 1},                 // r8_snorm
            {SDL_GPU_TEXTUREFORMAT_R8G8_SNORM, 1, 1, 2},               // rg8_snorm
            {SDL_GPU_TEXTUREFORMAT_R8G8B8A8_SNORM, 1, 1, 4},           // rgba8_snorm
            {SDL_GPU_TEXTUREFORMAT_R16_UNORM, 1, 1, 2},                // r16
            {SDL_GPU_TEXTUREFORMAT_R16G16_UNORM, 1, 1, 4},             // rg16
            {SDL_GPU_TEXTUREFORMAT_R16G16B16A16_UNORM, 1, 1, 8},       // rgba16
            {SDL_GPU_TEXTUREFORMAT_R16_SNORM, 1, 1, 2},                // r16_snorm
            {SDL_GPU_TEXTUREFORMAT_R16G16_SNORM, 1, 1, 4},             // rg16_snorm
            {SDL_GPU_TEXTUREFORMAT_R16G16B16A16_SNORM, 1, 1, 8},       // rgba16_snorm
            {SDL_GPU_TEXTUREFORMAT_R16_FLOAT, 1, 1, 2},                // r16f
            {SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, 1, 1, 4},             // rg16f
            {SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, 1, 8},       // rgba16f
            {SDL_GPU_TEXTUREFORMAT_R32_FLOAT, 1, 1, 4},                // r32f
            {SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT, 1, 1, 8},             // rg32f
            {SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, 1, 1, 16},      // rgba32f
            {SDL_GPU_TEXTUREFORMAT_R8_UINT, 1, 1, 1},                  // r8u
            {SDL_GPU_TEXTUREFORMAT_R8G8_UINT, 1, 1, 2},                // rg8u
            {SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UINT, 1, 1, 4},            // rgba8u
            {SDL_GPU_TEXTUREFORMAT_R16_UINT, 1, 1, 2},                 // r16u
            {SDL_GPU_TEXTUREFORMAT_R16G16_UINT, 1, 1, 4},              // rg16u
            {SDL_GPU_TEXTUREFORMAT_R16G16B16A16_UINT, 1, 1, 8},        // rgba16u
            {SDL_GPU_TEXTUREFORMAT_R32_UINT, 1, 1, 4},                 // r32u
            {SDL_GPU_TEXTUREFORMAT_R32G32_UINT, 1, 1, 8},              // rg32u
            {SDL_GPU_TEXTUREFORMAT_R32G32B32A32_UINT, 1, 1, 16},       // rgba32u
            {SDL_GPU_TEXTUREFORMAT_R8_INT, 1, 1, 1},                   // r8i
            {SDL_GPU_TEXTUREFORMAT_R8G8_INT, 1, 1, 2},                 // rg8i
            {SDL_GPU_TEXTUREFORMAT_R8G8B8A8_INT, 1, 1, 4},             // rgba8i
            {SDL_GPU_TEXTUREFORMAT_R16_INT, 1, 1, 2},                  // r16i
            {SDL_GPU_TEXTUREFORMAT_R16G16_INT, 1, 1, 4},               // rg16i
            {SDL_GPU_TEXTUREFORMAT_R16G16B16A16_INT, 1, 1, 8},         // rgba16i
            {SDL_GPU_TEXTUREFORMAT_R32_INT, 1, 1, 4},                  // r32i
            {SDL_GPU_TEXTUREFORMAT_R32G32_INT, 1, 1, 8},               // rg32i
            {SDL_GPU_TEXTUREFORMAT_R32G32B32A32_INT, 1, 1, 16},        // rgba32i
            {SDL_GPU_TEXTUREFORMAT_R10G10B10A2_UNORM, 1, 1, 4},        // rgb10a2
            {SDL_GPU_TEXTUREFORMAT_R11G11B10_UFLOAT, 1, 1, 4},         // r11g11b10f
            {SDL_GPU_TEXTUREFORMAT_D16_UNORM, 1, 1, 0},                // depth16
            {SDL_GPU_TEXTUREFORMAT_D24_UNORM, 1, 1, 0},                // depth24
            {SDL_GPU_TEXTUREFORMAT_D32_FLOAT, 1, 1, 0},                // depth32f
            {SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT, 1, 1, 0},        // depth24_stencil8
            {SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT, 1, 1, 0},        // depth32f_stencil8
            {SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM, 4, 4, 8},           // bc1
            {SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM_SRGB, 4, 4, 8},      // bc1_srgb
            {SDL_GPU_TEXTUREFORMAT_BC2_RGBA_UNORM, 4, 4, 16},          // bc2
            {SDL_GPU_TEXTUREFORMAT_BC2_RGBA_UNORM_SRGB, 4, 4, 16},     // bc2_srgb
            {SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM, 4, 4, 16},          // bc3
            {SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM_SRGB, 4, 4, 16},     // bc3_srgb
            {SDL_GPU_TEXTUREFORMAT_BC4_R_UNORM, 4, 4, 8},              // bc4
            {SDL_GPU_TEXTUREFORMAT_BC5_RG_UNORM, 4, 4, 16},            // bc5
            {SDL_GPU_TEXTUREFORMAT_BC6H_RGB_UFLOAT, 4, 4, 16},         // bc6h
            {SDL_GPU_TEXTUREFORMAT_BC6H_RGB_FLOAT, 4, 4, 16},          // bc6h_signed
            {SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM, 4, 4, 16},          // bc7
            {SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM_SRGB, 4, 4, 16},     // bc7_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM, 4, 4, 16},          // astc_4x4
            {SDL_GPU_TEXTUREFORMAT_ASTC_5x4_UNORM, 5, 4, 16},          // astc_5x4
            {SDL_GPU_TEXTUREFORMAT_ASTC_5x5_UNORM, 5, 5, 16},          // astc_5x5
            {SDL_GPU_TEXTUREFORMAT_ASTC_6x5_UNORM, 6, 5, 16},          // astc_6x5
            {SDL_GPU_TEXTUREFORMAT_ASTC_6x6_UNORM, 6, 6, 16},          // astc_6x6
            {SDL_GPU_TEXTUREFORMAT_ASTC_8x5_UNORM, 8, 5, 16},          // astc_8x5
            {SDL_GPU_TEXTUREFORMAT_ASTC_8x6_UNORM, 8, 6, 16},          // astc_8x6
            {SDL_GPU_TEXTUREFORMAT_ASTC_8x8_UNORM, 8, 8, 16},          // astc_8x8
            {SDL_GPU_TEXTUREFORMAT_ASTC_10x5_UNORM, 10, 5, 16},        // astc_10x5
            {SDL_GPU_TEXTUREFORMAT_ASTC_10x6_UNORM, 10, 6, 16},        // astc_10x6
            {SDL_GPU_TEXTUREFORMAT_ASTC_10x8_UNORM, 10, 8, 16},        // astc_10x8
            {SDL_GPU_TEXTUREFORMAT_ASTC_10x10_UNORM, 10, 10, 16},      // astc_10x10
            {SDL_GPU_TEXTUREFORMAT_ASTC_12x10_UNORM, 12, 10, 16},      // astc_12x10
            {SDL_GPU_TEXTUREFORMAT_ASTC_12x12_UNORM, 12, 12, 16},      // astc_12x12
            {SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM_SRGB, 4, 4, 16},     // astc_4x4_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_5x4_UNORM_SRGB, 5, 4, 16},     // astc_5x4_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_5x5_UNORM_SRGB, 5, 5, 16},     // astc_5x5_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_6x5_UNORM_SRGB, 6, 5, 16},     // astc_6x5_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_6x6_UNORM_SRGB, 6, 6, 16},     // astc_6x6_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_8x5_UNORM_SRGB, 8, 5, 16},     // astc_8x5_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_8x6_UNORM_SRGB, 8, 6, 16},     // astc_8x6_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_8x8_UNORM_SRGB, 8, 8, 16},     // astc_8x8_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_10x5_UNORM_SRGB, 10, 5, 16},   // astc_10x5_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_10x6_UNORM_SRGB, 10, 6, 16},   // astc_10x6_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_10x8_UNORM_SRGB, 10, 8, 16},   // astc_10x8_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_10x10_UNORM_SRGB, 10, 10, 16}, // astc_10x10_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_12x10_UNORM_SRGB, 12, 10, 16}, // astc_12x10_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_12x12_UNORM_SRGB, 12, 12, 16}, // astc_12x12_srgb
            {SDL_GPU_TEXTUREFORMAT_ASTC_4x4_FLOAT, 4, 4, 16},          // astc_4x4_float
            {SDL_GPU_TEXTUREFORMAT_ASTC_5x4_FLOAT, 5, 4, 16},          // astc_5x4_float
            {SDL_GPU_TEXTUREFORMAT_ASTC_5x5_FLOAT, 5, 5, 16},          // astc_5x5_float
            {SDL_GPU_TEXTUREFORMAT_ASTC_6x5_FLOAT, 6, 5, 16},          // astc_6x5_float
            {SDL_GPU_TEXTUREFORMAT_ASTC_6x6_FLOAT, 6, 6, 16},          // astc_6x6_float
            {SDL_GPU_TEXTUREFORMAT_ASTC_8x5_FLOAT, 8, 5, 16},          // astc_8x5_float
            {SDL_GPU_TEXTUREFORMAT_ASTC_8x6_FLOAT, 8, 6, 16},          // astc_8x6_float
            {SDL_GPU_TEXTUREFORMAT_ASTC_8x8_FLOAT, 8, 8, 16},          // astc_8x8_float
            {SDL_GPU_TEXTUREFORMAT_ASTC_10x5_FLOAT, 10, 5, 16},        // astc_10x5_float
            {SDL_GPU_TEXTUREFORMAT_ASTC_10x6_FLOAT, 10, 6, 16},        // astc_10x6_float
            {SDL_GPU_TEXTUREFORMAT_ASTC_10x8_FLOAT, 10, 8, 16},        // astc_10x8_float
            {SDL_GPU_TEXTUREFORMAT_ASTC_10x10_FLOAT, 10, 10, 16},      // astc_10x10_float
            {SDL_GPU_TEXTUREFORMAT_ASTC_12x10_FLOAT, 12, 10, 16},      // astc_12x10_float
            {SDL_GPU_TEXTUREFORMAT_ASTC_12x12_FLOAT, 12, 12, 16},      // astc_12x12_float
        };

        SDL_GPUTextureFormat _texture_format_to_sdl(texture_format_t format)
        {
            return (uint32_t)format < (uint32_t)texture_format_t::count ? TEXTURE_FORMATS[(uint32_t)format].sdl : SDL_GPU_TEXTUREFORMAT_INVALID;
        }

        texture_format_t _texture_format_from_sdl(SDL_GPUTextureFormat sdl_format)
        {
            for (uint32_t slot_index = 1; slot_index < (uint32_t)texture_format_t::count; slot_index++)
            {
                if (TEXTURE_FORMATS[slot_index].sdl == sdl_format)
                {
                    return (texture_format_t)slot_index;
                }
            }
            return texture_format_t::none;
        }

        texture_block_t texture_format_block(texture_format_t format)
        {
            if ((uint32_t)format >= (uint32_t)texture_format_t::count)
            {
                return {1, 1, 0};
            }
            const texture_format_info_t &info = TEXTURE_FORMATS[(uint32_t)format];
            return {info.block_width, info.block_height, info.block_bytes};
        }

        uint32_t texture_format_bytes_per_pixel(texture_format_t format)
        {
            texture_block_t block = texture_format_block(format);
            return block.width == 1 && block.height == 1 ? block.bytes : 0;
        }

        uint32_t texture_format_level_size(texture_format_t format, uint32_t width, uint32_t height)
        {
            texture_block_t block = texture_format_block(format);
            uint32_t blocks_x = (width + block.width - 1) / block.width;
            uint32_t blocks_y = (height + block.height - 1) / block.height;
            return blocks_x * blocks_y * block.bytes;
        }

        SDL_GPUVertexElementFormat _vertex_format_to_sdl(vertex_format_t format)
        {
            switch (format)
            {
            case vertex_format_t::float1:
                return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT;
            case vertex_format_t::float2:
                return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
            case vertex_format_t::float3:
                return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
            case vertex_format_t::float4:
                return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
            case vertex_format_t::int1:
                return SDL_GPU_VERTEXELEMENTFORMAT_INT;
            case vertex_format_t::int2:
                return SDL_GPU_VERTEXELEMENTFORMAT_INT2;
            case vertex_format_t::int3:
                return SDL_GPU_VERTEXELEMENTFORMAT_INT3;
            case vertex_format_t::int4:
                return SDL_GPU_VERTEXELEMENTFORMAT_INT4;
            case vertex_format_t::uint1:
                return SDL_GPU_VERTEXELEMENTFORMAT_UINT;
            case vertex_format_t::uint2:
                return SDL_GPU_VERTEXELEMENTFORMAT_UINT2;
            case vertex_format_t::uint3:
                return SDL_GPU_VERTEXELEMENTFORMAT_UINT3;
            case vertex_format_t::uint4:
                return SDL_GPU_VERTEXELEMENTFORMAT_UINT4;
            case vertex_format_t::byte4:
                return SDL_GPU_VERTEXELEMENTFORMAT_BYTE4;
            case vertex_format_t::byte4_normalized:
                return SDL_GPU_VERTEXELEMENTFORMAT_BYTE4_NORM;
            case vertex_format_t::unsigned_byte4:
                return SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4;
            case vertex_format_t::unsigned_byte4_normalized:
                return SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
            case vertex_format_t::short2:
                return SDL_GPU_VERTEXELEMENTFORMAT_SHORT2;
            case vertex_format_t::short2_normalized:
                return SDL_GPU_VERTEXELEMENTFORMAT_SHORT2_NORM;
            case vertex_format_t::short4:
                return SDL_GPU_VERTEXELEMENTFORMAT_SHORT4;
            case vertex_format_t::short4_normalized:
                return SDL_GPU_VERTEXELEMENTFORMAT_SHORT4_NORM;
            case vertex_format_t::unsigned_short2:
                return SDL_GPU_VERTEXELEMENTFORMAT_USHORT2;
            case vertex_format_t::unsigned_short2_normalized:
                return SDL_GPU_VERTEXELEMENTFORMAT_USHORT2_NORM;
            case vertex_format_t::unsigned_short4:
                return SDL_GPU_VERTEXELEMENTFORMAT_USHORT4;
            case vertex_format_t::unsigned_short4_normalized:
                return SDL_GPU_VERTEXELEMENTFORMAT_USHORT4_NORM;
            case vertex_format_t::half2:
                return SDL_GPU_VERTEXELEMENTFORMAT_HALF2;
            case vertex_format_t::half4:
                return SDL_GPU_VERTEXELEMENTFORMAT_HALF4;
            default:
                return SDL_GPU_VERTEXELEMENTFORMAT_INVALID;
            }
        }

        SDL_GPUCompareOp _compare_to_sdl(compare_t compare, SDL_GPUCompareOp fallback)
        {
            switch (compare)
            {
            case compare_t::never:
                return SDL_GPU_COMPAREOP_NEVER;
            case compare_t::less:
                return SDL_GPU_COMPAREOP_LESS;
            case compare_t::equal:
                return SDL_GPU_COMPAREOP_EQUAL;
            case compare_t::less_equal:
                return SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
            case compare_t::greater:
                return SDL_GPU_COMPAREOP_GREATER;
            case compare_t::not_equal:
                return SDL_GPU_COMPAREOP_NOT_EQUAL;
            case compare_t::greater_equal:
                return SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
            case compare_t::always:
                return SDL_GPU_COMPAREOP_ALWAYS;
            default:
                return fallback;
            }
        }

        SDL_GPUBlendFactor _blend_factor_to_sdl(blend_factor_t factor, SDL_GPUBlendFactor fallback)
        {
            switch (factor)
            {
            case blend_factor_t::zero:
                return SDL_GPU_BLENDFACTOR_ZERO;
            case blend_factor_t::one:
                return SDL_GPU_BLENDFACTOR_ONE;
            case blend_factor_t::source_color:
                return SDL_GPU_BLENDFACTOR_SRC_COLOR;
            case blend_factor_t::one_minus_source_color:
                return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
            case blend_factor_t::destination_color:
                return SDL_GPU_BLENDFACTOR_DST_COLOR;
            case blend_factor_t::one_minus_destination_color:
                return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR;
            case blend_factor_t::source_alpha:
                return SDL_GPU_BLENDFACTOR_SRC_ALPHA;
            case blend_factor_t::one_minus_source_alpha:
                return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
            case blend_factor_t::destination_alpha:
                return SDL_GPU_BLENDFACTOR_DST_ALPHA;
            case blend_factor_t::one_minus_destination_alpha:
                return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
            default:
                return fallback;
            }
        }

        SDL_GPUBlendOp _blend_op_to_sdl(blend_operation_t operation)
        {
            switch (operation)
            {
            case blend_operation_t::subtract:
                return SDL_GPU_BLENDOP_SUBTRACT;
            case blend_operation_t::reverse_subtract:
                return SDL_GPU_BLENDOP_REVERSE_SUBTRACT;
            case blend_operation_t::minimum:
                return SDL_GPU_BLENDOP_MIN;
            case blend_operation_t::maximum:
                return SDL_GPU_BLENDOP_MAX;
            default:
                return SDL_GPU_BLENDOP_ADD;
            }
        }

        static SDL_GPUStencilOp _stencil_operation_to_sdl(stencil_operation_t operation)
        {
            switch (operation)
            {
            case stencil_operation_t::zero:
                return SDL_GPU_STENCILOP_ZERO;
            case stencil_operation_t::replace:
                return SDL_GPU_STENCILOP_REPLACE;
            case stencil_operation_t::increment_clamp:
                return SDL_GPU_STENCILOP_INCREMENT_AND_CLAMP;
            case stencil_operation_t::decrement_clamp:
                return SDL_GPU_STENCILOP_DECREMENT_AND_CLAMP;
            case stencil_operation_t::invert:
                return SDL_GPU_STENCILOP_INVERT;
            case stencil_operation_t::increment_wrap:
                return SDL_GPU_STENCILOP_INCREMENT_AND_WRAP;
            case stencil_operation_t::decrement_wrap:
                return SDL_GPU_STENCILOP_DECREMENT_AND_WRAP;
            case stencil_operation_t::keep:
            default:
                return SDL_GPU_STENCILOP_KEEP;
            }
        }

        SDL_GPUStencilOpState _stencil_face_to_sdl(const stencil_face_t &face)
        {
            SDL_GPUStencilOpState out = {};
            out.compare_op = _compare_to_sdl(face.compare, SDL_GPU_COMPAREOP_ALWAYS);
            out.fail_op = _stencil_operation_to_sdl(face.fail);
            out.depth_fail_op = _stencil_operation_to_sdl(face.depth_fail);
            out.pass_op = _stencil_operation_to_sdl(face.pass);
            return out;
        }

        SDL_GPUFilter _filter_to_sdl(filter_t filter)
        {
            return filter == filter_t::nearest ? SDL_GPU_FILTER_NEAREST : SDL_GPU_FILTER_LINEAR;
        }

        SDL_GPUSamplerAddressMode _wrap_to_sdl(wrap_t wrap)
        {
            switch (wrap)
            {
            case wrap_t::mirror:
                return SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT;
            case wrap_t::clamp:
                return SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
            default:
                return SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
            }
        }

        // IEEE half to float, every case (subnormals, infinities, NaN).
        float32_t _half_to_float(uint16_t half)
        {
            uint32_t sign = (uint32_t)(half & 0x8000) << 16;
            uint32_t exponent = (half >> 10) & 0x1f;
            uint32_t mantissa = half & 0x3ff;
            uint32_t bits = sign;
            if (exponent == 31)
            {
                bits |= 0x7f800000 | (mantissa << 13);
            }
            else if (exponent != 0)
            {
                bits |= ((exponent + 127 - 15) << 23) | (mantissa << 13);
            }
            else if (mantissa != 0)
            {
                uint32_t shifted_exponent = 127 - 15 + 1;
                while (!(mantissa & 0x400))
                {
                    mantissa <<= 1;
                    shifted_exponent--;
                }
                bits |= (shifted_exponent << 23) | ((mantissa & 0x3ff) << 13);
            }
            float32_t value = 0.0f;
            memcpy(&value, &bits, sizeof(value));
            return value;
        }

        uint8_t _unorm8(float32_t value)
        {
            float32_t clamped = value >= 0.0f ? (value <= 1.0f ? value : 1.0f) : 0.0f; // NaN lands on 0
            return (uint8_t)(clamped * 255.0f + 0.5f);
        }

        uint32_t _mipmap_extent(uint32_t extent, uint32_t level)
        {
            uint32_t out = extent >> level;
            return out ? out : 1;
        }

        SDL_GPUTextureType _texture_type_to_sdl(texture_type_t type)
        {
            switch (type)
            {
            case texture_type_t::two_d_array:
                return SDL_GPU_TEXTURETYPE_2D_ARRAY;
            case texture_type_t::cube:
                return SDL_GPU_TEXTURETYPE_CUBE;
            case texture_type_t::three_d:
                return SDL_GPU_TEXTURETYPE_3D;
            case texture_type_t::two_d:
            default:
                return SDL_GPU_TEXTURETYPE_2D;
            }
        }

        SDL_GPUSampleCount _sample_count_to_sdl(uint32_t count)
        {
            switch (count)
            {
            case 2:
                return SDL_GPU_SAMPLECOUNT_2;
            case 4:
                return SDL_GPU_SAMPLECOUNT_4;
            case 8:
                return SDL_GPU_SAMPLECOUNT_8;
            default:
                return SDL_GPU_SAMPLECOUNT_1;
            }
        }

        SDL_GPUPrimitiveType _primitive_to_sdl(primitive_t primitive)
        {
            switch (primitive)
            {
            case primitive_t::triangle_strip:
                return SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP;
            case primitive_t::lines:
                return SDL_GPU_PRIMITIVETYPE_LINELIST;
            case primitive_t::line_strip:
                return SDL_GPU_PRIMITIVETYPE_LINESTRIP;
            case primitive_t::points:
                return SDL_GPU_PRIMITIVETYPE_POINTLIST;
            default:
                return SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
            }
        }

        SDL_GPULoadOp _load_action_to_sdl(load_action_t action)
        {
            switch (action)
            {
            case load_action_t::load:
                return SDL_GPU_LOADOP_LOAD;
            case load_action_t::discard:
                return SDL_GPU_LOADOP_DONT_CARE;
            default:
                return SDL_GPU_LOADOP_CLEAR;
            }
        }
    } // namespace graphics
} // namespace pyco
