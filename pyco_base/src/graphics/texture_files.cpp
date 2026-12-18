// texture_files.cpp - load_texture and the KTX2 container behind it: a payload already in
// the GPU's layout, with its mip chain, uploaded level by level.

#include "internal.h"

namespace pyco
{
    namespace graphics
    {
        // KTX2 is the Khronos container: a payload already in the GPU's layout, with its mip
        // levels, array layers and cube faces, which is what makes it the only route for a
        // block-compressed texture - BC and ASTC blocks cannot be produced from RGBA8 pixels.
        // Only the plain (uncompressed-container) form is read; Basis Universal and zstd
        // supercompression need a transcoder and are refused by name.

        constexpr uint32_t KTX2_HEADER_SIZE = 12 + 17 * 4; // identifier + header + index (the sgd pair is 64-bit)

        struct ktx2_t
        {
            uint32_t vk_format;
            uint32_t width, height, depth;
            uint32_t layers, faces, levels;
            uint32_t supercompression;
            const uint8_t *data;
            size_t size;
        };

        // Vulkan format numbers, which is what KTX2 stores. Only those pyco base has a
        // texture_format_t for; anything else is reported by number.
        static texture_format_t _ktx2_texture_format(uint32_t vk_format)
        {
            struct vk_format_map_t
            {
                uint32_t vk;
                texture_format_t format;
            };
            static const vk_format_map_t FORMATS[] = {
                {9, texture_format_t::r8},
                {16, texture_format_t::rg8},
                {37, texture_format_t::rgba8},
                {43, texture_format_t::rgba8_srgb},
                {44, texture_format_t::bgra8},
                {50, texture_format_t::bgra8_srgb},
                {10, texture_format_t::r8_snorm},
                {17, texture_format_t::rg8_snorm},
                {38, texture_format_t::rgba8_snorm},
                {70, texture_format_t::r16},
                {77, texture_format_t::rg16},
                {91, texture_format_t::rgba16},
                {71, texture_format_t::r16_snorm},
                {78, texture_format_t::rg16_snorm},
                {92, texture_format_t::rgba16_snorm},
                {76, texture_format_t::r16f},
                {83, texture_format_t::rg16f},
                {97, texture_format_t::rgba16f},
                {100, texture_format_t::r32f},
                {103, texture_format_t::rg32f},
                {109, texture_format_t::rgba32f},
                {13, texture_format_t::r8u},
                {20, texture_format_t::rg8u},
                {41, texture_format_t::rgba8u},
                {74, texture_format_t::r16u},
                {81, texture_format_t::rg16u},
                {95, texture_format_t::rgba16u},
                {98, texture_format_t::r32u},
                {101, texture_format_t::rg32u},
                {107, texture_format_t::rgba32u},
                {14, texture_format_t::r8i},
                {21, texture_format_t::rg8i},
                {42, texture_format_t::rgba8i},
                {75, texture_format_t::r16i},
                {82, texture_format_t::rg16i},
                {96, texture_format_t::rgba16i},
                {99, texture_format_t::r32i},
                {102, texture_format_t::rg32i},
                {108, texture_format_t::rgba32i},
                {64, texture_format_t::rgb10a2},
                {122, texture_format_t::r11g11b10f},
                // BC: the RGB and RGBA forms of BC1 land on the same format, as they do in SDL
                {131, texture_format_t::bc1},
                {132, texture_format_t::bc1_srgb},
                {133, texture_format_t::bc1},
                {134, texture_format_t::bc1_srgb},
                {135, texture_format_t::bc2},
                {136, texture_format_t::bc2_srgb},
                {137, texture_format_t::bc3},
                {138, texture_format_t::bc3_srgb},
                {139, texture_format_t::bc4},
                {141, texture_format_t::bc5},
                {143, texture_format_t::bc6h},
                {144, texture_format_t::bc6h_signed},
                {145, texture_format_t::bc7},
                {146, texture_format_t::bc7_srgb},
                // ASTC unorm / sRGB pairs run 157..184 in block-size order
                {157, texture_format_t::astc_4x4},
                {158, texture_format_t::astc_4x4_srgb},
                {159, texture_format_t::astc_5x4},
                {160, texture_format_t::astc_5x4_srgb},
                {161, texture_format_t::astc_5x5},
                {162, texture_format_t::astc_5x5_srgb},
                {163, texture_format_t::astc_6x5},
                {164, texture_format_t::astc_6x5_srgb},
                {165, texture_format_t::astc_6x6},
                {166, texture_format_t::astc_6x6_srgb},
                {167, texture_format_t::astc_8x5},
                {168, texture_format_t::astc_8x5_srgb},
                {169, texture_format_t::astc_8x6},
                {170, texture_format_t::astc_8x6_srgb},
                {171, texture_format_t::astc_8x8},
                {172, texture_format_t::astc_8x8_srgb},
                {173, texture_format_t::astc_10x5},
                {174, texture_format_t::astc_10x5_srgb},
                {175, texture_format_t::astc_10x6},
                {176, texture_format_t::astc_10x6_srgb},
                {177, texture_format_t::astc_10x8},
                {178, texture_format_t::astc_10x8_srgb},
                {179, texture_format_t::astc_10x10},
                {180, texture_format_t::astc_10x10_srgb},
                {181, texture_format_t::astc_12x10},
                {182, texture_format_t::astc_12x10_srgb},
                {183, texture_format_t::astc_12x12},
                {184, texture_format_t::astc_12x12_srgb},
                // the HDR ASTC block sizes sit in an extension range, same block-size order
                {1000066000, texture_format_t::astc_4x4_float},
                {1000066001, texture_format_t::astc_5x4_float},
                {1000066002, texture_format_t::astc_5x5_float},
                {1000066003, texture_format_t::astc_6x5_float},
                {1000066004, texture_format_t::astc_6x6_float},
                {1000066005, texture_format_t::astc_8x5_float},
                {1000066006, texture_format_t::astc_8x6_float},
                {1000066007, texture_format_t::astc_8x8_float},
                {1000066008, texture_format_t::astc_10x5_float},
                {1000066009, texture_format_t::astc_10x6_float},
                {1000066010, texture_format_t::astc_10x8_float},
                {1000066011, texture_format_t::astc_10x10_float},
                {1000066012, texture_format_t::astc_12x10_float},
                {1000066013, texture_format_t::astc_12x12_float},
            };
            for (uint32_t index = 0; index < PYCO_COUNT_OF(FORMATS); index++)
            {
                if (FORMATS[index].vk == vk_format)
                {
                    return FORMATS[index].format;
                }
            }
            return texture_format_t::none;
        }

        static uint32_t _read_uint32(const uint8_t *data) // KTX2 is little-endian on every platform it targets
        {
            return (uint32_t)data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
        }

        static uint64_t _read_uint64(const uint8_t *data)
        {
            return (uint64_t)_read_uint32(data) | ((uint64_t)_read_uint32(data + 4) << 32);
        }

        static bool _parse_ktx2(const uint8_t *data, size_t size, ktx2_t *out, const char *path)
        {
            static const uint8_t IDENTIFIER[12] = {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};
            if (size < KTX2_HEADER_SIZE || memcmp(data, IDENTIFIER, sizeof(IDENTIFIER)) != 0)
            {
                set_error("load_texture(%s): not a KTX2 file", path);
                return false;
            }
            const uint8_t *header = data + sizeof(IDENTIFIER);
            *out = {};
            out->vk_format = _read_uint32(header + 0);
            out->width = _read_uint32(header + 8);
            out->height = _read_uint32(header + 12);
            out->depth = _read_uint32(header + 16);
            out->layers = _read_uint32(header + 20);
            out->faces = _read_uint32(header + 24);
            out->levels = _read_uint32(header + 28);
            out->supercompression = _read_uint32(header + 32);
            out->data = data;
            out->size = size;
            return true;
        }

        texture_t load_texture(context_t context, const char *path, const texture_load_description_t &description)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("load_texture: invalid graphics context");
                return {};
            }
            if (!path)
            {
                set_error("load_texture: no path");
                return {};
            }
            allocator_t *allocator = description.allocator ? description.allocator : allocator_temporary();
            const char *label = description.label ? description.label : path;
            uint32_t usage = description.usage ? description.usage : TEXTURE_USAGE_SAMPLED;

            void *file = nullptr;
            size_t size = 0;
            if (!filesystem::read(allocator, path, &file, &size))
            {
                return {}; // filesystem::read set the error
            }
            const uint8_t *bytes = (const uint8_t *)file;

            // Anything that is not KTX2 goes through image_load, which covers PNG and BMP and
            // hands back RGBA8 - the formats that can be expressed as pixels.
            static const uint8_t IDENTIFIER[12] = {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};
            if (size < sizeof(IDENTIFIER) || memcmp(bytes, IDENTIFIER, sizeof(IDENTIFIER)) != 0)
            {
                free(allocator, file, size + 1);
                image_t image = {};
                if (!image_load(&image, allocator, path))
                {
                    return {};
                }
                texture_t texture = make_texture(context, {.width = image.width, .height = image.height, .format = texture_format_t::rgba8, .usage = usage, .data = image.pixels, .data_size = image.width * image.height * 4, .label = label});
                image_free(&image);
                return texture;
            }

            ktx2_t ktx = {};
            if (!_parse_ktx2(bytes, size, &ktx, path))
            {
                free(allocator, file, size + 1);
                return {};
            }
            texture_t texture = {};
            bool ok = true;
            if (ktx.supercompression != 0)
            {
                const char *scheme = ktx.supercompression == 1 ? "Basis Universal (BasisLZ)" : ktx.supercompression == 2 ? "zstd"
                                                                                           : ktx.supercompression == 3   ? "ZLIB"
                                                                                                                         : "an unknown scheme";
                set_error("load_texture(%s): the file is supercompressed with %s, which needs a transcoder; save it uncompressed (toktx without --encode / --zcmp)", path, scheme);
                ok = false;
            }
            texture_format_t format = ok ? _ktx2_texture_format(ktx.vk_format) : texture_format_t::none;
            if (ok && format == texture_format_t::none)
            {
                set_error("load_texture(%s): Vulkan format %u has no pyco base texture format", path, ktx.vk_format);
                ok = false;
            }
            uint32_t faces = ktx.faces ? ktx.faces : 1;
            uint32_t layers = ktx.layers ? ktx.layers : 1;
            uint32_t levels = ktx.levels ? ktx.levels : 1;
            uint32_t depth = ktx.depth ? ktx.depth : 1;
            if (ok && faces == 6 && layers != 1)
            {
                set_error("load_texture(%s): cube map arrays are not a pyco base texture type", path);
                ok = false;
            }
            if (ok && faces != 1 && faces != 6)
            {
                set_error("load_texture(%s): %u faces is neither a plain texture nor a cube map", path, faces);
                ok = false;
            }
            if (ok && depth > 1 && (layers > 1 || faces > 1))
            {
                set_error("load_texture(%s): a 3D texture cannot also have layers or faces", path);
                ok = false;
            }
            texture_type_t type = faces == 6 ? texture_type_t::cube : depth > 1 ? texture_type_t::three_d
                                                                  : layers > 1  ? texture_type_t::two_d_array
                                                                                : texture_type_t::two_d;
            if (ok)
            {
                texture = make_texture(context, {.width = ktx.width, .height = ktx.height, .type = type, .layers = type == texture_type_t::three_d ? depth : (type == texture_type_t::two_d_array ? layers : 0), .format = format, .usage = usage, .mipmap_levels = levels, .label = label});
                ok = is_valid(context, texture);
            }
            // The level index follows the header: byteOffset / byteLength / uncompressedByteLength
            // per level, level 0 first. Within a level the images run layer, then face, then z.
            for (uint32_t level = 0; ok && level < levels; level++)
            {
                const uint8_t *entry = bytes + KTX2_HEADER_SIZE + (size_t)level * 24;
                if ((size_t)(entry - bytes) + 24 > size)
                {
                    set_error("load_texture(%s): the level index runs past the end of the file", path);
                    ok = false;
                    break;
                }
                uint64_t offset = _read_uint64(entry);
                uint64_t length = _read_uint64(entry + 8);
                if (offset > size || length > size - offset)
                {
                    set_error("load_texture(%s): level %u (%llu bytes at %llu) runs past the end of the file", path, level, (unsigned long long)length, (unsigned long long)offset);
                    ok = false;
                    break;
                }
                uint32_t level_width = _mipmap_extent(ktx.width, level);
                uint32_t level_height = _mipmap_extent(ktx.height, level);
                uint32_t level_depth = type == texture_type_t::three_d ? _mipmap_extent(depth, level) : 1;
                uint32_t image_size = texture_format_level_size(format, level_width, level_height);
                uint64_t expected = (uint64_t)image_size * layers * faces * level_depth;
                if (expected != length)
                {
                    set_error("load_texture(%s): level %u holds %llu bytes, expected %llu for %ux%u", path, level, (unsigned long long)length, (unsigned long long)expected, level_width, level_height);
                    ok = false;
                    break;
                }
                for (uint32_t layer = 0; ok && layer < layers; layer++)
                {
                    for (uint32_t face = 0; ok && face < faces; face++)
                    {
                        for (uint32_t z = 0; ok && z < level_depth; z++)
                        {
                            uint64_t image = ((uint64_t)layer * faces + face) * level_depth + z;
                            texture_region_t region = {};
                            region.width = level_width;
                            region.height = level_height;
                            region.depth = 1;
                            region.mipmap_level = level;
                            if (type == texture_type_t::three_d)
                            {
                                region.z = z;
                            }
                            else
                            {
                                region.layer = layer * faces + face;
                            }
                            ok = update(context, texture, bytes + offset + image * image_size, image_size, region);
                        }
                    }
                }
            }
            free(allocator, file, size + 1);
            if (!ok)
            {
                destroy(context, texture);
                return {};
            }
            return texture;
        }
    } // namespace graphics
} // namespace pyco
