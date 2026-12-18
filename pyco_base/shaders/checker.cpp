// checker.cpp - name resolution, type checking, entry point validation, resource
// usage analysis. Every expression leaves with its type set; the emitter never
// guesses.

#include "internal.h"
#include <stdio.h>
#include <string.h>

namespace pyco
{
    namespace shaders
    {
        // ---- types -----------------------------------------------------------------

        type_t _type_scalar(scalar_t scalar)
        {
            type_t type = {};
            type.kind = type_kind_t::scalar;
            type.scalar = scalar;
            type.rows = 1;
            type.columns = 1;
            return type;
        }

        type_t _type_vector(scalar_t scalar, uint32_t rows)
        {
            if (rows == 1)
            {
                return _type_scalar(scalar);
            }
            type_t type = {};
            type.kind = type_kind_t::vector;
            type.scalar = scalar;
            type.rows = rows;
            type.columns = 1;
            return type;
        }

        type_t _type_matrix(uint32_t rows, uint32_t columns)
        {
            type_t type = {};
            type.kind = type_kind_t::matrix;
            type.scalar = scalar_t::float32;
            type.rows = rows;
            type.columns = columns;
            return type;
        }

        type_t _type_element(type_t type)
        {
            type.array_count = 0;
            return type;
        }

        bool _type_equals(type_t first, type_t second)
        {
            return first.kind == second.kind && first.scalar == second.scalar && first.rows == second.rows && first.columns == second.columns && first.array_count == second.array_count && first.structure == second.structure;
        }

        bool _type_is_scalar_or_vector(type_t type)
        {
            return type.array_count == 0 && (type.kind == type_kind_t::scalar || type.kind == type_kind_t::vector);
        }

        bool _type_is_numeric(type_t type)
        {
            return _type_is_scalar_or_vector(type) && type.scalar != scalar_t::boolean;
        }

        bool _type_is_resource(type_t type)
        {
            return type.kind == type_kind_t::texture2d || type.kind == type_kind_t::sampler || type.kind == type_kind_t::storage_buffer || type.kind == type_kind_t::storage_texture2d;
        }

        // The value type behind a storage resource: buffer element or texture texel.
        type_t _storage_element_type(type_t type)
        {
            type_t element = {};
            element.scalar = type.scalar;
            element.rows = type.rows;
            element.columns = type.columns;
            element.structure = type.structure;
            if (type.structure)
            {
                element.kind = type_kind_t::structure;
            }
            else if (type.columns > 1)
            {
                element.kind = type_kind_t::matrix;
            }
            else if (type.rows > 1)
            {
                element.kind = type_kind_t::vector;
            }
            else
            {
                element.kind = type_kind_t::scalar;
            }
            return element;
        }

        static bool _type_is_float_gen(type_t type) { return _type_is_scalar_or_vector(type) && type.scalar == scalar_t::float32; }
        static bool _type_is_float_vector(type_t type) { return type.array_count == 0 && type.kind == type_kind_t::vector && type.scalar == scalar_t::float32; }
        static bool _type_is_bool_gen(type_t type) { return _type_is_scalar_or_vector(type) && type.scalar == scalar_t::boolean; }
        static bool _type_is_integer_gen(type_t type) { return _type_is_scalar_or_vector(type) && (type.scalar == scalar_t::int32 || type.scalar == scalar_t::uint32); }
        static bool _type_is_uint_gen(type_t type) { return _type_is_scalar_or_vector(type) && type.scalar == scalar_t::uint32; }
        static bool _type_is_scalar(type_t type, scalar_t scalar) { return type.array_count == 0 && type.kind == type_kind_t::scalar && type.scalar == scalar; }
        static bool _type_is_matrix(type_t type) { return type.array_count == 0 && type.kind == type_kind_t::matrix; }

        uint32_t _type_component_count(type_t type) { return type.rows * type.columns; }

        const char *_scalar_name(scalar_t scalar)
        {
            switch (scalar)
            {
            case scalar_t::boolean:
                return "bool";
            case scalar_t::int32:
                return "int";
            case scalar_t::uint32:
                return "uint";
            case scalar_t::float32:
                return "float";
            default:
                return "?";
            }
        }

        static const char *_texture_type_name(texture_dimension_t dimension, bool depth)
        {
            switch (dimension)
            {
            case texture_dimension_t::two_d_array:
                return depth ? "depth_texture2d_array_t" : "texture2d_array_t";
            case texture_dimension_t::cube:
                return depth ? "depth_texturecube_t" : "texturecube_t";
            case texture_dimension_t::three_d:
                return "texture3d_t";
            case texture_dimension_t::two_d:
            default:
                return depth ? "depth_texture2d_t" : "texture2d_t";
            }
        }

        static const char *_storage_texture_type_name(texture_dimension_t dimension)
        {
            return dimension == texture_dimension_t::two_d_array ? "storage_texture2d_array_t" : dimension == texture_dimension_t::three_d ? "storage_texture3d_t"
                                                                                                                                           : "storage_texture2d_t";
        }

        // Coordinate width for sampling / load / store, and for texture_size
        uint32_t _texture_coordinate_rows(texture_dimension_t dimension) { return dimension == texture_dimension_t::two_d ? 2 : 3; }
        uint32_t _texture_size_rows(texture_dimension_t dimension) { return dimension == texture_dimension_t::two_d || dimension == texture_dimension_t::cube ? 2 : 3; }

        // **A spelling that holds an identifier is formatted whole**: a struct's name - and a storage type's
        // element, which may be one - goes straight into the compiler's allocator at its own length. `buffer` holds only
        // the spellings its own lines bound: a vector's (a scalar's table name and one `%u`), a matrix's (`float%ux%u`) and
        // a non-float texture's (two table names) - at most 5 + 10 + 1 + 10 bytes, or two names of a fixed table. Refused,
        // the compiler is not held and "" stands in, said once - which the symbol table's door reads.
        const char *_type_name(compiler_t *compiler, type_t type)
        {
            const char *base = "?";
            char buffer[64];
            const char *whole = nullptr; // a spelling made at its length, its array's count included
            bool named = false;          // ... one is made: `whole` null then means refused
            switch (type.kind)
            {
            case type_kind_t::void_type:
                base = "void";
                break;
            case type_kind_t::scalar:
                base = _scalar_name(type.scalar);
                break;
            case type_kind_t::vector:
                snprintf(buffer, sizeof(buffer), "%s%u", _scalar_name(type.scalar), type.rows);
                base = buffer;
                break;
            case type_kind_t::matrix:
                snprintf(buffer, sizeof(buffer), "float%ux%u", type.rows, type.columns);
                base = buffer;
                break;
            case type_kind_t::structure:
                named = true;
                whole = type.array_count ? string_format(compiler->allocator, "%.*s[%u]", (int)type.structure->name.length, type.structure->name.data, type.array_count)
                                         : string_format(compiler->allocator, "%.*s", (int)type.structure->name.length, type.structure->name.data);
                break;
            case type_kind_t::texture2d:
                if (!type.depth && type.scalar != scalar_t::float32)
                {
                    snprintf(buffer, sizeof(buffer), "%s<%s4>", _texture_type_name(type.dimension, false), _scalar_name(type.scalar));
                    base = buffer;
                    break;
                }
                base = _texture_type_name(type.dimension, type.depth);
                break;
            case type_kind_t::sampler:
                base = type.depth ? "compare_sampler_t" : "sampler_t";
                break;
            case type_kind_t::storage_buffer:
            case type_kind_t::storage_texture2d:
            {
                const char *element = _type_name(compiler, _storage_element_type(type)); // an element struct's name, whole
                const char *storage = type.kind == type_kind_t::storage_buffer ? "storage_buffer_t" : _storage_texture_type_name(type.dimension);
                named = true;
                whole = type.array_count ? string_format(compiler->allocator, "%s%s<%s>[%u]", type.readwrite ? "readwrite_" : "", storage, element, type.array_count)
                                         : string_format(compiler->allocator, "%s%s<%s>", type.readwrite ? "readwrite_" : "", storage, element);
                break;
            }
            default:
                break;
            }
            // refused, said once: a diagnostic after it says nothing, so "" stands in for the name
            const char *name = named ? whole : (type.array_count ? string_format(compiler->allocator, "%s[%u]", base, type.array_count) : string_format(compiler->allocator, "%s", base));
            if (!name)
            {
                _compiler_not_held(compiler);
                return "";
            }
            return name;
        }

        // ---- the language's words -----------------------------------------------------
        // The tables the checker rejects a name against, at file scope because an editor asks
        // for them too: the accessors below hand them out through internal.h, and
        // pyco-shaderc --keywords writes them into the text module's committed header. One
        // definition, so the compiler and the editor cannot disagree about what a word is.

        struct base_t
        {
            const char *name;
            scalar_t scalar;
        };
        static const base_t BASES[] = {{"bool", scalar_t::boolean}, {"int", scalar_t::int32}, {"uint", scalar_t::uint32}, {"float", scalar_t::float32}};

        static const char *RESOURCE_TYPES[] = {"texture2d_t", "texture2d_array_t", "texturecube_t", "texture3d_t", "depth_texture2d_t", "depth_texture2d_array_t", "depth_texturecube_t", "sampler_t", "compare_sampler_t", "storage_buffer_t", "readwrite_storage_buffer_t", "storage_texture2d_t", "readwrite_storage_texture2d_t", "storage_texture2d_array_t", "readwrite_storage_texture2d_array_t", "storage_texture3d_t", "readwrite_storage_texture3d_t"};

        // Reserved words, and the two literals apart from them: an editor colors a literal as a
        // constant and not as a keyword. A declaration may take neither, so _check_name walks
        // both - the split is for the editor, never for the language.
        static const char *KEYWORDS[] = {"struct", "uniform", "const", "shared", "groupshared", "if", "else", "for", "while", "do", "return", "break", "continue", "discard", "in", "out", "inout", "void"};
        static const char *CONSTANTS[] = {"true", "false"};

        // Every name _parse_type_name accepts, written out: it parses structurally (a base plus a
        // suffix) and an editor needs the list. The static_assert is the guard - a fifth scalar
        // base has to be added here as well, and the build says so.
        static_assert(PYCO_COUNT_OF(BASES) == 4, "the scalar bases changed: TYPE_NAMES, which is what an editor colors, must follow them");
        static const char *TYPE_NAMES[] = {
            "void",
            "bool",
            "bool2",
            "bool3",
            "bool4",
            "int",
            "int2",
            "int3",
            "int4",
            "uint",
            "uint2",
            "uint3",
            "uint4",
            "float",
            "float2",
            "float3",
            "float4",
            "float2x2",
            "float3x3",
            "float4x4",
        };

        bool _parse_type_name(string_t name, type_t *type)
        {
            *type = {};
            if (string_equals(name, string("void")))
            {
                type->kind = type_kind_t::void_type;
                return true;
            }
            for (uint32_t base_index = 0; base_index < PYCO_COUNT_OF(BASES); base_index++)
            {
                string_t base = string(BASES[base_index].name);
                if (name.length < base.length || memcmp(name.data, base.data, base.length) != 0)
                {
                    continue;
                }
                string_t suffix = {name.data + base.length, name.length - base.length};
                if (suffix.length == 0)
                {
                    *type = _type_scalar(BASES[base_index].scalar);
                    return true;
                }
                if (suffix.length == 1 && suffix.data[0] >= '2' && suffix.data[0] <= '4')
                {
                    *type = _type_vector(BASES[base_index].scalar, (uint32_t)(suffix.data[0] - '0'));
                    return true;
                }
                if (suffix.length == 3 && suffix.data[1] == 'x' && suffix.data[0] >= '2' && suffix.data[0] <= '4' && suffix.data[2] >= '2' && suffix.data[2] <= '4' && BASES[base_index].scalar == scalar_t::float32)
                {
                    uint32_t rows = (uint32_t)(suffix.data[0] - '0');
                    uint32_t columns = (uint32_t)(suffix.data[2] - '0');
                    if (rows != columns)
                    {
                        return false; // only square matrices
                    }
                    *type = _type_matrix(rows, columns);
                    return true;
                }
            }
            return false;
        }

        // ---- intrinsics ------------------------------------------------------------

        static const intrinsic_t INTRINSICS[] = {
            {"abs", intrinsic_family_t::unary_numeric, nullptr, nullptr},
            {"sign", intrinsic_family_t::unary_numeric, nullptr, nullptr},
            {"floor", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"ceil", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"round", intrinsic_family_t::unary_float, nullptr, "rint"}, // nearest even on both
            {"trunc", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"frac", intrinsic_family_t::unary_float, nullptr, "fract"},
            {"saturate", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"sqrt", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"rsqrt", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"exp", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"exp2", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"log", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"log2", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"sin", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"cos", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"tan", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"asin", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"acos", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"atan", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"sinh", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"cosh", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"tanh", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"radians", intrinsic_family_t::unary_float, nullptr, nullptr}, // MSL: emitted as a multiply
            {"degrees", intrinsic_family_t::unary_float, nullptr, nullptr},
            {"pow", intrinsic_family_t::binary_float, nullptr, nullptr},
            {"atan2", intrinsic_family_t::binary_float, nullptr, nullptr},
            {"fmod", intrinsic_family_t::binary_float, nullptr, nullptr},
            {"min", intrinsic_family_t::binary_numeric, nullptr, nullptr},
            {"max", intrinsic_family_t::binary_numeric, nullptr, nullptr},
            {"clamp", intrinsic_family_t::clamp, nullptr, nullptr},
            {"lerp", intrinsic_family_t::lerp, nullptr, "mix"},
            {"smoothstep", intrinsic_family_t::smoothstep, nullptr, nullptr},
            {"step", intrinsic_family_t::step, nullptr, nullptr},
            {"mad", intrinsic_family_t::mad, nullptr, "fma"},
            {"dot", intrinsic_family_t::dot, nullptr, nullptr},
            {"cross", intrinsic_family_t::cross, nullptr, nullptr},
            {"length", intrinsic_family_t::length, nullptr, nullptr},
            {"distance", intrinsic_family_t::distance, nullptr, nullptr},
            {"normalize", intrinsic_family_t::normalize, nullptr, nullptr},
            {"reflect", intrinsic_family_t::reflect, nullptr, nullptr},
            {"refract", intrinsic_family_t::refract, nullptr, nullptr},
            {"transpose", intrinsic_family_t::transpose, nullptr, nullptr},
            {"determinant", intrinsic_family_t::determinant, nullptr, nullptr},
            {"any", intrinsic_family_t::any_all, nullptr, nullptr},
            {"all", intrinsic_family_t::any_all, nullptr, nullptr},
            {"isnan", intrinsic_family_t::is_nan_inf, nullptr, nullptr},
            {"isinf", intrinsic_family_t::is_nan_inf, nullptr, nullptr},
            {"asfloat", intrinsic_family_t::as_float, nullptr, nullptr},
            {"asint", intrinsic_family_t::as_int, nullptr, nullptr},
            {"asuint", intrinsic_family_t::as_uint, nullptr, nullptr},
            {"sample", intrinsic_family_t::sample, nullptr, nullptr},
            {"sample_level", intrinsic_family_t::sample_level, nullptr, nullptr},
            {"sample_compare", intrinsic_family_t::sample_compare, nullptr, nullptr},
            {"texture_size", intrinsic_family_t::texture_size, nullptr, nullptr},
            {"ddx", intrinsic_family_t::derivative, nullptr, "dfdx"},
            {"ddy", intrinsic_family_t::derivative, nullptr, "dfdy"},
            {"fwidth", intrinsic_family_t::derivative, nullptr, nullptr},
            {"load", intrinsic_family_t::load, nullptr, nullptr},
            {"store", intrinsic_family_t::store, nullptr, nullptr},
            {"barrier", intrinsic_family_t::barrier, nullptr, nullptr},
            {"atomic_add", intrinsic_family_t::atomic, "InterlockedAdd", "atomic_fetch_add_explicit"},
            {"atomic_min", intrinsic_family_t::atomic, "InterlockedMin", "atomic_fetch_min_explicit"},
            {"atomic_max", intrinsic_family_t::atomic, "InterlockedMax", "atomic_fetch_max_explicit"},
            {"atomic_and", intrinsic_family_t::atomic, "InterlockedAnd", "atomic_fetch_and_explicit"},
            {"atomic_or", intrinsic_family_t::atomic, "InterlockedOr", "atomic_fetch_or_explicit"},
            {"atomic_xor", intrinsic_family_t::atomic, "InterlockedXor", "atomic_fetch_xor_explicit"},
            {"atomic_exchange", intrinsic_family_t::atomic, "InterlockedExchange", "atomic_exchange_explicit"},
            {"atomic_compare_exchange", intrinsic_family_t::atomic_compare_exchange, nullptr, nullptr},
            {"sample_bias", intrinsic_family_t::sample_bias, nullptr, nullptr},
            {"sample_grad", intrinsic_family_t::sample_grad, nullptr, nullptr},
            {"gather", intrinsic_family_t::gather, nullptr, nullptr},
            {"countbits", intrinsic_family_t::unary_uint, nullptr, "popcount"},
            {"reversebits", intrinsic_family_t::unary_uint, nullptr, "reverse_bits"},
            {"firstbithigh", intrinsic_family_t::unary_uint, nullptr, "_firstbithigh"}, // MSL helper: clz with the zero case
            {"firstbitlow", intrinsic_family_t::unary_uint, nullptr, "_firstbitlow"},   // MSL helper: ctz with the zero case
            {"f32tof16", intrinsic_family_t::float_to_half, nullptr, nullptr},
            {"f16tof32", intrinsic_family_t::half_to_float, nullptr, nullptr},
            {"pack_half2x16", intrinsic_family_t::pack, "_pack_half2x16", nullptr, 2}, // MSL: as_type over half2
            {"unpack_half2x16", intrinsic_family_t::unpack, "_unpack_half2x16", nullptr, 2},
            {"pack_unorm4x8", intrinsic_family_t::pack, "_pack_unorm4x8", "pack_float_to_unorm4x8", 4},
            {"unpack_unorm4x8", intrinsic_family_t::unpack, "_unpack_unorm4x8", "unpack_unorm4x8_to_float", 4},
            {"pack_snorm4x8", intrinsic_family_t::pack, "_pack_snorm4x8", "pack_float_to_snorm4x8", 4},
            {"unpack_snorm4x8", intrinsic_family_t::unpack, "_unpack_snorm4x8", "unpack_snorm4x8_to_float", 4},
            {"pack_unorm2x16", intrinsic_family_t::pack, "_pack_unorm2x16", "pack_float_to_unorm2x16", 2},
            {"unpack_unorm2x16", intrinsic_family_t::unpack, "_unpack_unorm2x16", "unpack_unorm2x16_to_float", 2},
            {"pack_snorm2x16", intrinsic_family_t::pack, "_pack_snorm2x16", "pack_float_to_snorm2x16", 2},
            {"unpack_snorm2x16", intrinsic_family_t::unpack, "_unpack_snorm2x16", "unpack_snorm2x16_to_float", 2},
            {"ldexp", intrinsic_family_t::ldexp, nullptr, nullptr},
            {"frexp", intrinsic_family_t::frexp, "_frexp", nullptr}, // HLSL helper: int exponent, signed mantissa
            {"modf", intrinsic_family_t::modf, nullptr, nullptr},
            {"sincos", intrinsic_family_t::sincos, nullptr, nullptr},
        };

        const intrinsic_t *_intrinsic_table(uint32_t *count)
        {
            *count = PYCO_COUNT_OF(INTRINSICS);
            return INTRINSICS;
        }

        // The word tables an editor asks for, handed out in the compiler's own order: the
        // generator sorts them into the text module's committed header and the drift case checks
        // that header against exactly these.
        const char *const *_keywords(uint32_t *count)
        {
            *count = PYCO_COUNT_OF(KEYWORDS);
            return KEYWORDS;
        }

        const char *const *_type_names(uint32_t *count)
        {
            *count = PYCO_COUNT_OF(TYPE_NAMES);
            return TYPE_NAMES;
        }

        const char *const *_resource_type_names(uint32_t *count)
        {
            *count = PYCO_COUNT_OF(RESOURCE_TYPES);
            return RESOURCE_TYPES;
        }

        const char *const *_constants(uint32_t *count)
        {
            *count = PYCO_COUNT_OF(CONSTANTS);
            return CONSTANTS;
        }

        static int32_t _find_intrinsic(string_t name)
        {
            for (uint32_t intrinsic_index = 0; intrinsic_index < PYCO_COUNT_OF(INTRINSICS); intrinsic_index++)
            {
                if (string_equals(name, string(INTRINSICS[intrinsic_index].name)))
                {
                    return (int32_t)intrinsic_index;
                }
            }
            return -1;
        }

        // ---- scopes ----------------------------------------------------------------

        // **A refused mark is said, and its pop finds none**: a pop with no mark is otherwise a bug, and
        // list_pop stops it; after a refusal it is the push that was refused, and nothing the check makes is used.
        static void _scope_push(compiler_t *compiler)
        {
            if (!list_push(&compiler->scope_marks, compiler->scope_variables.length))
            {
                _compiler_not_held(compiler);
            }
        }

        static void _scope_pop(compiler_t *compiler)
        {
            if (compiler->not_held && !compiler->scope_marks.length)
            {
                return;
            }
            compiler->scope_variables.length = list_pop(&compiler->scope_marks);
        }

        static variable_t *_lookup(compiler_t *compiler, string_t name)
        {
            for (uint32_t variable_index = compiler->scope_variables.length; variable_index > 0; variable_index--)
            {
                variable_t *variable = compiler->scope_variables.data[variable_index - 1];
                if (string_equals(variable->name, name))
                {
                    return variable;
                }
            }
            for (uint32_t variable_index = 0; variable_index < compiler->globals.length; variable_index++)
            {
                if (string_equals(compiler->globals.data[variable_index]->name, name))
                {
                    return compiler->globals.data[variable_index];
                }
            }
            return nullptr;
        }

        static function_t *_find_function(compiler_t *compiler, string_t name)
        {
            for (uint32_t function_index = 0; function_index < compiler->module.functions.length; function_index++)
            {
                if (string_equals(compiler->module.functions.data[function_index]->name, name))
                {
                    return compiler->module.functions.data[function_index];
                }
            }
            return nullptr;
        }

        static struct_declaration_t *_find_struct(compiler_t *compiler, string_t name)
        {
            for (uint32_t struct_index = 0; struct_index < compiler->module.structures.length; struct_index++)
            {
                if (string_equals(compiler->module.structures.data[struct_index]->name, name))
                {
                    return compiler->module.structures.data[struct_index];
                }
            }
            return nullptr;
        }

        // Every declared name goes through here: reserved suffix, type / intrinsic clashes.
        static bool _check_name(compiler_t *compiler, string_t name, location_t location, const char *what)
        {
            if (name.length && name.data[0] == '_')
            {
                _error(compiler, location, "%s name '%.*s' starts with '_', which is reserved for generated code", what, (int)name.length, name.data);
                return false;
            }
            type_t type = {};
            bool resource_type = false;
            for (uint32_t type_index = 0; type_index < PYCO_COUNT_OF(RESOURCE_TYPES); type_index++)
            {
                resource_type = resource_type || string_equals(name, string(RESOURCE_TYPES[type_index]));
            }
            if (_parse_type_name(name, &type) || resource_type)
            {
                _error(compiler, location, "%s name '%.*s' is a type name", what, (int)name.length, name.data);
                return false;
            }
            if (_find_intrinsic(name) >= 0)
            {
                _error(compiler, location, "%s name '%.*s' is an intrinsic function", what, (int)name.length, name.data);
                return false;
            }
            for (uint32_t keyword_index = 0; keyword_index < PYCO_COUNT_OF(KEYWORDS); keyword_index++)
            {
                if (string_equals(name, string(KEYWORDS[keyword_index])))
                {
                    _error(compiler, location, "%s name '%.*s' is a keyword", what, (int)name.length, name.data);
                    return false;
                }
            }
            for (uint32_t constant_index = 0; constant_index < PYCO_COUNT_OF(CONSTANTS); constant_index++)
            {
                if (string_equals(name, string(CONSTANTS[constant_index])))
                {
                    _error(compiler, location, "%s name '%.*s' is a keyword", what, (int)name.length, name.data);
                    return false;
                }
            }
            return true;
        }

        // One namespace for everything declared at global scope. `self` is the declaration
        // being checked, so it does not collide with itself.
        static bool _check_global_unique(compiler_t *compiler, string_t name, location_t location, const void *self)
        {
            bool taken = false;
            for (uint32_t struct_index = 0; struct_index < compiler->module.structures.length && !taken; struct_index++)
            {
                taken = compiler->module.structures.data[struct_index] != self && string_equals(compiler->module.structures.data[struct_index]->name, name);
            }
            for (uint32_t function_index = 0; function_index < compiler->module.functions.length && !taken; function_index++)
            {
                taken = compiler->module.functions.data[function_index] != self && string_equals(compiler->module.functions.data[function_index]->name, name);
            }
            for (uint32_t block_index = 0; block_index < compiler->module.uniform_blocks.length && !taken; block_index++)
            {
                taken = compiler->module.uniform_blocks.data[block_index] != self && string_equals(compiler->module.uniform_blocks.data[block_index]->name, name);
            }
            for (uint32_t global_index = 0; global_index < compiler->globals.length && !taken; global_index++)
            {
                taken = compiler->globals.data[global_index] != self && string_equals(compiler->globals.data[global_index]->name, name);
            }
            if (taken)
            {
                _error(compiler, location, "'%.*s' is already declared at global scope (structs, functions, uniform blocks and members, resources and constants share one namespace)", (int)name.length, name.data);
                return false;
            }
            return true;
        }

        // ---- expressions -----------------------------------------------------------

        static bool _check_expression(compiler_t *compiler, expression_t *expression);

        static bool _is_lvalue(expression_t *expression)
        {
            switch (expression->kind)
            {
            case expression_kind_t::identifier:
                return expression->variable && (expression->variable->kind == variable_kind_t::local || expression->variable->kind == variable_kind_t::parameter || expression->variable->kind == variable_kind_t::shared) && !expression->variable->is_constant;
            case expression_kind_t::member:
                return _is_lvalue(expression->first);
            case expression_kind_t::swizzle:
            {
                if (!_is_lvalue(expression->first))
                {
                    return false;
                }
                for (uint32_t first_index = 0; first_index < expression->swizzle_count; first_index++)
                {
                    for (uint32_t second_index = first_index + 1; second_index < expression->swizzle_count; second_index++)
                    {
                        if (expression->swizzle[first_index] == expression->swizzle[second_index])
                        {
                            return false;
                        }
                    }
                }
                return true;
            }
            case expression_kind_t::index:
                if (_type_is_matrix(expression->first->type))
                {
                    return false; // a matrix column is not assignable (HLSL cannot express it)
                }
                if (expression->first->type.kind == type_kind_t::storage_buffer)
                {
                    return expression->first->type.readwrite; // elements of a readwrite buffer (identifier or parameter)
                }
                return _is_lvalue(expression->first);
            default:
                return false;
            }
        }

        static void _compute_only(compiler_t *compiler, location_t location, const char *reason)
        {
            function_t *function = compiler->current_function;
            if (function && !function->compute_only_reason)
            {
                function->compute_only_location = location;
                function->compute_only_reason = reason;
            }
        }

        static void _note_resource_use(compiler_t *compiler, variable_t *variable)
        {
            function_t *function = compiler->current_function;
            if (!function)
            {
                return;
            }
            if (variable->kind == variable_kind_t::shared)
            {
                _compute_only(compiler, variable->location, "shared memory");
                for (uint32_t shared_index = 0; shared_index < function->used_shared.length; shared_index++)
                {
                    if (function->used_shared.data[shared_index] == variable->shared)
                    {
                        return;
                    }
                }
                if (!list_push(&function->used_shared, variable->shared))
                {
                    _compiler_not_held(compiler);
                }
                return;
            }
            if (variable->kind == variable_kind_t::resource && variable->type.readwrite)
            {
                _compute_only(compiler, variable->location, "read-write storage resources");
            }
            if (variable->kind == variable_kind_t::uniform_member)
            {
                for (uint32_t block_index = 0; block_index < function->used_blocks.length; block_index++)
                {
                    if (function->used_blocks.data[block_index] == variable->block)
                    {
                        return;
                    }
                }
                if (!list_push(&function->used_blocks, variable->block))
                {
                    _compiler_not_held(compiler);
                }
            }
            else if (variable->kind == variable_kind_t::resource)
            {
                for (uint32_t resource_index = 0; resource_index < function->used_resources.length; resource_index++)
                {
                    if (function->used_resources.data[resource_index] == variable->resource)
                    {
                        return;
                    }
                }
                if (!list_push(&function->used_resources, variable->resource))
                {
                    _compiler_not_held(compiler);
                }
            }
        }

        static void _fragment_only(compiler_t *compiler, location_t location, const char *reason)
        {
            function_t *function = compiler->current_function;
            if (function && !function->fragment_only_reason)
            {
                function->fragment_only_location = location;
                function->fragment_only_reason = reason;
            }
        }

        static bool _check_swizzle(compiler_t *compiler, expression_t *expression)
        {
            type_t base = expression->first->type;
            string_t text = expression->text;
            if (text.length < 1 || text.length > 4)
            {
                _error(compiler, expression->location, "swizzle '.%.*s' must have 1 to 4 components", (int)text.length, text.data);
                return false;
            }
            bool uses_xyzw = false;
            bool uses_rgba = false;
            for (uint32_t character_index = 0; character_index < text.length; character_index++)
            {
                char character = text.data[character_index];
                uint32_t component = 0;
                switch (character)
                {
                case 'x':
                    component = 0;
                    uses_xyzw = true;
                    break;
                case 'y':
                    component = 1;
                    uses_xyzw = true;
                    break;
                case 'z':
                    component = 2;
                    uses_xyzw = true;
                    break;
                case 'w':
                    component = 3;
                    uses_xyzw = true;
                    break;
                case 'r':
                    component = 0;
                    uses_rgba = true;
                    break;
                case 'g':
                    component = 1;
                    uses_rgba = true;
                    break;
                case 'b':
                    component = 2;
                    uses_rgba = true;
                    break;
                case 'a':
                    component = 3;
                    uses_rgba = true;
                    break;
                default:
                    _error(compiler, expression->location, "'%s' has no member '%.*s'", _type_name(compiler, base), (int)text.length, text.data);
                    return false;
                }
                if (component >= base.rows)
                {
                    _error(compiler, expression->location, "swizzle component '%c' is out of range for %s", character, _type_name(compiler, base));
                    return false;
                }
                expression->swizzle[character_index] = (uint8_t)component;
            }
            if (uses_xyzw && uses_rgba)
            {
                _error(compiler, expression->location, "swizzle '.%.*s' mixes xyzw and rgba", (int)text.length, text.data);
                return false;
            }
            expression->kind = expression_kind_t::swizzle;
            expression->swizzle_count = text.length;
            expression->type = _type_vector(base.scalar, text.length);
            _use_swizzle(compiler, expression->text_location, text, expression->type, base);
            return true;
        }

        // **A recursive walk's frame holds its descent alone**: what a level judges once its children are
        // checked is a function of its own, on the stack only for its moment at a leaf, so the frame each level of a
        // nested expression keeps is the descent's - in Debug, where every local keeps its own slot, a judge's
        // locals were most of it. The diagnostics come in the same order: each judge runs where its code ran.
        static bool _judge_member(compiler_t *compiler, expression_t *expression)
        {
            type_t base = expression->first->type;
            if (base.array_count)
            {
                _error(compiler, expression->location, "'%s' is an array; index it before accessing members", _type_name(compiler, base));
                return false;
            }
            if (base.kind == type_kind_t::vector || base.kind == type_kind_t::scalar)
            {
                return _check_swizzle(compiler, expression);
            }
            if (base.kind != type_kind_t::structure)
            {
                _error(compiler, expression->location, "'%s' has no members", _type_name(compiler, base));
                return false;
            }
            struct_declaration_t *structure = base.structure;
            for (uint32_t member_index = 0; member_index < structure->members.length; member_index++)
            {
                if (string_equals(structure->members.data[member_index].name, expression->text))
                {
                    expression->member_index = member_index;
                    expression->type = structure->members.data[member_index].type;
                    _use_member(compiler, expression->text_location, expression->text.length, structure, member_index);
                    return true;
                }
            }
            _error(compiler, expression->location, "'%.*s' has no member '%.*s'", (int)structure->name.length, structure->name.data, (int)expression->text.length, expression->text.data);
            return false;
        }

        static bool _check_member(compiler_t *compiler, expression_t *expression)
        {
            return _check_expression(compiler, expression->first) && _judge_member(compiler, expression);
        }

        static bool _judge_index(compiler_t *compiler, expression_t *expression)
        {
            type_t index_type = expression->second->type;
            if (!_type_is_scalar(index_type, scalar_t::int32) && !_type_is_scalar(index_type, scalar_t::uint32))
            {
                _error(compiler, expression->second->location, "index must be an int or uint, not '%s'", _type_name(compiler, index_type));
                return false;
            }
            type_t base = expression->first->type;
            if (base.array_count)
            {
                if (expression->second->kind == expression_kind_t::literal_int && expression->second->int_value >= base.array_count)
                {
                    _error(compiler, expression->second->location, "index %lld is out of range for '%s'", (long long)expression->second->int_value, _type_name(compiler, base));
                    return false;
                }
                expression->type = _type_element(base);
                return true;
            }
            if (base.kind == type_kind_t::vector)
            {
                expression->type = _type_scalar(base.scalar);
                return true;
            }
            if (base.kind == type_kind_t::matrix)
            {
                expression->type = _type_vector(scalar_t::float32, base.rows); // a column
                return true;
            }
            if (base.kind == type_kind_t::storage_buffer)
            {
                expression->type = _storage_element_type(base);
                return true;
            }
            _error(compiler, expression->location, "'%s' cannot be indexed", _type_name(compiler, base));
            return false;
        }

        static bool _check_index(compiler_t *compiler, expression_t *expression)
        {
            return _check_expression(compiler, expression->first) && _check_expression(compiler, expression->second) && _judge_index(compiler, expression);
        }

        static bool _check_arguments(compiler_t *compiler, expression_t *expression)
        {
            bool ok = true;
            for (uint32_t argument_index = 0; argument_index < expression->arguments.length; argument_index++)
            {
                if (!_check_expression(compiler, expression->arguments.data[argument_index]))
                {
                    ok = false;
                }
            }
            return ok;
        }

        // Its arguments are checked already, by _check_call: this judges them and calls nothing that
        // recurses, so its frame is never on the stack beneath a nested argument.
        static bool _check_constructor(compiler_t *compiler, expression_t *expression, type_t target)
        {
            expression->call_kind = call_kind_t::constructor;
            expression->type = target;
            uint32_t count = expression->arguments.length;
            expression_t **arguments = expression->arguments.data;
            if (target.kind == type_kind_t::scalar)
            {
                if (count != 1 || !_type_is_scalar_or_vector(arguments[0]->type) || arguments[0]->type.kind != type_kind_t::scalar)
                {
                    _error(compiler, expression->location, "%s(...) takes exactly one scalar", _type_name(compiler, target));
                    return false;
                }
                return true;
            }
            if (target.kind == type_kind_t::vector)
            {
                if (count == 1)
                {
                    type_t argument = arguments[0]->type;
                    if (!_type_is_scalar_or_vector(argument) || (argument.kind == type_kind_t::vector && argument.rows != target.rows))
                    {
                        _error(compiler, expression->location, "%s(...) from a single argument needs a scalar (splat) or a %u-component vector (conversion), not '%s'", _type_name(compiler, target), target.rows, _type_name(compiler, argument));
                        return false;
                    }
                    return true;
                }
                uint32_t total = 0;
                for (uint32_t argument_index = 0; argument_index < count; argument_index++)
                {
                    type_t argument = arguments[argument_index]->type;
                    if (!_type_is_scalar_or_vector(argument) || argument.scalar != target.scalar)
                    {
                        _error(compiler, arguments[argument_index]->location, "%s(...) components must be %s scalars or vectors, not '%s' (convert first)", _type_name(compiler, target), _scalar_name(target.scalar), _type_name(compiler, argument));
                        return false;
                    }
                    total += argument.rows;
                }
                if (total != target.rows)
                {
                    _error(compiler, expression->location, "%s(...) needs %u components, got %u", _type_name(compiler, target), target.rows, total);
                    return false;
                }
                return true;
            }
            if (target.kind == type_kind_t::matrix)
            {
                if (count == target.columns)
                {
                    for (uint32_t argument_index = 0; argument_index < count; argument_index++)
                    {
                        if (!_type_equals(arguments[argument_index]->type, _type_vector(scalar_t::float32, target.rows)))
                        {
                            _error(compiler, arguments[argument_index]->location, "%s(...) from columns needs %u float%u arguments", _type_name(compiler, target), target.columns, target.rows);
                            return false;
                        }
                    }
                    return true;
                }
                if (count == target.rows * target.columns)
                {
                    for (uint32_t argument_index = 0; argument_index < count; argument_index++)
                    {
                        if (!_type_is_scalar(arguments[argument_index]->type, scalar_t::float32))
                        {
                            _error(compiler, arguments[argument_index]->location, "%s(...) from scalars needs %u floats in column-major order", _type_name(compiler, target), count);
                            return false;
                        }
                    }
                    return true;
                }
                _error(compiler, expression->location, "%s(...) takes %u column vectors or %u scalars (column-major)", _type_name(compiler, target), target.columns, target.rows * target.columns);
                return false;
            }
            _error(compiler, expression->location, "'%s' has no constructor", _type_name(compiler, target));
            return false;
        }

        // Accepts `argument` where `wanted` is expected, allowing a scalar of the same base
        // to stand in for a vector (recorded in argument_types so the emitter splats it).
        static bool _accept_gen_argument(compiler_t *compiler, expression_t *call, uint32_t argument_index, type_t wanted, bool allow_scalar)
        {
            expression_t *argument = call->arguments.data[argument_index];
            type_t actual = argument->type;
            if (_type_equals(actual, wanted))
            {
                call->argument_types.data[argument_index] = wanted;
                return true;
            }
            if (allow_scalar && wanted.kind == type_kind_t::vector && _type_is_scalar(actual, wanted.scalar))
            {
                call->argument_types.data[argument_index] = wanted; // splat
                return true;
            }
            _error(compiler, argument->location, "argument %u of %.*s(...) must be '%s', not '%s'", argument_index + 1, (int)call->text.length, call->text.data, _type_name(compiler, wanted), _type_name(compiler, actual));
            return false;
        }

        // Records that the function being checked needs a backend helper (see helper_t); the
        // entry point's reachable functions decide what the emitter writes.
        static void _use_helper(compiler_t *compiler, helper_t helper, uint32_t rows)
        {
            if (compiler->current_function)
            {
                compiler->current_function->used_helpers[(uint32_t)helper] |= (uint8_t)(1u << (rows ? rows - 1 : 0));
            }
        }

        // An `out` argument of an intrinsic: an assignable variable, array element or struct
        // member of exactly `wanted` - not a vector component, which MSL cannot pass by reference.
        static bool _check_out_argument(compiler_t *compiler, expression_t *call, uint32_t argument_index, type_t wanted, const char *what)
        {
            expression_t *argument = call->arguments.data[argument_index];
            bool component = argument->kind == expression_kind_t::swizzle || (argument->kind == expression_kind_t::index && argument->first->type.kind == type_kind_t::vector);
            if (!_type_equals(argument->type, wanted) || !_is_lvalue(argument) || component)
            {
                _error(compiler, argument->location, "argument %u of %.*s(...) receives %s and needs an assignable '%s' variable (not a vector component), got '%s'", argument_index + 1, (int)call->text.length, call->text.data, what, _type_name(compiler, wanted), _type_name(compiler, argument->type));
                return false;
            }
            call->argument_types.data[argument_index] = wanted;
            return true;
        }

        // The pack / unpack intrinsics sit in the table in helper_t order, starting at pack_half2x16.
        static helper_t _pack_helper(uint32_t intrinsic_index)
        {
            uint32_t first = (uint32_t)_find_intrinsic(string("pack_half2x16"));
            PYCO_ASSERT(intrinsic_index >= first && intrinsic_index - first < (uint32_t)helper_t::count - (uint32_t)helper_t::pack_half2x16);
            return (helper_t)((uint32_t)helper_t::pack_half2x16 + (intrinsic_index - first));
        }

        // The target of an atomic: an int / uint lvalue rooted in shared memory or in an element
        // of a readwrite storage buffer (identifier or parameter), through any members / indices.
        static bool _atomic_target_root(expression_t *target, bool *shared)
        {
            expression_t *root = target;
            while (root->kind == expression_kind_t::member || root->kind == expression_kind_t::index || root->kind == expression_kind_t::swizzle)
            {
                root = root->first;
            }
            if (root->kind != expression_kind_t::identifier || !root->variable)
            {
                return false;
            }
            if (root->variable->kind == variable_kind_t::shared)
            {
                *shared = true;
                return true;
            }
            bool buffer = root->variable->type.kind == type_kind_t::storage_buffer && root->variable->type.readwrite && (root->variable->kind == variable_kind_t::resource || root->variable->kind == variable_kind_t::parameter);
            if (!buffer || root == target)
            {
                return false; // the buffer itself is not a scalar; an element of it is
            }
            *shared = false;
            return true;
        }

        static bool _check_atomic(compiler_t *compiler, expression_t *expression, const intrinsic_t &intrinsic)
        {
            bool compare_exchange = intrinsic.family == intrinsic_family_t::atomic_compare_exchange;
            uint32_t count = expression->arguments.length;
            uint32_t minimum = compare_exchange ? 3 : 2;
            if (count < minimum || count > minimum + 1)
            {
                _error(compiler, expression->location, "%s(...) takes %u or %u arguments (%s, ..., optional original), got %u", intrinsic.name, minimum, minimum + 1, compare_exchange ? "target, compare, value" : "target, value", count);
                return false;
            }
            expression_t **arguments = expression->arguments.data;
            type_t target = arguments[0]->type;
            bool integer = target.kind == type_kind_t::scalar && target.array_count == 0 && (target.scalar == scalar_t::int32 || target.scalar == scalar_t::uint32);
            bool shared = false;
            if (!integer || !_atomic_target_root(arguments[0], &shared))
            {
                _error(compiler, arguments[0]->location, "%s(...) needs an int or uint element of a readwrite_storage_buffer_t or a shared variable as its target, got '%s'", intrinsic.name, _type_name(compiler, target));
                return false;
            }
            for (uint32_t argument_index = 1; argument_index < minimum; argument_index++)
            {
                if (!_accept_gen_argument(compiler, expression, argument_index, target, false))
                {
                    return false;
                }
            }
            if (count == minimum + 1)
            {
                expression_t *original = arguments[minimum];
                type_t original_type = original->type;
                bool same = original_type.kind == type_kind_t::scalar && original_type.array_count == 0 && original_type.scalar == target.scalar;
                if (!same || !_is_lvalue(original))
                {
                    _error(compiler, original->location, "%s(...): the original value goes into an assignable %s variable, got '%s'", intrinsic.name, target.scalar == scalar_t::int32 ? "int" : "uint", _type_name(compiler, original_type));
                    return false;
                }
            }
            _compute_only(compiler, expression->location, "atomics");
            expression->atomic_shared = shared;
            if (compare_exchange)
            {
                _use_helper(compiler, helper_t::atomic_compare_exchange, 0);
            }
            expression->type.kind = type_kind_t::void_type;
            return true;
        }

        // Its arguments are checked already, by _check_call, as for a constructor: this frame, the
        // checker's largest (5.5 KiB in Debug), is a leaf.
        static bool _check_intrinsic(compiler_t *compiler, expression_t *expression, uint32_t intrinsic_index)
        {
            const intrinsic_t &intrinsic = INTRINSICS[intrinsic_index];
            expression->call_kind = call_kind_t::intrinsic;
            expression->intrinsic = intrinsic_index;
            uint32_t count = expression->arguments.length;
            expression_t **arguments = expression->arguments.data;
            list_init(&expression->argument_types, compiler->allocator, count);
            for (uint32_t argument_index = 0; argument_index < count; argument_index++)
            {
                if (!list_push(&expression->argument_types, arguments[argument_index]->type))
                {
                    _compiler_not_held(compiler); // the list one short is never indexed: the check answers false here
                    return false;
                }
            }

            if (intrinsic.family == intrinsic_family_t::atomic || intrinsic.family == intrinsic_family_t::atomic_compare_exchange)
            {
                return _check_atomic(compiler, expression, intrinsic);
            }

            uint32_t expected_count = 0;
            switch (intrinsic.family)
            {
            case intrinsic_family_t::atomic:
            case intrinsic_family_t::atomic_compare_exchange:
                break; // handled above
            case intrinsic_family_t::unary_float:
            case intrinsic_family_t::unary_numeric:
            case intrinsic_family_t::length:
            case intrinsic_family_t::normalize:
            case intrinsic_family_t::transpose:
            case intrinsic_family_t::determinant:
            case intrinsic_family_t::any_all:
            case intrinsic_family_t::is_nan_inf:
            case intrinsic_family_t::as_float:
            case intrinsic_family_t::as_int:
            case intrinsic_family_t::as_uint:
            case intrinsic_family_t::texture_size:
            case intrinsic_family_t::derivative:
            case intrinsic_family_t::unary_uint:
            case intrinsic_family_t::float_to_half:
            case intrinsic_family_t::half_to_float:
            case intrinsic_family_t::pack:
            case intrinsic_family_t::unpack:
                expected_count = 1;
                break;
            case intrinsic_family_t::binary_float:
            case intrinsic_family_t::binary_numeric:
            case intrinsic_family_t::step:
            case intrinsic_family_t::dot:
            case intrinsic_family_t::cross:
            case intrinsic_family_t::distance:
            case intrinsic_family_t::reflect:
            case intrinsic_family_t::ldexp:
            case intrinsic_family_t::frexp:
            case intrinsic_family_t::modf:
                expected_count = 2;
                break;
            case intrinsic_family_t::clamp:
            case intrinsic_family_t::lerp:
            case intrinsic_family_t::smoothstep:
            case intrinsic_family_t::mad:
            case intrinsic_family_t::refract:
            case intrinsic_family_t::sample:
            case intrinsic_family_t::sincos:
                expected_count = 3;
                break;
            case intrinsic_family_t::sample_level:
            case intrinsic_family_t::sample_compare:
            case intrinsic_family_t::sample_bias:
                expected_count = 4;
                break;
            case intrinsic_family_t::sample_grad:
                expected_count = 5;
                break;
            case intrinsic_family_t::gather:
                expected_count = count >= 4 ? 4 : 3; // the component is optional
                break;
            case intrinsic_family_t::load:
                expected_count = count >= 3 ? 3 : 2; // a sampled texture takes an optional mip level
                break;
            case intrinsic_family_t::store:
                expected_count = 3;
                break;
            case intrinsic_family_t::barrier:
                expected_count = 0;
                break;
            }
            if (count != expected_count)
            {
                _error(compiler, expression->location, "%s(...) takes %u argument%s, got %u", intrinsic.name, expected_count, expected_count == 1 ? "" : "s", count);
                return false;
            }

            if (intrinsic.family == intrinsic_family_t::barrier)
            {
                _compute_only(compiler, expression->location, "barrier()");
                expression->type.kind = type_kind_t::void_type;
                return true;
            }
            type_t first = arguments[0]->type;
            switch (intrinsic.family)
            {
            case intrinsic_family_t::load:
            case intrinsic_family_t::store:
            {
                bool store = intrinsic.family == intrinsic_family_t::store;
                if (!store && first.kind == type_kind_t::texture2d)
                {
                    // sampled textures: load(texture, texel [, level]) fetches one texel, the only read of an integer texture
                    if (first.depth)
                    {
                        _error(compiler, arguments[0]->location, "load(...) does not read depth textures; sample them");
                        return false;
                    }
                    if (first.dimension == texture_dimension_t::cube)
                    {
                        _error(compiler, arguments[0]->location, "load(...) cannot read a cube map (HLSL has no texel access for cube maps); sample it with a direction");
                        return false;
                    }
                    if (!_accept_gen_argument(compiler, expression, 1, _type_vector(scalar_t::uint32, _texture_coordinate_rows(first.dimension)), false))
                    {
                        return false;
                    }
                    if (count == 3 && !_accept_gen_argument(compiler, expression, 2, _type_scalar(scalar_t::uint32), false))
                    {
                        return false;
                    }
                    expression->type = _storage_element_type(first);
                    return true;
                }
                if (first.kind != type_kind_t::storage_texture2d)
                {
                    break;
                }
                if (!store && count == 3)
                {
                    _error(compiler, arguments[2]->location, "a storage texture binds one mip level; load(...) takes (texture, texel)");
                    return false;
                }
                if (store && !first.readwrite)
                {
                    _error(compiler, arguments[0]->location, "store(...) needs a readwrite_storage_texture2d_t");
                    return false;
                }
                if (!store && first.readwrite)
                {
                    _error(compiler, arguments[0]->location, "load(...) needs a read-only storage_texture2d_t; readwrite storage textures are write-only in the shader");
                    return false;
                }
                if (!_accept_gen_argument(compiler, expression, 1, _type_vector(scalar_t::uint32, _texture_coordinate_rows(first.dimension)), false))
                {
                    return false;
                }
                type_t texel = _storage_element_type(first);
                if (store)
                {
                    if (!_accept_gen_argument(compiler, expression, 2, texel, false))
                    {
                        return false;
                    }
                    _compute_only(compiler, expression->location, "store()");
                    expression->type.kind = type_kind_t::void_type;
                    return true;
                }
                expression->type = texel;
                return true;
            }
            case intrinsic_family_t::unary_float:
            case intrinsic_family_t::derivative:
                if (!_type_is_float_gen(first))
                {
                    break;
                }
                if (intrinsic.family == intrinsic_family_t::derivative)
                {
                    _fragment_only(compiler, expression->location, "screen-space derivatives (ddx / ddy / fwidth)");
                }
                expression->type = first;
                return true;
            case intrinsic_family_t::unary_numeric:
                if (!_type_is_numeric(first))
                {
                    break;
                }
                expression->type = first;
                return true;
            case intrinsic_family_t::binary_float:
                if (!_type_is_float_gen(first))
                {
                    break;
                }
                if (!_accept_gen_argument(compiler, expression, 1, first, true))
                {
                    return false;
                }
                expression->type = first;
                return true;
            case intrinsic_family_t::binary_numeric:
                if (!_type_is_numeric(first))
                {
                    break;
                }
                if (!_accept_gen_argument(compiler, expression, 1, first, true))
                {
                    return false;
                }
                expression->type = first;
                return true;
            case intrinsic_family_t::clamp:
                if (!_type_is_numeric(first))
                {
                    break;
                }
                if (!_accept_gen_argument(compiler, expression, 1, first, true) || !_accept_gen_argument(compiler, expression, 2, first, true))
                {
                    return false;
                }
                expression->type = first;
                return true;
            case intrinsic_family_t::lerp:
                if (!_type_is_float_gen(first))
                {
                    break;
                }
                if (!_accept_gen_argument(compiler, expression, 1, first, false) || !_accept_gen_argument(compiler, expression, 2, first, true))
                {
                    return false;
                }
                expression->type = first;
                return true;
            case intrinsic_family_t::smoothstep:
            {
                type_t third = arguments[2]->type;
                if (!_type_is_float_gen(third))
                {
                    _error(compiler, arguments[2]->location, "smoothstep(...) needs a float or float vector as its third argument, not '%s'", _type_name(compiler, third));
                    return false;
                }
                if (!_accept_gen_argument(compiler, expression, 0, third, true) || !_accept_gen_argument(compiler, expression, 1, third, true))
                {
                    return false;
                }
                expression->type = third;
                return true;
            }
            case intrinsic_family_t::step:
            {
                type_t second = arguments[1]->type;
                if (!_type_is_float_gen(second))
                {
                    _error(compiler, arguments[1]->location, "step(...) needs a float or float vector as its second argument, not '%s'", _type_name(compiler, second));
                    return false;
                }
                if (!_accept_gen_argument(compiler, expression, 0, second, true))
                {
                    return false;
                }
                expression->type = second;
                return true;
            }
            case intrinsic_family_t::mad:
                if (!_type_is_float_gen(first))
                {
                    break;
                }
                if (!_accept_gen_argument(compiler, expression, 1, first, false) || !_accept_gen_argument(compiler, expression, 2, first, false))
                {
                    return false;
                }
                expression->type = first;
                return true;
            case intrinsic_family_t::dot:
            case intrinsic_family_t::distance:
                if (!_type_is_float_vector(first))
                {
                    break;
                }
                if (!_accept_gen_argument(compiler, expression, 1, first, false))
                {
                    return false;
                }
                expression->type = _type_scalar(scalar_t::float32);
                return true;
            case intrinsic_family_t::cross:
                if (!_type_equals(first, _type_vector(scalar_t::float32, 3)))
                {
                    break;
                }
                if (!_accept_gen_argument(compiler, expression, 1, first, false))
                {
                    return false;
                }
                expression->type = first;
                return true;
            case intrinsic_family_t::length:
                if (!_type_is_float_vector(first))
                {
                    break;
                }
                expression->type = _type_scalar(scalar_t::float32);
                return true;
            case intrinsic_family_t::normalize:
                if (!_type_is_float_vector(first))
                {
                    break;
                }
                expression->type = first;
                return true;
            case intrinsic_family_t::reflect:
                if (!_type_is_float_vector(first))
                {
                    break;
                }
                if (!_accept_gen_argument(compiler, expression, 1, first, false))
                {
                    return false;
                }
                expression->type = first;
                return true;
            case intrinsic_family_t::refract:
                if (!_type_is_float_vector(first))
                {
                    break;
                }
                if (!_accept_gen_argument(compiler, expression, 1, first, false) || !_accept_gen_argument(compiler, expression, 2, _type_scalar(scalar_t::float32), false))
                {
                    return false;
                }
                expression->type = first;
                return true;
            case intrinsic_family_t::transpose:
                if (!_type_is_matrix(first))
                {
                    break;
                }
                expression->type = _type_matrix(first.columns, first.rows);
                return true;
            case intrinsic_family_t::determinant:
                if (!_type_is_matrix(first))
                {
                    break;
                }
                expression->type = _type_scalar(scalar_t::float32);
                return true;
            case intrinsic_family_t::any_all:
                if (!_type_is_bool_gen(first))
                {
                    break;
                }
                expression->type = _type_scalar(scalar_t::boolean);
                return true;
            case intrinsic_family_t::is_nan_inf:
                if (!_type_is_float_gen(first))
                {
                    break;
                }
                expression->type = _type_vector(scalar_t::boolean, first.rows);
                return true;
            case intrinsic_family_t::as_float:
                if (!_type_is_integer_gen(first))
                {
                    break;
                }
                expression->type = _type_vector(scalar_t::float32, first.rows);
                return true;
            case intrinsic_family_t::as_int:
                if (!_type_is_numeric(first) || first.scalar == scalar_t::int32)
                {
                    break;
                }
                expression->type = _type_vector(scalar_t::int32, first.rows);
                return true;
            case intrinsic_family_t::as_uint:
                if (!_type_is_numeric(first) || first.scalar == scalar_t::uint32)
                {
                    break;
                }
                expression->type = _type_vector(scalar_t::uint32, first.rows);
                return true;
            case intrinsic_family_t::sample:
            case intrinsic_family_t::sample_level:
            case intrinsic_family_t::sample_bias:
            case intrinsic_family_t::sample_grad:
            case intrinsic_family_t::gather:
            {
                if (first.kind != type_kind_t::texture2d)
                {
                    break;
                }
                if (first.scalar != scalar_t::float32)
                {
                    _error(compiler, arguments[0]->location, "%s(...) cannot filter '%s'; integer textures are read with load(...)", intrinsic.name, _type_name(compiler, first));
                    return false;
                }
                if (arguments[1]->type.kind != type_kind_t::sampler || arguments[1]->type.depth)
                {
                    _error(compiler, arguments[1]->location, "%s(...) needs a sampler_t as its second argument%s", intrinsic.name, arguments[1]->type.kind == type_kind_t::sampler ? " (a compare_sampler_t only works with sample_compare)" : "");
                    return false;
                }
                if (!_accept_gen_argument(compiler, expression, 2, _type_vector(scalar_t::float32, _texture_coordinate_rows(first.dimension)), false))
                {
                    return false;
                }
                switch (intrinsic.family)
                {
                case intrinsic_family_t::sample_level:
                case intrinsic_family_t::sample_bias:
                    if (!_accept_gen_argument(compiler, expression, 3, _type_scalar(scalar_t::float32), false))
                    {
                        return false;
                    }
                    if (intrinsic.family == intrinsic_family_t::sample_bias)
                    {
                        _fragment_only(compiler, expression->location, "sample_bias(...) (a level bias needs the implicit derivatives)");
                    }
                    break;
                case intrinsic_family_t::sample_grad:
                {
                    // derivatives of the coordinate: 2D for 2D textures and arrays (per layer), 3D for cube maps and volumes
                    bool three = first.dimension == texture_dimension_t::cube || first.dimension == texture_dimension_t::three_d;
                    type_t gradient = _type_vector(scalar_t::float32, three ? 3 : 2);
                    if (!_accept_gen_argument(compiler, expression, 3, gradient, false) || !_accept_gen_argument(compiler, expression, 4, gradient, false))
                    {
                        return false;
                    }
                    break;
                }
                case intrinsic_family_t::gather:
                    if (first.dimension == texture_dimension_t::three_d)
                    {
                        _error(compiler, arguments[0]->location, "gather(...) reads a 2x2 footprint of a 2D texture, array or cube map, not of a 3D texture");
                        return false;
                    }
                    expression->texture_component = 0;
                    if (count == 4)
                    {
                        expression_t *component = arguments[3];
                        bool literal = component->kind == expression_kind_t::literal_int || component->kind == expression_kind_t::literal_uint;
                        if (!literal || component->int_value < 0 || component->int_value > 3)
                        {
                            _error(compiler, component->location, "argument 4 of gather(...) is the texel component and must be an integer literal from 0 to 3");
                            return false;
                        }
                        if (first.depth && component->int_value != 0)
                        {
                            _error(compiler, component->location, "gather(...) on a depth texture has only component 0");
                            return false;
                        }
                        expression->texture_component = (uint32_t)component->int_value;
                    }
                    expression->type = _type_vector(scalar_t::float32, 4); // four texels' worth of one component, depth or not
                    return true;
                default:
                    _fragment_only(compiler, expression->location, "sample(...) with implicit derivatives (use sample_level in vertex shaders)");
                    break;
                }
                expression->type = first.depth ? _type_scalar(scalar_t::float32) : _type_vector(scalar_t::float32, 4); // a depth texture has one channel
                return true;
            }
            case intrinsic_family_t::unary_uint:
                if (!_type_is_uint_gen(first))
                {
                    break;
                }
                if (string_equals(string(intrinsic.name), string("firstbithigh")))
                {
                    _use_helper(compiler, helper_t::firstbithigh, first.rows);
                }
                if (string_equals(string(intrinsic.name), string("firstbitlow")))
                {
                    _use_helper(compiler, helper_t::firstbitlow, first.rows);
                }
                expression->type = first;
                return true;
            case intrinsic_family_t::float_to_half:
                if (!_type_is_float_gen(first))
                {
                    break;
                }
                expression->type = _type_vector(scalar_t::uint32, first.rows);
                return true;
            case intrinsic_family_t::half_to_float:
                if (!_type_is_uint_gen(first))
                {
                    break;
                }
                expression->type = _type_vector(scalar_t::float32, first.rows);
                return true;
            case intrinsic_family_t::pack:
                if (!_type_equals(first, _type_vector(scalar_t::float32, intrinsic.rows)))
                {
                    break;
                }
                _use_helper(compiler, _pack_helper(intrinsic_index), 0);
                expression->type = _type_scalar(scalar_t::uint32);
                return true;
            case intrinsic_family_t::unpack:
                if (!_type_is_scalar(first, scalar_t::uint32))
                {
                    break;
                }
                _use_helper(compiler, _pack_helper(intrinsic_index), 0);
                expression->type = _type_vector(scalar_t::float32, intrinsic.rows);
                return true;
            case intrinsic_family_t::ldexp:
                if (!_type_is_float_gen(first))
                {
                    break;
                }
                if (!_accept_gen_argument(compiler, expression, 1, _type_vector(scalar_t::int32, first.rows), true))
                {
                    return false;
                }
                expression->type = first;
                return true;
            case intrinsic_family_t::frexp:
                if (!_type_is_float_gen(first))
                {
                    break;
                }
                if (!_check_out_argument(compiler, expression, 1, _type_vector(scalar_t::int32, first.rows), "the exponent"))
                {
                    return false;
                }
                _use_helper(compiler, helper_t::frexp, first.rows);
                expression->type = first;
                return true;
            case intrinsic_family_t::modf:
                if (!_type_is_float_gen(first))
                {
                    break;
                }
                if (!_check_out_argument(compiler, expression, 1, first, "the integer part"))
                {
                    return false;
                }
                expression->type = first;
                return true;
            case intrinsic_family_t::sincos:
                if (!_type_is_float_gen(first))
                {
                    break;
                }
                if (!_check_out_argument(compiler, expression, 1, first, "the sine") || !_check_out_argument(compiler, expression, 2, first, "the cosine"))
                {
                    return false;
                }
                expression->type.kind = type_kind_t::void_type;
                return true;
            case intrinsic_family_t::sample_compare:
            {
                if (first.kind != type_kind_t::texture2d)
                {
                    break;
                }
                if (!first.depth)
                {
                    _error(compiler, arguments[0]->location, "sample_compare(...) needs a depth_texture2d_t (a depth texture bound with a compare sampler)");
                    return false;
                }
                if (arguments[1]->type.kind != type_kind_t::sampler || !arguments[1]->type.depth)
                {
                    _error(compiler, arguments[1]->location, "sample_compare(...) needs a compare_sampler_t as its second argument (bound to a sampler with compare set)");
                    return false;
                }
                if (!_accept_gen_argument(compiler, expression, 2, _type_vector(scalar_t::float32, _texture_coordinate_rows(first.dimension)), false) || !_accept_gen_argument(compiler, expression, 3, _type_scalar(scalar_t::float32), false))
                {
                    return false;
                }
                expression->type = _type_scalar(scalar_t::float32); // outside fragment shaders it samples level 0
                return true;
            }
            case intrinsic_family_t::texture_size:
                if (first.kind != type_kind_t::texture2d)
                {
                    break;
                }
                expression->type = _type_vector(scalar_t::uint32, _texture_size_rows(first.dimension)); // layers / depth in z for arrays and 3D
                return true;
            case intrinsic_family_t::barrier:
            case intrinsic_family_t::atomic:
            case intrinsic_family_t::atomic_compare_exchange:
                break; // handled above
            }
            _error(compiler, arguments[0]->location, "%s(...) cannot take '%s' as its first argument", intrinsic.name, _type_name(compiler, first));
            return false;
        }

        // A function call's arguments against its parameters, once they are checked: the judge, apart from the descent.
        static bool _judge_function_call(compiler_t *compiler, expression_t *expression, function_t *function)
        {
            string_t name = expression->text;
            if (expression->arguments.length != function->parameters.length)
            {
                _error(compiler, expression->location, "'%.*s' takes %u argument%s, got %u", (int)name.length, name.data, function->parameters.length, function->parameters.length == 1 ? "" : "s", expression->arguments.length);
                return false;
            }
            for (uint32_t argument_index = 0; argument_index < expression->arguments.length; argument_index++)
            {
                parameter_t &parameter = function->parameters.data[argument_index];
                expression_t *argument = expression->arguments.data[argument_index];
                if (!_type_equals(argument->type, parameter.type))
                {
                    _error(compiler, argument->location, "argument %u of '%.*s' must be '%s', not '%s'", argument_index + 1, (int)name.length, name.data, _type_name(compiler, parameter.type), _type_name(compiler, argument->type));
                    return false;
                }
                if (parameter.qualifier != parameter_qualifier_t::in && !_is_lvalue(argument))
                {
                    _error(compiler, argument->location, "argument %u of '%.*s' is '%s' and needs an assignable variable", argument_index + 1, (int)name.length, name.data, parameter.qualifier == parameter_qualifier_t::out ? "out" : "inout");
                    return false;
                }
            }
            expression->call_kind = call_kind_t::function;
            expression->function = function;
            expression->type = function->return_type;
            if (compiler->current_function)
            {
                bool known = false;
                for (uint32_t callee_index = 0; callee_index < compiler->current_function->callees.length; callee_index++)
                {
                    known = known || compiler->current_function->callees.data[callee_index] == function;
                }
                if (!known)
                {
                    if (!list_push(&compiler->current_function->callees, function))
                    {
                        _compiler_not_held(compiler);
                        return false;
                    }
                }
            }
            return true;
        }

        static bool _check_call(compiler_t *compiler, expression_t *expression)
        {
            string_t name = expression->text;
            type_t constructed = {};
            if (_parse_type_name(name, &constructed))
            {
                if (constructed.kind == type_kind_t::void_type)
                {
                    _error(compiler, expression->location, "'void' has no constructor");
                    return false;
                }
                // The arguments first, here and not in the judge: a nested argument's walk then has
                // only this frame and _check_expression's beneath it a level.
                if (!_check_arguments(compiler, expression))
                {
                    return false;
                }
                return _check_constructor(compiler, expression, constructed);
            }
            int32_t intrinsic_index = _find_intrinsic(name);
            if (intrinsic_index >= 0)
            {
                _use_intrinsic(compiler, expression->text_location, name.length, (uint32_t)intrinsic_index);
                if (!_check_arguments(compiler, expression))
                {
                    return false;
                }
                return _check_intrinsic(compiler, expression, (uint32_t)intrinsic_index);
            }
            function_t *function = _find_function(compiler, name);
            if (!function)
            {
                if (_find_struct(compiler, name))
                {
                    _error(compiler, expression->location, "structs have no constructor; declare a variable and assign its members, or use '= {}'");
                }
                else
                {
                    _error(compiler, expression->location, "unknown function '%.*s'", (int)name.length, name.data);
                }
                return false;
            }
            if (function == compiler->entry)
            {
                _error(compiler, expression->location, "the entry point '%.*s' cannot be called", (int)name.length, name.data);
                return false;
            }
            _use(compiler, expression->text_location, name.length, symbol_kind_t::function, function);
            if (!_check_arguments(compiler, expression))
            {
                return false;
            }
            return _judge_function_call(compiler, expression, function);
        }

        static const char *_operator_text(token_kind_t kind)
        {
            switch (kind)
            {
            case token_kind_t::plus:
            case token_kind_t::plus_assign:
                return "+";
            case token_kind_t::minus:
            case token_kind_t::minus_assign:
                return "-";
            case token_kind_t::star:
            case token_kind_t::star_assign:
                return "*";
            case token_kind_t::slash:
            case token_kind_t::slash_assign:
                return "/";
            case token_kind_t::percent:
            case token_kind_t::percent_assign:
                return "%";
            case token_kind_t::bitwise_and:
            case token_kind_t::and_assign:
                return "&";
            case token_kind_t::bitwise_or:
            case token_kind_t::or_assign:
                return "|";
            case token_kind_t::bitwise_xor:
            case token_kind_t::xor_assign:
                return "^";
            case token_kind_t::shift_left:
            case token_kind_t::shift_left_assign:
                return "<<";
            case token_kind_t::shift_right:
            case token_kind_t::shift_right_assign:
                return ">>";
            case token_kind_t::equal:
                return "==";
            case token_kind_t::not_equal:
                return "!=";
            case token_kind_t::less:
                return "<";
            case token_kind_t::greater:
                return ">";
            case token_kind_t::less_equal:
                return "<=";
            case token_kind_t::greater_equal:
                return ">=";
            case token_kind_t::logical_and:
                return "&&";
            case token_kind_t::logical_or:
                return "||";
            case token_kind_t::logical_not:
                return "!";
            case token_kind_t::bitwise_not:
                return "~";
            case token_kind_t::assign:
                return "=";
            case token_kind_t::increment:
                return "++";
            case token_kind_t::decrement:
                return "--";
            default:
                return "?";
            }
        }

        // Result type of `left operator right`; false with a diagnostic when not allowed.
        static bool _binary_result(compiler_t *compiler, location_t location, token_kind_t operator_kind, type_t left, type_t right, type_t *result)
        {
            const char *text = _operator_text(operator_kind);
            switch (operator_kind)
            {
            case token_kind_t::plus:
            case token_kind_t::minus:
            case token_kind_t::star:
            case token_kind_t::slash:
            case token_kind_t::plus_assign:
            case token_kind_t::minus_assign:
            case token_kind_t::star_assign:
            case token_kind_t::slash_assign:
            {
                bool multiply = operator_kind == token_kind_t::star || operator_kind == token_kind_t::star_assign;
                bool divide = operator_kind == token_kind_t::slash || operator_kind == token_kind_t::slash_assign;
                if (_type_is_numeric(left) && _type_is_numeric(right) && left.scalar == right.scalar)
                {
                    if (_type_equals(left, right))
                    {
                        *result = left;
                        return true;
                    }
                    if (left.kind == type_kind_t::scalar)
                    {
                        *result = right;
                        return true;
                    }
                    if (right.kind == type_kind_t::scalar)
                    {
                        *result = left;
                        return true;
                    }
                }
                if (_type_is_matrix(left) && _type_is_matrix(right) && !divide)
                {
                    if (multiply)
                    {
                        if (left.columns == right.rows)
                        {
                            *result = _type_matrix(left.rows, right.columns);
                            return true;
                        }
                    }
                    else if (_type_equals(left, right))
                    {
                        *result = left;
                        return true;
                    }
                }
                if (multiply && _type_is_matrix(left) && _type_is_float_vector(right) && left.columns == right.rows)
                {
                    *result = _type_vector(scalar_t::float32, left.rows);
                    return true;
                }
                if (multiply && _type_is_float_vector(left) && _type_is_matrix(right) && left.rows == right.rows)
                {
                    *result = _type_vector(scalar_t::float32, right.columns);
                    return true;
                }
                if ((multiply || divide) && _type_is_matrix(left) && _type_is_scalar(right, scalar_t::float32))
                {
                    *result = left;
                    return true;
                }
                if (multiply && _type_is_scalar(left, scalar_t::float32) && _type_is_matrix(right))
                {
                    *result = right;
                    return true;
                }
                break;
            }
            case token_kind_t::percent:
            case token_kind_t::percent_assign:
            case token_kind_t::bitwise_and:
            case token_kind_t::bitwise_or:
            case token_kind_t::bitwise_xor:
            case token_kind_t::and_assign:
            case token_kind_t::or_assign:
            case token_kind_t::xor_assign:
            case token_kind_t::shift_left:
            case token_kind_t::shift_right:
            case token_kind_t::shift_left_assign:
            case token_kind_t::shift_right_assign:
                if (_type_is_integer_gen(left) && _type_is_integer_gen(right) && left.scalar == right.scalar && (_type_equals(left, right) || right.kind == type_kind_t::scalar))
                {
                    *result = left;
                    return true;
                }
                if (_type_is_float_gen(left) && (operator_kind == token_kind_t::percent || operator_kind == token_kind_t::percent_assign))
                {
                    _error(compiler, location, "'%%' is for integers; use fmod(a, b) for floats");
                    return false;
                }
                break;
            case token_kind_t::equal:
            case token_kind_t::not_equal:
                if (_type_is_scalar_or_vector(left) && _type_equals(left, right))
                {
                    *result = _type_vector(scalar_t::boolean, left.rows);
                    return true;
                }
                break;
            case token_kind_t::less:
            case token_kind_t::greater:
            case token_kind_t::less_equal:
            case token_kind_t::greater_equal:
                if (_type_is_numeric(left) && _type_equals(left, right))
                {
                    *result = _type_vector(scalar_t::boolean, left.rows);
                    return true;
                }
                break;
            case token_kind_t::logical_and:
            case token_kind_t::logical_or:
                if (_type_is_scalar(left, scalar_t::boolean) && _type_is_scalar(right, scalar_t::boolean))
                {
                    *result = left;
                    return true;
                }
                if (_type_is_bool_gen(left) && _type_is_bool_gen(right))
                {
                    _error(compiler, location, "'%s' works on bool scalars; use any(...) / all(...) on bool vectors", text);
                    return false;
                }
                break;
            default:
                break;
            }
            _error(compiler, location, "no operator '%s' for '%s' and '%s'", text, _type_name(compiler, left), _type_name(compiler, right));
            return false;
        }

        static bool _check_literal(expression_t *expression)
        {
            scalar_t scalar = expression->kind == expression_kind_t::literal_bool   ? scalar_t::boolean
                              : expression->kind == expression_kind_t::literal_int  ? scalar_t::int32
                              : expression->kind == expression_kind_t::literal_uint ? scalar_t::uint32
                                                                                    : scalar_t::float32;
            expression->type = _type_scalar(scalar);
            return true;
        }

        static bool _judge_binary(compiler_t *compiler, expression_t *expression)
        {
            return _binary_result(compiler, expression->location, expression->operator_kind, expression->first->type, expression->second->type, &expression->type);
        }

        static bool _check_identifier(compiler_t *compiler, expression_t *expression)
        {
            variable_t *variable = _lookup(compiler, expression->text);
            if (!variable)
            {
                if (_find_function(compiler, expression->text))
                {
                    _error(compiler, expression->location, "'%.*s' is a function; call it", (int)expression->text.length, expression->text.data);
                }
                else
                {
                    _error(compiler, expression->location, "unknown identifier '%.*s'", (int)expression->text.length, expression->text.data);
                }
                return false;
            }
            expression->variable = variable;
            expression->type = variable->type;
            _note_resource_use(compiler, variable);
            _use_variable(compiler, expression->text_location, expression->text.length, variable);
            return true;
        }

        static bool _judge_unary(compiler_t *compiler, expression_t *expression)
        {
            type_t operand = expression->first->type;
            switch (expression->operator_kind)
            {
            case token_kind_t::minus:
                if (_type_is_numeric(operand) || _type_is_matrix(operand))
                {
                    expression->type = operand;
                    return true;
                }
                break;
            case token_kind_t::logical_not:
                if (_type_is_bool_gen(operand))
                {
                    expression->type = operand;
                    return true;
                }
                break;
            case token_kind_t::bitwise_not:
                if (_type_is_integer_gen(operand))
                {
                    expression->type = operand;
                    return true;
                }
                break;
            default:
                break;
            }
            _error(compiler, expression->location, "no operator '%s' for '%s'", _operator_text(expression->operator_kind), _type_name(compiler, operand));
            return false;
        }

        static bool _judge_assign(compiler_t *compiler, expression_t *expression)
        {
            if (!_is_lvalue(expression->first))
            {
                _error(compiler, expression->first->location, "cannot assign to this expression (not a variable, or const / uniform / repeated swizzle / matrix column)");
                return false;
            }
            type_t left = expression->first->type;
            if (expression->operator_kind == token_kind_t::assign)
            {
                if (!_type_equals(left, expression->second->type))
                {
                    _error(compiler, expression->location, "cannot assign '%s' to '%s'", _type_name(compiler, expression->second->type), _type_name(compiler, left));
                    return false;
                }
                expression->type = left;
                return true;
            }
            type_t result = {};
            if (!_binary_result(compiler, expression->location, expression->operator_kind, left, expression->second->type, &result))
            {
                return false;
            }
            if (!_type_equals(result, left))
            {
                _error(compiler, expression->location, "'%s %s= %s' would change the type to '%s'", _type_name(compiler, left), _operator_text(expression->operator_kind), _type_name(compiler, expression->second->type), _type_name(compiler, result));
                return false;
            }
            expression->type = left;
            return true;
        }

        static bool _judge_ternary(compiler_t *compiler, expression_t *expression)
        {
            if (!_type_is_scalar(expression->first->type, scalar_t::boolean))
            {
                _error(compiler, expression->first->location, "the condition of '?:' must be a bool, not '%s'", _type_name(compiler, expression->first->type));
                return false;
            }
            if (!_type_equals(expression->second->type, expression->third->type) || _type_is_resource(expression->second->type))
            {
                _error(compiler, expression->location, "'?:' branches must have the same type ('%s' and '%s')", _type_name(compiler, expression->second->type), _type_name(compiler, expression->third->type));
                return false;
            }
            expression->type = expression->second->type;
            return true;
        }

        static bool _judge_increment(compiler_t *compiler, expression_t *expression)
        {
            if (!_is_lvalue(expression->first) || !_type_is_numeric(expression->first->type))
            {
                _error(compiler, expression->location, "'%s' needs an assignable int, uint or float variable", _operator_text(expression->operator_kind));
                return false;
            }
            expression->type = expression->first->type;
            return true;
        }

        static bool _check_expression(compiler_t *compiler, expression_t *expression)
        {
            switch (expression->kind)
            {
            case expression_kind_t::literal_bool:
            case expression_kind_t::literal_int:
            case expression_kind_t::literal_uint:
            case expression_kind_t::literal_float:
                return _check_literal(expression);
            case expression_kind_t::identifier:
                return _check_identifier(compiler, expression);
            case expression_kind_t::member:
                return _check_member(compiler, expression);
            case expression_kind_t::index:
                return _check_index(compiler, expression);
            case expression_kind_t::call:
                return _check_call(compiler, expression);
            case expression_kind_t::unary:
                return _check_expression(compiler, expression->first) && _judge_unary(compiler, expression);
            case expression_kind_t::binary:
                return _check_expression(compiler, expression->first) && _check_expression(compiler, expression->second) && _judge_binary(compiler, expression);
            case expression_kind_t::assign:
                return _check_expression(compiler, expression->first) && _check_expression(compiler, expression->second) && _judge_assign(compiler, expression);
            case expression_kind_t::ternary:
                return _check_expression(compiler, expression->first) && _check_expression(compiler, expression->second) && _check_expression(compiler, expression->third) &&
                       _judge_ternary(compiler, expression);
            case expression_kind_t::increment:
                return _check_expression(compiler, expression->first) && _judge_increment(compiler, expression);
            case expression_kind_t::initializer_list:
                _error(compiler, expression->location, "an initializer list is only valid as a declaration initializer");
                return false;
            default:
                _error(compiler, expression->location, "internal error: unknown expression kind");
                return false;
            }
        }

        // "{ ... }" against a declared type: arrays by element, structs by member.
        static bool _check_initializer(compiler_t *compiler, expression_t *expression, type_t type)
        {
            if (expression->kind != expression_kind_t::initializer_list)
            {
                if (!_check_expression(compiler, expression))
                {
                    return false;
                }
                if (!_type_equals(expression->type, type))
                {
                    _error(compiler, expression->location, "cannot initialise '%s' with '%s'", _type_name(compiler, type), _type_name(compiler, expression->type));
                    return false;
                }
                return true;
            }
            expression->type = type;
            if (expression->arguments.length == 0)
            {
                return true; // "= {}" zero-initialises anything
            }
            if (type.array_count)
            {
                if (expression->arguments.length != type.array_count)
                {
                    _error(compiler, expression->location, "'%s' needs %u initialisers, got %u", _type_name(compiler, type), type.array_count, expression->arguments.length);
                    return false;
                }
                type_t element = _type_element(type);
                for (uint32_t element_index = 0; element_index < expression->arguments.length; element_index++)
                {
                    if (!_check_initializer(compiler, expression->arguments.data[element_index], element))
                    {
                        return false;
                    }
                }
                return true;
            }
            if (type.kind == type_kind_t::structure)
            {
                struct_declaration_t *structure = type.structure;
                if (expression->arguments.length != structure->members.length)
                {
                    _error(compiler, expression->location, "'%.*s' has %u members, got %u initialisers", (int)structure->name.length, structure->name.data, structure->members.length, expression->arguments.length);
                    return false;
                }
                for (uint32_t member_index = 0; member_index < expression->arguments.length; member_index++)
                {
                    if (!_check_initializer(compiler, expression->arguments.data[member_index], structure->members.data[member_index].type))
                    {
                        return false;
                    }
                }
                return true;
            }
            _error(compiler, expression->location, "'%s' cannot be initialised with a list; use a constructor", _type_name(compiler, type));
            return false;
        }

        static bool _is_constant_expression(expression_t *expression)
        {
            switch (expression->kind)
            {
            case expression_kind_t::literal_bool:
            case expression_kind_t::literal_int:
            case expression_kind_t::literal_uint:
            case expression_kind_t::literal_float:
                return true;
            case expression_kind_t::identifier:
                return expression->variable && expression->variable->kind == variable_kind_t::constant;
            case expression_kind_t::unary:
                return _is_constant_expression(expression->first);
            case expression_kind_t::binary:
                return _is_constant_expression(expression->first) && _is_constant_expression(expression->second);
            case expression_kind_t::ternary:
                return _is_constant_expression(expression->first) && _is_constant_expression(expression->second) && _is_constant_expression(expression->third);
            case expression_kind_t::swizzle:
            case expression_kind_t::member:
                return _is_constant_expression(expression->first);
            case expression_kind_t::index:
                return _is_constant_expression(expression->first) && _is_constant_expression(expression->second);
            case expression_kind_t::call:
                if (expression->call_kind != call_kind_t::constructor)
                {
                    return false;
                }
                // fall through
            case expression_kind_t::initializer_list:
                for (uint32_t argument_index = 0; argument_index < expression->arguments.length; argument_index++)
                {
                    if (!_is_constant_expression(expression->arguments.data[argument_index]))
                    {
                        return false;
                    }
                }
                return true;
            default:
                return false;
            }
        }

        // ---- statements ------------------------------------------------------------

        static bool _check_statement(compiler_t *compiler, statement_t *statement);

        static bool _check_block(compiler_t *compiler, statement_t *block)
        {
            _scope_push(compiler);
            bool ok = true;
            for (uint32_t statement_index = 0; statement_index < block->statements.length; statement_index++)
            {
                if (!_check_statement(compiler, block->statements.data[statement_index]))
                {
                    ok = false;
                }
            }
            _scope_pop(compiler);
            return ok;
        }

        static bool _check_condition(compiler_t *compiler, expression_t *condition, const char *what)
        {
            if (!_check_expression(compiler, condition))
            {
                return false;
            }
            if (!_type_is_scalar(condition->type, scalar_t::boolean))
            {
                _error(compiler, condition->location, "the %s condition must be a bool, not '%s'", what, _type_name(compiler, condition->type));
                return false;
            }
            return true;
        }

        static bool _check_declaration(compiler_t *compiler, statement_t *statement)
        {
            if (!_check_name(compiler, statement->name, statement->location, "variable"))
            {
                return false;
            }
            // shadowing within the same function is a mistake often enough to reject
            for (uint32_t variable_index = compiler->scope_variables.length; variable_index > 0; variable_index--)
            {
                variable_t *existing = compiler->scope_variables.data[variable_index - 1];
                if (string_equals(existing->name, statement->name))
                {
                    _error(compiler, statement->location, "'%.*s' is already declared in this function (line %u)", (int)statement->name.length, statement->name.data, existing->location.line);
                    return false;
                }
            }
            if (statement->declared_type.kind == type_kind_t::void_type)
            {
                _error(compiler, statement->location, "a variable cannot be void");
                return false;
            }
            bool ok = true;
            if (statement->expression)
            {
                ok = _check_initializer(compiler, statement->expression, statement->declared_type);
            }
            variable_t *variable = _new<variable_t>(compiler);
            if (!variable)
            {
                return false; // refused, said by _arena_zeroed
            }
            variable->name = statement->name;
            variable->type = statement->declared_type;
            variable->kind = variable_kind_t::local;
            variable->is_constant = statement->is_constant;
            variable->location = statement->location;
            variable->name_location = statement->name_location;
            variable->function = compiler->current_function;
            statement->variable = variable;
            if (!list_push(&compiler->scope_variables, variable))
            {
                _compiler_not_held(compiler);
                return false;
            }
            _keep_variable(compiler, variable); // a scope pops; the symbol table still has to know it existed
            return ok;
        }

        static bool _check_statement(compiler_t *compiler, statement_t *statement)
        {
            switch (statement->kind)
            {
            case statement_kind_t::block:
                return _check_block(compiler, statement);
            case statement_kind_t::declaration:
                return _check_declaration(compiler, statement);
            case statement_kind_t::expression:
            {
                if (!_check_expression(compiler, statement->expression))
                {
                    return false;
                }
                expression_kind_t kind = statement->expression->kind;
                bool void_intrinsic = kind == expression_kind_t::call && statement->expression->call_kind == call_kind_t::intrinsic && statement->expression->type.kind == type_kind_t::void_type;
                if (kind != expression_kind_t::assign && kind != expression_kind_t::increment && !(kind == expression_kind_t::call && statement->expression->call_kind == call_kind_t::function) && !void_intrinsic)
                {
                    _error(compiler, statement->location, "expression has no effect");
                    return false;
                }
                return true;
            }
            case statement_kind_t::if_statement:
            {
                bool ok = _check_condition(compiler, statement->condition, "if");
                _scope_push(compiler);
                ok = _check_statement(compiler, statement->body) && ok;
                _scope_pop(compiler);
                if (statement->else_body)
                {
                    _scope_push(compiler);
                    ok = _check_statement(compiler, statement->else_body) && ok;
                    _scope_pop(compiler);
                }
                return ok;
            }
            case statement_kind_t::for_statement:
            {
                _scope_push(compiler);
                bool ok = true;
                if (statement->initializer)
                {
                    ok = _check_statement(compiler, statement->initializer) && ok;
                }
                if (statement->condition)
                {
                    ok = _check_condition(compiler, statement->condition, "for") && ok;
                }
                if (statement->step)
                {
                    ok = _check_expression(compiler, statement->step) && ok;
                    if (ok && statement->step->kind != expression_kind_t::assign && statement->step->kind != expression_kind_t::increment && statement->step->kind != expression_kind_t::call)
                    {
                        _error(compiler, statement->step->location, "the for step has no effect");
                        ok = false;
                    }
                }
                compiler->loop_depth++;
                ok = _check_statement(compiler, statement->body) && ok;
                compiler->loop_depth--;
                _scope_pop(compiler);
                return ok;
            }
            case statement_kind_t::while_statement:
            case statement_kind_t::do_statement:
            {
                bool ok = _check_condition(compiler, statement->condition, statement->kind == statement_kind_t::while_statement ? "while" : "do-while");
                compiler->loop_depth++;
                _scope_push(compiler);
                ok = _check_statement(compiler, statement->body) && ok;
                _scope_pop(compiler);
                compiler->loop_depth--;
                return ok;
            }
            case statement_kind_t::return_statement:
            {
                type_t expected = compiler->current_function->return_type;
                if (!statement->expression)
                {
                    if (expected.kind != type_kind_t::void_type)
                    {
                        _error(compiler, statement->location, "'%.*s' must return a '%s'", (int)compiler->current_function->name.length, compiler->current_function->name.data, _type_name(compiler, expected));
                        return false;
                    }
                    return true;
                }
                if (!_check_expression(compiler, statement->expression))
                {
                    return false;
                }
                if (expected.kind == type_kind_t::void_type)
                {
                    _error(compiler, statement->location, "'%.*s' is void and cannot return a value", (int)compiler->current_function->name.length, compiler->current_function->name.data);
                    return false;
                }
                if (!_type_equals(statement->expression->type, expected))
                {
                    _error(compiler, statement->expression->location, "'%.*s' returns '%s', not '%s'", (int)compiler->current_function->name.length, compiler->current_function->name.data, _type_name(compiler, expected), _type_name(compiler, statement->expression->type));
                    return false;
                }
                return true;
            }
            case statement_kind_t::break_statement:
            case statement_kind_t::continue_statement:
                if (compiler->loop_depth == 0)
                {
                    _error(compiler, statement->location, "'%s' outside of a loop", statement->kind == statement_kind_t::break_statement ? "break" : "continue");
                    return false;
                }
                return true;
            case statement_kind_t::discard_statement:
                _fragment_only(compiler, statement->location, "discard");
                return true;
            default:
                _error(compiler, statement->location, "internal error: unknown statement kind");
                return false;
            }
        }

        static bool _statement_returns(statement_t *statement)
        {
            switch (statement->kind)
            {
            case statement_kind_t::return_statement:
                return true;
            case statement_kind_t::block:
                for (uint32_t statement_index = 0; statement_index < statement->statements.length; statement_index++)
                {
                    if (_statement_returns(statement->statements.data[statement_index]))
                    {
                        return true;
                    }
                }
                return false;
            case statement_kind_t::if_statement:
                return statement->else_body && _statement_returns(statement->body) && _statement_returns(statement->else_body);
            case statement_kind_t::do_statement:
                return _statement_returns(statement->body);
            default:
                return false;
            }
        }

        // ---- declarations ----------------------------------------------------------

        static bool _check_struct(compiler_t *compiler, struct_declaration_t *structure)
        {
            if (!_check_name(compiler, structure->name, structure->location, "struct") || !_check_global_unique(compiler, structure->name, structure->location, structure))
            {
                return false;
            }
            if (structure->members.length == 0)
            {
                _error(compiler, structure->location, "struct '%.*s' has no members", (int)structure->name.length, structure->name.data);
                return false;
            }
            bool ok = true;
            for (uint32_t member_index = 0; member_index < structure->members.length; member_index++)
            {
                member_t &member = structure->members.data[member_index];
                if (!_check_name(compiler, member.name, member.location, "member"))
                {
                    ok = false;
                }
                if (member.type.kind == type_kind_t::void_type)
                {
                    _error(compiler, member.location, "a member cannot be void");
                    ok = false;
                }
                switch (member.annotation)
                {
                case annotation_t::none:
                    break;
                case annotation_t::location:
                    if (!_type_is_numeric(member.type))
                    {
                        _error(compiler, member.location, "@location members must be float / int / uint scalars or vectors");
                        ok = false;
                    }
                    break;
                case annotation_t::position:
                    if (!_type_equals(member.type, _type_vector(scalar_t::float32, 4)))
                    {
                        _error(compiler, member.location, "@position must be a float4");
                        ok = false;
                    }
                    break;
                case annotation_t::target:
                    if (!_type_is_numeric(member.type))
                    {
                        _error(compiler, member.location, "@target members must be float / int / uint scalars or vectors");
                        ok = false;
                    }
                    else if (member.annotation_index >= graphics::MAXIMUM_COLOR_TARGETS)
                    {
                        _error(compiler, member.location, "@target(%u) exceeds MAXIMUM_COLOR_TARGETS (%u)", member.annotation_index, graphics::MAXIMUM_COLOR_TARGETS);
                        ok = false;
                    }
                    break;
                case annotation_t::vertex_id:
                case annotation_t::instance_id:
                case annotation_t::record_index:
                    if (!_type_is_scalar(member.type, scalar_t::uint32))
                    {
                        _error(compiler, member.location, "@vertex_id / @instance_id / @record_index must be a uint");
                        ok = false;
                    }
                    break;
                case annotation_t::front_facing:
                    if (!_type_is_scalar(member.type, scalar_t::boolean))
                    {
                        _error(compiler, member.location, "@front_facing must be a bool");
                        ok = false;
                    }
                    break;
                case annotation_t::global_id:
                case annotation_t::local_id:
                case annotation_t::group_id:
                    if (!_type_equals(member.type, _type_vector(scalar_t::uint32, 3)))
                    {
                        _error(compiler, member.location, "@global_id / @local_id / @group_id must be a uint3");
                        ok = false;
                    }
                    break;
                case annotation_t::local_index:
                    if (!_type_is_scalar(member.type, scalar_t::uint32))
                    {
                        _error(compiler, member.location, "@local_index must be a uint");
                        ok = false;
                    }
                    break;
                default:
                    _error(compiler, member.location, "this annotation is not valid on a struct member");
                    ok = false;
                    break;
                }
            }
            return ok;
        }

        static bool _check_uniform_block(compiler_t *compiler, uniform_declaration_t *block)
        {
            bool ok = _check_name(compiler, block->name, block->location, "uniform block") && _check_global_unique(compiler, block->name, block->location, block);
            if (block->slot >= graphics::MAXIMUM_UNIFORM_SLOTS)
            {
                _error(compiler, block->location, "@uniform(%u) exceeds MAXIMUM_UNIFORM_SLOTS (%u)", block->slot, graphics::MAXIMUM_UNIFORM_SLOTS);
                ok = false;
            }
            for (uint32_t other_index = 0; other_index < block->index; other_index++)
            {
                if (compiler->module.uniform_blocks.data[other_index]->slot == block->slot)
                {
                    _error(compiler, block->location, "@uniform(%u) is already used by '%.*s'", block->slot, (int)compiler->module.uniform_blocks.data[other_index]->name.length, compiler->module.uniform_blocks.data[other_index]->name.data);
                    ok = false;
                }
            }
            struct_declaration_t *structure = block->structure;
            if (structure->members.length == 0)
            {
                _error(compiler, block->location, "uniform block '%.*s' has no members", (int)block->name.length, block->name.data);
                return false;
            }
            for (uint32_t member_index = 0; member_index < structure->members.length; member_index++)
            {
                member_t &member = structure->members.data[member_index];
                if (!_check_name(compiler, member.name, member.location, "uniform member") || !_check_global_unique(compiler, member.name, member.location, nullptr))
                {
                    ok = false;
                    continue;
                }
                if (member.annotation != annotation_t::none)
                {
                    _error(compiler, member.location, "uniform members take no annotations");
                    ok = false;
                }
                variable_t *variable = _new<variable_t>(compiler);
                if (!variable)
                {
                    return false;
                }
                variable->name = member.name;
                variable->type = member.type;
                variable->kind = variable_kind_t::uniform_member;
                variable->is_constant = true;
                variable->block = block;
                variable->member_index = member_index;
                variable->location = member.location;
                if (!list_push(&compiler->globals, variable))
                {
                    _compiler_not_held(compiler);
                    return false;
                }
            }
            if (ok && !_layout_uniform_struct(compiler, structure, block->location))
            {
                ok = false;
            }
            return ok;
        }

        static bool _check_resource(compiler_t *compiler, resource_declaration_t *resource)
        {
            bool ok = _check_name(compiler, resource->name, resource->location, "resource") && _check_global_unique(compiler, resource->name, resource->location, resource);
            bool storage = resource->kind == resource_kind_t::storage_buffer || resource->kind == resource_kind_t::storage_texture;
            uint32_t maximum = resource->kind == resource_kind_t::storage_buffer ? graphics::MAXIMUM_STORAGE_BUFFERS : resource->kind == resource_kind_t::storage_texture ? graphics::MAXIMUM_STORAGE_TEXTURES
                                                                                                                                                                          : graphics::MAXIMUM_SAMPLERS;
            if (resource->slot >= maximum)
            {
                _error(compiler, resource->location, "slot %u exceeds the maximum for this resource kind (%u)", resource->slot, maximum);
                ok = false;
            }
            for (uint32_t other_index = 0; other_index < resource->index; other_index++)
            {
                resource_declaration_t *other = compiler->module.resources.data[other_index];
                if (other->kind == resource->kind && other->slot == resource->slot && (!storage || other->type.readwrite == resource->type.readwrite))
                {
                    _error(compiler, resource->location, "slot %u is already used by '%.*s'", resource->slot, (int)other->name.length, other->name.data);
                    ok = false;
                }
            }
            if (resource->kind == resource_kind_t::storage_buffer)
            {
                uint32_t element_size = 0;
                if (!_storage_element_layout(compiler, _storage_element_type(resource->type), resource->location, &element_size))
                {
                    ok = false;
                }
            }
            variable_t *variable = _new<variable_t>(compiler);
            if (!variable)
            {
                return false;
            }
            variable->name = resource->name;
            variable->type = resource->type;
            variable->kind = variable_kind_t::resource;
            variable->is_constant = true;
            variable->resource = resource;
            variable->location = resource->location;
            if (!list_push(&compiler->globals, variable))
            {
                _compiler_not_held(compiler);
                return false;
            }
            return ok;
        }

        static bool _check_shared(compiler_t *compiler, shared_declaration_t *shared)
        {
            bool ok = _check_name(compiler, shared->name, shared->location, "shared variable") && _check_global_unique(compiler, shared->name, shared->location, shared);
            if (shared->type.kind == type_kind_t::void_type)
            {
                _error(compiler, shared->location, "shared memory cannot be void");
                ok = false;
            }
            variable_t *variable = _new<variable_t>(compiler);
            if (!variable)
            {
                return false;
            }
            variable->name = shared->name;
            variable->type = shared->type;
            variable->kind = variable_kind_t::shared;
            variable->shared = shared;
            variable->location = shared->location;
            if (!list_push(&compiler->globals, variable))
            {
                _compiler_not_held(compiler);
                return false;
            }
            return ok;
        }

        static bool _check_global_constant(compiler_t *compiler, variable_t *variable)
        {
            if (!_check_name(compiler, variable->name, variable->location, "constant") || !_check_global_unique(compiler, variable->name, variable->location, variable))
            {
                return false;
            }
            if (variable->type.kind == type_kind_t::structure)
            {
                _error(compiler, variable->location, "global constants must be scalars, vectors, matrices or arrays of those");
                return false;
            }
            bool ok = _check_initializer(compiler, variable->initializer, variable->type);
            if (ok && !_is_constant_expression(variable->initializer))
            {
                _error(compiler, variable->initializer->location, "a global constant needs a constant initializer (literals, constructors, operators, other constants)");
                ok = false;
            }
            if (!list_push(&compiler->globals, variable))
            {
                _compiler_not_held(compiler);
                return false;
            }
            return ok;
        }

        static bool _check_function_signature(compiler_t *compiler, function_t *function)
        {
            bool ok = _check_name(compiler, function->name, function->location, "function") && _check_global_unique(compiler, function->name, function->location, function);
            for (uint32_t other_index = 0; other_index < function->index; other_index++)
            {
                if (string_equals(compiler->module.functions.data[other_index]->name, function->name))
                {
                    _error(compiler, function->location, "function '%.*s' is already defined (no overloading)", (int)function->name.length, function->name.data);
                    ok = false;
                }
            }
            for (uint32_t parameter_index = 0; parameter_index < function->parameters.length; parameter_index++)
            {
                parameter_t &parameter = function->parameters.data[parameter_index];
                if (!_check_name(compiler, parameter.name, parameter.location, "parameter"))
                {
                    ok = false;
                }
                for (uint32_t other_index = 0; other_index < parameter_index; other_index++)
                {
                    if (string_equals(function->parameters.data[other_index].name, parameter.name))
                    {
                        _error(compiler, parameter.location, "duplicate parameter '%.*s'", (int)parameter.name.length, parameter.name.data);
                        ok = false;
                    }
                }
                if (_type_is_resource(parameter.type) && parameter.qualifier != parameter_qualifier_t::in)
                {
                    _error(compiler, parameter.location, "resources cannot be out / inout parameters");
                    ok = false;
                }
            }
            if (function->annotation != annotation_t::none && function->annotation != annotation_t::target && function->annotation != annotation_t::compute)
            {
                _error(compiler, function->location, "only '@target(n)' and '@compute(x, y, z)' are valid on a function");
                ok = false;
            }
            list_init(&function->callees, compiler->allocator, 4);
            list_init(&function->used_blocks, compiler->allocator, 4);
            list_init(&function->used_resources, compiler->allocator, 4);
            list_init(&function->used_shared, compiler->allocator, 4);
            return ok;
        }

        static bool _check_function_body(compiler_t *compiler, function_t *function)
        {
            compiler->current_function = function;
            compiler->loop_depth = 0;
            _scope_push(compiler);
            for (uint32_t parameter_index = 0; parameter_index < function->parameters.length; parameter_index++)
            {
                parameter_t &parameter = function->parameters.data[parameter_index];
                variable_t *variable = _new<variable_t>(compiler);
                if (!variable)
                {
                    return false;
                }
                variable->name = parameter.name;
                variable->type = parameter.type;
                variable->kind = variable_kind_t::parameter;
                variable->qualifier = parameter.qualifier;
                variable->location = parameter.location;
                variable->name_location = parameter.name_location;
                variable->function = function;
                parameter.variable = variable;
                if (!list_push(&compiler->scope_variables, variable))
                {
                    _compiler_not_held(compiler);
                    return false;
                }
            }
            bool ok = _check_block(compiler, function->body);
            _scope_pop(compiler);
            if (ok && function->return_type.kind != type_kind_t::void_type && !_statement_returns(function->body))
            {
                _error(compiler, function->location, "'%.*s' does not return a value on every path", (int)function->name.length, function->name.data);
                ok = false;
            }
            compiler->current_function = nullptr;
            function->checked = true;
            return ok;
        }

        // ---- entry point -----------------------------------------------------------

        static bool _check_entry(compiler_t *compiler, function_t *function)
        {
            bool ok = true;
            bool vertex = compiler->stage == stage_t::vertex;
            const char *stage_name = vertex ? "vertex" : compiler->stage == stage_t::fragment ? "fragment"
                                                                                              : "compute";
            if (function->parameters.length > 1)
            {
                _error(compiler, function->location, "a %s entry point takes at most one struct parameter", stage_name);
                return false;
            }
            struct_declaration_t *input = nullptr;
            if (function->parameters.length == 1)
            {
                parameter_t &parameter = function->parameters.data[0];
                if (parameter.type.kind != type_kind_t::structure || parameter.type.array_count || parameter.qualifier != parameter_qualifier_t::in)
                {
                    _error(compiler, parameter.location, "the %s entry point parameter must be a struct passed by value", stage_name);
                    return false;
                }
                input = parameter.type.structure;
            }
            if (compiler->stage == stage_t::compute)
            {
                if (function->annotation != annotation_t::compute)
                {
                    _error(compiler, function->location, "a compute entry point needs '@compute(x, y, z)' (the threadgroup size) after the parameter list");
                    return false;
                }
                uint32_t threads = function->threadgroup_size[0] * function->threadgroup_size[1] * function->threadgroup_size[2];
                if (function->threadgroup_size[0] == 0 || function->threadgroup_size[1] == 0 || function->threadgroup_size[2] == 0 || threads > 1024)
                {
                    _error(compiler, function->location, "@compute(%u, %u, %u): every dimension must be at least 1 and the product at most 1024", function->threadgroup_size[0], function->threadgroup_size[1], function->threadgroup_size[2]);
                    ok = false;
                }
                if (function->return_type.kind != type_kind_t::void_type)
                {
                    _error(compiler, function->location, "a compute entry point returns void");
                    ok = false;
                }
                if (input)
                {
                    for (uint32_t member_index = 0; member_index < input->members.length; member_index++)
                    {
                        member_t &member = input->members.data[member_index];
                        if (member.annotation != annotation_t::global_id && member.annotation != annotation_t::local_id && member.annotation != annotation_t::group_id && member.annotation != annotation_t::local_index)
                        {
                            _error(compiler, member.location, "compute input members are @global_id, @local_id, @group_id or @local_index");
                            ok = false;
                        }
                    }
                }
                return ok;
            }
            if (function->annotation == annotation_t::compute)
            {
                _error(compiler, function->location, "'@compute' marks a compute entry point; this is compiled as a %s shader", stage_name);
                return false;
            }
            if (vertex)
            {
                if (function->annotation != annotation_t::none)
                {
                    _error(compiler, function->location, "a vertex entry point takes no annotation");
                    ok = false;
                }
                if (input)
                {
                    uint32_t locations = 0;
                    const member_t *record_index = nullptr;
                    for (uint32_t member_index = 0; member_index < input->members.length; member_index++)
                    {
                        member_t &member = input->members.data[member_index];
                        if (member.annotation == annotation_t::location)
                        {
                            if (member.annotation_index >= graphics::MAXIMUM_VERTEX_ATTRIBUTES)
                            {
                                _error(compiler, member.location, "@location(%u) exceeds MAXIMUM_VERTEX_ATTRIBUTES (%u)", member.annotation_index, graphics::MAXIMUM_VERTEX_ATTRIBUTES);
                                ok = false;
                            }
                            else if (locations & (1u << member.annotation_index))
                            {
                                _error(compiler, member.location, "@location(%u) is used twice", member.annotation_index);
                                ok = false;
                            }
                            locations |= 1u << member.annotation_index;
                        }
                        else if (member.annotation == annotation_t::record_index)
                        {
                            if (record_index)
                            {
                                _error(compiler, member.location, "@record_index is used twice; a draw has one record");
                                ok = false;
                            }
                            record_index = &member;
                        }
                        else if (member.annotation != annotation_t::vertex_id && member.annotation != annotation_t::instance_id)
                        {
                            _error(compiler, member.location, "vertex input members need @location(n), @vertex_id, @instance_id or @record_index");
                            ok = false;
                        }
                    }
                    if (record_index && (locations & (1u << graphics::RECORD_INDEX_LOCATION)))
                    {
                        _error(compiler, record_index->location, "@location(%u) is reserved for @record_index", graphics::RECORD_INDEX_LOCATION);
                        ok = false;
                    }
                }
                type_t output = function->return_type;
                if (output.kind != type_kind_t::structure || output.array_count)
                {
                    _error(compiler, function->location, "a vertex entry point must return a struct with a '@position' float4 member");
                    return false;
                }
                uint32_t positions = 0;
                for (uint32_t member_index = 0; member_index < output.structure->members.length; member_index++)
                {
                    member_t &member = output.structure->members.data[member_index];
                    if (member.annotation == annotation_t::position)
                    {
                        positions++;
                    }
                    else if (member.annotation != annotation_t::none)
                    {
                        _error(compiler, member.location, "vertex output members are '@position' or plain varyings");
                        ok = false;
                    }
                    else if (!_type_is_numeric(member.type))
                    {
                        _error(compiler, member.location, "varyings must be float / int / uint scalars or vectors");
                        ok = false;
                    }
                }
                if (positions != 1)
                {
                    _error(compiler, output.structure->location, "the vertex output struct needs exactly one '@position' member");
                    ok = false;
                }
                return ok;
            }

            // fragment
            if (input)
            {
                for (uint32_t member_index = 0; member_index < input->members.length; member_index++)
                {
                    member_t &member = input->members.data[member_index];
                    if (member.annotation == annotation_t::none)
                    {
                        if (!_type_is_numeric(member.type))
                        {
                            _error(compiler, member.location, "varyings must be float / int / uint scalars or vectors");
                            ok = false;
                        }
                    }
                    else if (member.annotation != annotation_t::position && member.annotation != annotation_t::front_facing)
                    {
                        _error(compiler, member.location, "fragment input members are varyings, '@position' or '@front_facing'");
                        ok = false;
                    }
                }
            }
            type_t output = function->return_type;
            if (output.kind == type_kind_t::void_type)
            {
                if (function->annotation != annotation_t::none)
                {
                    _error(compiler, function->location, "a void fragment entry point takes no '@target'");
                    ok = false;
                }
                return ok;
            }
            if (output.kind == type_kind_t::structure && !output.array_count)
            {
                if (function->annotation != annotation_t::none)
                {
                    _error(compiler, function->location, "'@target' goes on the struct members when returning a struct");
                    ok = false;
                }
                uint32_t targets = 0;
                for (uint32_t member_index = 0; member_index < output.structure->members.length; member_index++)
                {
                    member_t &member = output.structure->members.data[member_index];
                    if (member.annotation != annotation_t::target)
                    {
                        _error(compiler, member.location, "every fragment output member needs '@target(n)'");
                        ok = false;
                        continue;
                    }
                    if (targets & (1u << member.annotation_index))
                    {
                        _error(compiler, member.location, "@target(%u) is used twice", member.annotation_index);
                        ok = false;
                    }
                    targets |= 1u << member.annotation_index;
                }
                return ok;
            }
            if (_type_is_numeric(output))
            {
                if (function->annotation != annotation_t::target)
                {
                    _error(compiler, function->location, "a fragment entry point returning a value needs '@target(n)' after the parameter list");
                    ok = false;
                }
                else if (function->annotation_index >= graphics::MAXIMUM_COLOR_TARGETS)
                {
                    _error(compiler, function->location, "@target(%u) exceeds MAXIMUM_COLOR_TARGETS (%u)", function->annotation_index, graphics::MAXIMUM_COLOR_TARGETS);
                    ok = false;
                }
                return ok;
            }
            _error(compiler, function->location, "a fragment entry point returns void, a float / vector with '@target(n)', or a struct of '@target' members");
            return false;
        }

        // ---- reachability and resource closure -------------------------------------

        // **A worklist, not a recursion**: the depth is the call graph's, and a call
        // may go forward, so a file of N functions each calling the next is N deep - past any
        // thread's stack well before it is past a file's size.
        static void _mark_reachable(compiler_t *compiler, function_t *entry)
        {
            list_t<function_t *> pending = {};
            list_init(&pending, compiler->allocator, 16);
            if (!list_push(&pending, entry))
            {
                _compiler_not_held(compiler); // said; the entry check stops after this
                return;
            }
            while (pending.length > 0 && !compiler->not_held)
            {
                function_t *function = pending.data[pending.length - 1];
                pending.length--;
                if (function->reachable)
                {
                    continue;
                }
                function->reachable = true;
                for (uint32_t callee_index = 0; callee_index < function->callees.length; callee_index++)
                {
                    if (!list_push(&pending, function->callees.data[callee_index]))
                    {
                        _compiler_not_held(compiler); // a callee unreached would be a function left out: said, and the check stops
                        return;
                    }
                }
            }
        }

        static bool _insert_block_sorted(list_t<uniform_declaration_t *> *list, uniform_declaration_t *block)
        {
            uint32_t insert_index = 0;
            for (; insert_index < list->length; insert_index++)
            {
                if (list->data[insert_index] == block)
                {
                    return true;
                }
                if (list->data[insert_index]->index > block->index)
                {
                    break;
                }
            }
            if (!list_push(list, block))
            {
                return false; // refused, the list as it was: nothing is moved or written past its length
            }
            for (uint32_t move_index = list->length - 1; move_index > insert_index; move_index--)
            {
                list->data[move_index] = list->data[move_index - 1];
            }
            list->data[insert_index] = block;
            return true;
        }

        static bool _insert_resource_sorted(list_t<resource_declaration_t *> *list, resource_declaration_t *resource)
        {
            uint32_t insert_index = 0;
            for (; insert_index < list->length; insert_index++)
            {
                if (list->data[insert_index] == resource)
                {
                    return true;
                }
                if (list->data[insert_index]->index > resource->index)
                {
                    break;
                }
            }
            if (!list_push(list, resource))
            {
                return false; // refused, the list as it was: nothing is moved or written past its length
            }
            for (uint32_t move_index = list->length - 1; move_index > insert_index; move_index--)
            {
                list->data[move_index] = list->data[move_index - 1];
            }
            list->data[insert_index] = resource;
            return true;
        }

        static bool _insert_shared_sorted(list_t<shared_declaration_t *> *list, shared_declaration_t *shared)
        {
            uint32_t insert_index = 0;
            for (; insert_index < list->length; insert_index++)
            {
                if (list->data[insert_index] == shared)
                {
                    return true;
                }
                if (list->data[insert_index]->index > shared->index)
                {
                    break;
                }
            }
            if (!list_push(list, shared))
            {
                return false; // refused, the list as it was: nothing is moved or written past its length
            }
            for (uint32_t move_index = list->length - 1; move_index > insert_index; move_index--)
            {
                list->data[move_index] = list->data[move_index - 1];
            }
            list->data[insert_index] = shared;
            return true;
        }

        // One function's closure under way: what it uses so far, and the callee it is at.
        struct _closure_t
        {
            function_t *function;
            uint32_t next_callee;
            list_t<uniform_declaration_t *> blocks;
            list_t<resource_declaration_t *> resources;
            list_t<shared_declaration_t *> shared;
        };

        // Begins a function's closure with what its own body uses, sorted.
        static _closure_t _closure_begin(compiler_t *compiler, function_t *function)
        {
            function->closure_in_progress = true;
            _closure_t closure = {};
            closure.function = function;
            list_init(&closure.blocks, compiler->allocator, 4);
            list_init(&closure.resources, compiler->allocator, 4);
            list_init(&closure.shared, compiler->allocator, 4);
            bool held = true; // a refused insert is said once below, and _resource_closure stops
            for (uint32_t shared_index = 0; shared_index < function->used_shared.length && held; shared_index++)
            {
                held = _insert_shared_sorted(&closure.shared, function->used_shared.data[shared_index]);
            }
            for (uint32_t block_index = 0; block_index < function->used_blocks.length && held; block_index++)
            {
                held = _insert_block_sorted(&closure.blocks, function->used_blocks.data[block_index]);
            }
            for (uint32_t resource_index = 0; resource_index < function->used_resources.length && held; resource_index++)
            {
                held = _insert_resource_sorted(&closure.resources, function->used_resources.data[resource_index]);
            }
            if (!held)
            {
                _compiler_not_held(compiler);
            }
            return closure;
        }

        // Adds a finished callee's closure to its caller's, and moves the caller to its next callee.
        static void _closure_add_callee(compiler_t *compiler, _closure_t *closure, function_t *callee)
        {
            bool held = true;
            for (uint32_t block_index = 0; block_index < callee->used_blocks.length && held; block_index++)
            {
                held = _insert_block_sorted(&closure->blocks, callee->used_blocks.data[block_index]);
            }
            for (uint32_t resource_index = 0; resource_index < callee->used_resources.length && held; resource_index++)
            {
                held = _insert_resource_sorted(&closure->resources, callee->used_resources.data[resource_index]);
            }
            for (uint32_t shared_index = 0; shared_index < callee->used_shared.length && held; shared_index++)
            {
                held = _insert_shared_sorted(&closure->shared, callee->used_shared.data[shared_index]);
            }
            if (!held)
            {
                _compiler_not_held(compiler);
            }
            closure->next_callee++;
        }

        // Every block, resource and shared array a function reaches through its calls. **A worklist,
        // not a recursion**, as _mark_reachable is; it goes callee by callee as a
        // recursion would - each callee's closure finished, then added to its caller's - so the lists
        // and the diagnostic are the same: a callee whose closure is under way is a call back into
        // the chain, said at that callee.
        static bool _resource_closure(compiler_t *compiler, function_t *entry)
        {
            if (entry->closure_done)
            {
                return true;
            }
            if (entry->closure_in_progress)
            {
                _error(compiler, entry->location, "'%.*s' is recursive; recursion is not allowed in shaders", (int)entry->name.length, entry->name.data);
                return false;
            }
            list_t<_closure_t> chain = {};
            list_init(&chain, compiler->allocator, 16);
            if (!list_push(&chain, _closure_begin(compiler, entry)))
            {
                _compiler_not_held(compiler);
                return false;
            }
            while (chain.length > 0)
            {
                if (compiler->not_held)
                {
                    return false; // a closure one short is no closure: said once, and the entry fails
                }
                _closure_t *closure = &chain.data[chain.length - 1];
                function_t *function = closure->function;
                if (closure->next_callee < function->callees.length)
                {
                    function_t *callee = function->callees.data[closure->next_callee];
                    if (callee->closure_done)
                    {
                        _closure_add_callee(compiler, closure, callee);
                        continue;
                    }
                    if (callee->closure_in_progress)
                    {
                        _error(compiler, callee->location, "'%.*s' is recursive; recursion is not allowed in shaders", (int)callee->name.length, callee->name.data);
                        return false;
                    }
                    if (!list_push(&chain, _closure_begin(compiler, callee))) // `closure` may move: read nothing through it below
                    {
                        _compiler_not_held(compiler);
                        return false;
                    }
                    continue;
                }
                function->used_blocks = closure->blocks;
                function->used_resources = closure->resources;
                function->used_shared = closure->shared;
                function->closure_in_progress = false;
                function->closure_done = true;
                chain.length--;
                if (chain.length > 0)
                {
                    _closure_add_callee(compiler, &chain.data[chain.length - 1], function);
                }
            }
            return true;
        }

        // Stage-independent: declarations and every function body. Once per module.
        bool _check_module(compiler_t *compiler)
        {
            list_init(&compiler->globals, compiler->allocator, 32);
            list_init(&compiler->scope_variables, compiler->allocator, 64);
            list_init(&compiler->scope_marks, compiler->allocator, 16);
            module_t &module = compiler->module;
            bool ok = true;

            for (uint32_t struct_index = 0; struct_index < module.structures.length && !compiler->not_held; struct_index++)
            {
                ok = _check_struct(compiler, module.structures.data[struct_index]) && ok;
            }
            for (uint32_t block_index = 0; block_index < module.uniform_blocks.length && !compiler->not_held; block_index++)
            {
                ok = _check_uniform_block(compiler, module.uniform_blocks.data[block_index]) && ok;
            }
            for (uint32_t resource_index = 0; resource_index < module.resources.length && !compiler->not_held; resource_index++)
            {
                ok = _check_resource(compiler, module.resources.data[resource_index]) && ok;
            }
            for (uint32_t shared_index = 0; shared_index < module.shared.length && !compiler->not_held; shared_index++)
            {
                ok = _check_shared(compiler, module.shared.data[shared_index]) && ok;
            }
            for (uint32_t function_index = 0; function_index < module.functions.length && !compiler->not_held; function_index++)
            {
                ok = _check_function_signature(compiler, module.functions.data[function_index]) && ok;
            }
            for (uint32_t constant_index = 0; constant_index < module.constants.length && !compiler->not_held; constant_index++)
            {
                ok = _check_global_constant(compiler, module.constants.data[constant_index]) && ok;
            }
            if (!ok)
            {
                return false;
            }
            for (uint32_t function_index = 0; function_index < module.functions.length && !compiler->not_held; function_index++)
            {
                ok = _check_function_body(compiler, module.functions.data[function_index]) && ok;
            }
            return ok && !compiler->not_held; // a refusal is said once, and every loop above stops at it
        }

        // Per entry point (compiler->stage, compiler->entry_point_name) on a checked module:
        // resolves the entry, what it reaches, the slot counts and the stage-only rules.
        bool _check_entry_point(compiler_t *compiler)
        {
            module_t &module = compiler->module;
            compiler->entry = nullptr;
            compiler->entry_point_missing = false;
            compiler->sampler_slot_count = 0;
            compiler->readonly_storage_texture_slot_count = 0;
            compiler->readonly_storage_buffer_slot_count = 0;
            compiler->readwrite_storage_texture_slot_count = 0;
            compiler->readwrite_storage_buffer_slot_count = 0;
            compiler->uniform_slot_count = 0;
            memset(compiler->used_helpers, 0, sizeof(compiler->used_helpers));
            for (uint32_t function_index = 0; function_index < module.functions.length; function_index++)
            {
                module.functions.data[function_index]->reachable = false;
                module.functions.data[function_index]->is_entry = false;
            }

            function_t *entry = _find_function(compiler, compiler->entry_point_name);
            if (!entry)
            {
                location_t location = {1, 1};
                _error(compiler, location, "entry point '%.*s' not found", (int)compiler->entry_point_name.length, compiler->entry_point_name.data);
                compiler->entry_point_missing = true;
                return false;
            }
            compiler->entry = entry;
            entry->is_entry = true;
            if (!_check_entry(compiler, entry))
            {
                return false;
            }

            bool ok = true;
            _mark_reachable(compiler, entry);
            if (compiler->not_held || !_resource_closure(compiler, entry))
            {
                return false;
            }
            for (uint32_t block_index = 0; block_index < entry->used_blocks.length; block_index++)
            {
                uint32_t slot = entry->used_blocks.data[block_index]->slot;
                if (slot + 1 > compiler->uniform_slot_count)
                {
                    compiler->uniform_slot_count = slot + 1;
                }
            }
            for (uint32_t resource_index = 0; resource_index < entry->used_resources.length; resource_index++)
            {
                resource_declaration_t *resource = entry->used_resources.data[resource_index];
                uint32_t *count = nullptr;
                switch (resource->kind)
                {
                case resource_kind_t::texture2d:
                case resource_kind_t::sampler:
                    count = &compiler->sampler_slot_count;
                    break;
                case resource_kind_t::storage_texture:
                    count = resource->type.readwrite ? &compiler->readwrite_storage_texture_slot_count : &compiler->readonly_storage_texture_slot_count;
                    break;
                case resource_kind_t::storage_buffer:
                    count = resource->type.readwrite ? &compiler->readwrite_storage_buffer_slot_count : &compiler->readonly_storage_buffer_slot_count;
                    break;
                }
                if (count && resource->slot + 1 > *count)
                {
                    *count = resource->slot + 1;
                }
            }
            const char *stage_name = compiler->stage == stage_t::vertex ? "vertex" : compiler->stage == stage_t::fragment ? "fragment"
                                                                                                                          : "compute";
            for (uint32_t function_index = 0; function_index < module.functions.length; function_index++)
            {
                function_t *function = module.functions.data[function_index];
                if (!function->reachable)
                {
                    continue;
                }
                for (uint32_t helper_index = 0; helper_index < HELPER_COUNT; helper_index++)
                {
                    compiler->used_helpers[helper_index] |= function->used_helpers[helper_index];
                }
                if (function->fragment_only_reason && compiler->stage != stage_t::fragment)
                {
                    _error(compiler, function->fragment_only_location, "%s is only available in fragment shaders ('%.*s' is reached from the %s entry point)", function->fragment_only_reason, (int)function->name.length, function->name.data, stage_name);
                    ok = false;
                }
                if (function->compute_only_reason && compiler->stage != stage_t::compute)
                {
                    _error(compiler, function->compute_only_location, "%s are only available in compute shaders ('%.*s' is reached from the %s entry point)", function->compute_only_reason, (int)function->name.length, function->name.data, stage_name);
                    ok = false;
                }
            }
            return ok;
        }

        bool _check(compiler_t *compiler)
        {
            return _check_module(compiler) && _check_entry_point(compiler);
        }
    } // namespace shaders
} // namespace pyco
