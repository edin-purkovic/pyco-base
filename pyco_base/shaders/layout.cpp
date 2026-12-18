// layout.cpp - the pyco base uniform layout, plus each backend's natural layout so the
// emitter can insert explicit padding and make all of them agree.
//
// pyco base layout (see docs/shader-language.md):
//   scalar 4/4, vec2 8/8, vec3 16/16 (reserves 16), vec4 16/16, float4x4 64/16,
//   struct: align 16, size rounded up to 16, arrays: align 16, element size must be a
//   multiple of 16. bool, float2x2 and float3x3 are rejected.
//
// Every size here is a uint32_t and is never wrapped: a type holds MAXIMUM_TYPE_SCALARS at most,
// counted where it is made, and every 16-byte row of this layout - the largest of them - holds a scalar, so a size is
// 16 times that at most. A type past it never reaches here.

#include "internal.h"

namespace pyco
{
    namespace shaders
    {
        static uint32_t _round_up(uint32_t value, uint32_t alignment) { return (value + alignment - 1) / alignment * alignment; }

        static bool _uniform_layout(compiler_t *compiler, type_t type, location_t location, uint32_t *size, uint32_t *alignment)
        {
            if (type.array_count)
            {
                type_t element = _type_element(type);
                uint32_t element_size = 0;
                uint32_t element_alignment = 0;
                if (!_uniform_layout(compiler, element, location, &element_size, &element_alignment))
                {
                    return false;
                }
                if (element_size % 16 != 0)
                {
                    _error(compiler, location, "arrays in uniform blocks need 16-byte elements (float4, int4, uint4, float4x4 or a struct); '%s' is %u bytes", _type_name(compiler, element), element_size);
                    return false;
                }
                *size = element_size * type.array_count;
                *alignment = 16;
                return true;
            }
            switch (type.kind)
            {
            case type_kind_t::scalar:
                if (type.scalar == scalar_t::boolean)
                {
                    _error(compiler, location, "bool is not allowed in a uniform block (it has no portable size); use uint");
                    return false;
                }
                *size = 4;
                *alignment = 4;
                return true;
            case type_kind_t::vector:
                if (type.scalar == scalar_t::boolean)
                {
                    _error(compiler, location, "bool vectors are not allowed in a uniform block; use uint");
                    return false;
                }
                *size = type.rows == 2 ? 8 : 16;
                *alignment = type.rows == 2 ? 8 : 16;
                return true;
            case type_kind_t::matrix:
                if (type.rows != 4 || type.columns != 4)
                {
                    _error(compiler, location, "only float4x4 is allowed in a uniform block (%s packs differently per backend); use float4 columns", _type_name(compiler, type));
                    return false;
                }
                *size = 64;
                *alignment = 16;
                return true;
            case type_kind_t::structure:
                if (!_layout_uniform_struct(compiler, type.structure, location))
                {
                    return false;
                }
                *size = type.structure->uniform_size;
                *alignment = 16;
                return true;
            default:
                _error(compiler, location, "'%s' cannot be part of a uniform block", _type_name(compiler, type));
                return false;
            }
        }

        bool _layout_uniform_struct(compiler_t *compiler, struct_declaration_t *structure, location_t use_location)
        {
            PYCO_UNUSED(use_location);
            if (structure->uniform_size)
            {
                return true;
            }
            uint32_t cursor = 0;
            for (uint32_t member_index = 0; member_index < structure->members.length; member_index++)
            {
                member_t *member = &structure->members.data[member_index];
                uint32_t size = 0;
                uint32_t alignment = 0;
                if (!_uniform_layout(compiler, member->type, member->location, &size, &alignment))
                {
                    return false;
                }
                cursor = _round_up(cursor, alignment);
                member->offset = cursor;
                member->size = size;
                cursor += size;
            }
            structure->uniform_size = cursor == 0 ? 16 : _round_up(cursor, 16);
            structure->used_in_uniform = true;
            return true;
        }

        // Storage buffer elements: the stride must agree between StructuredBuffer<T> (HLSL
        // packs at 4 bytes) and device T* (MSL, natural). Structs get the padded layout;
        // float3 is rejected because its stride differs (12 vs 16).
        bool _storage_element_layout(compiler_t *compiler, type_t element, location_t location, uint32_t *size)
        {
            switch (element.kind)
            {
            case type_kind_t::scalar:
                if (element.scalar == scalar_t::boolean)
                {
                    break;
                }
                *size = 4;
                return true;
            case type_kind_t::vector:
                if (element.scalar == scalar_t::boolean || element.rows == 3)
                {
                    break;
                }
                *size = element.rows * 4;
                return true;
            case type_kind_t::matrix:
                if (element.rows != 4 || element.columns != 4)
                {
                    break;
                }
                *size = 64;
                return true;
            case type_kind_t::structure:
                if (!_layout_uniform_struct(compiler, element.structure, location))
                {
                    return false;
                }
                *size = element.structure->uniform_size;
                return true;
            default:
                break;
            }
            _error(compiler, location, "'%s' cannot be a storage buffer element (bool, float3 and small matrices pack differently per backend); use a struct, float4 or float4x4", _type_name(compiler, element));
            return false;
        }

        void _natural_layout(layout_target_t target, type_t type, uint32_t *size, uint32_t *alignment)
        {
            if (type.array_count)
            {
                uint32_t element_size = 0;
                uint32_t element_alignment = 0;
                _natural_layout(target, _type_element(type), &element_size, &element_alignment);
                // Only 16-byte-multiple elements reach here, so every backend's stride is the element size.
                *size = element_size * type.array_count;
                *alignment = target == layout_target_t::hlsl ? 16 : element_alignment;
                return;
            }
            switch (type.kind)
            {
            case type_kind_t::scalar:
                *size = 4;
                *alignment = 4;
                return;
            case type_kind_t::vector:
                switch (target)
                {
                case layout_target_t::msl:
                    *size = type.rows == 2 ? 8 : 16;
                    *alignment = *size;
                    return;
                case layout_target_t::hlsl:
                    *size = type.rows * 4;
                    *alignment = 4; // pyco base offsets never straddle a 16-byte register
                    return;
                case layout_target_t::cpp:
                    *size = type.rows * 4;
                    *alignment = 4;
                    return;
                }
                return;
            case type_kind_t::matrix:
                *size = 64;
                *alignment = target == layout_target_t::cpp ? 4 : 16;
                return;
            case type_kind_t::structure:
            {
                // explicit padding makes the emitted size exactly the pyco base size on every backend
                *size = type.structure->uniform_size;
                if (target == layout_target_t::hlsl)
                {
                    *alignment = 16;
                    return;
                }
                if (target == layout_target_t::cpp)
                {
                    *alignment = 4;
                    return;
                }
                uint32_t maximum_alignment = 4;
                for (uint32_t member_index = 0; member_index < type.structure->members.length; member_index++)
                {
                    uint32_t member_size = 0;
                    uint32_t member_alignment = 0;
                    _natural_layout(target, type.structure->members.data[member_index].type, &member_size, &member_alignment);
                    if (member_alignment > maximum_alignment)
                    {
                        maximum_alignment = member_alignment;
                    }
                }
                *alignment = maximum_alignment;
                return;
            }
            default:
                *size = 0;
                *alignment = 4;
                return;
            }
        }
    } // namespace shaders
} // namespace pyco
