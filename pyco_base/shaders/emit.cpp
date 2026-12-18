// emit.cpp - AST to MSL or HLSL text. One walker; the two targets differ in the
// prelude, type spellings, resource declarations, matrix products, a handful of
// intrinsic spellings and the entry point wrapper. Everything else is shared so the
// backends cannot drift apart.

#include "internal.h"
#include <stdio.h>

namespace pyco
{
    namespace shaders
    {
        static bool _msl(compiler_t *compiler) { return compiler->target == target_t::msl; }

        // ---- names -----------------------------------------------------------------

        // Identifiers that are keywords or library names in HLSL, MSL or C++ get a '_'
        // appended. User names never end in '_' (the checker rejects that), so this
        // cannot collide.
        static const char *RESERVED_NAMES[] = {
            // C / C++ / MSL
            "auto",
            "case",
            "char",
            "class",
            "constexpr",
            "default",
            "delete",
            "double",
            "enum",
            "explicit",
            "export",
            "extern",
            "friend",
            "goto",
            "inline",
            "long",
            "mutable",
            "namespace",
            "new",
            "noexcept",
            "nullptr",
            "operator",
            "private",
            "protected",
            "public",
            "register",
            "restrict",
            "short",
            "signed",
            "sizeof",
            "static",
            "switch",
            "template",
            "this",
            "throw",
            "try",
            "typedef",
            "typeid",
            "typename",
            "union",
            "unsigned",
            "using",
            "virtual",
            "volatile",
            "main",
            "kernel",
            "vertex",
            "fragment",
            "constant",
            "device",
            "thread",
            "threadgroup",
            "metal",
            "half",
            "half2",
            "half3",
            "half4",
            "uchar",
            "ushort",
            "ulong",
            "size_t",
            "ptrdiff_t",
            "packed_float3",
            "texture1d",
            "texture2d",
            "texture3d",
            "texturecube",
            "depth2d",
            "array",
            "sampler",
            "as_type",
            "select",
            "mix",
            "fract",
            "rint",
            "fma",
            "dfdx",
            "dfdy",
            "popcount",
            "clz",
            "ctz",
            "rotate",
            "divide",
            "powr",
            "fdim",
            "copysign",
            "ilogb",
            "ldexp",
            "modf",
            "frexp",
            "isfinite",
            "isnormal",
            "signbit",
            "sincos",
            "sinpi",
            "cospi",
            "tanpi",
            "exp10",
            "log10",
            "cbrt",
            "fmin",
            "fmax",
            "fabs",
            "distance_squared",
            "length_squared",
            "faceforward",
            "precise",
            "atomic_int",
            "atomic_uint",
            "int8_t",
            "int16_t",
            "int32_t",
            "int64_t",
            "uint8_t",
            "uint16_t",
            "uint32_t",
            "uint64_t",
            // HLSL
            "cbuffer",
            "tbuffer",
            "shared",
            "groupshared",
            "linear",
            "centroid",
            "nointerpolation",
            "noperspective",
            "sample",
            "row_major",
            "column_major",
            "snorm",
            "unorm",
            "string",
            "interface",
            "packoffset",
            "matrix",
            "vector",
            "min16float",
            "min10float",
            "min16int",
            "min12int",
            "min16uint",
            "dword",
            "pass",
            "technique",
            "compile",
            "asm",
            "pixelshader",
            "vertexshader",
            "stateblock",
            "mul",
            "rcp",
            "countbits",
            "firstbithigh",
            "firstbitlow",
            "reversebits",
            "noise",
            "clip",
            "tex2D",
            "tex1D",
            "texCUBE",
            "Buffer",
            "RWBuffer",
            "Texture1D",
            "Texture3D",
            "TextureCube",
            "RWTexture2D",
            "StructuredBuffer",
            "ByteAddressBuffer",
            "ConstantBuffer",
            "SamplerComparisonState",
            "printf",
            "abort",
            "errorf",
            "GetDimensions",
            "Sample",
            "SampleLevel",
            "Load",
            "line",
            "lineadj",
            "point",
            "triangle",
            "triangleadj",
            "numthreads",
            "unroll",
            "loop",
            "branch",
            "flatten",
            "fxgroup",
            "globallycoherent",
            "in",
            "out",
            "inout",
            "uniform",
            "void",
            "bool",
            "int",
            "uint",
            "float",
        };

        static bool _is_reserved(string_t name)
        {
            for (uint32_t reserved_index = 0; reserved_index < PYCO_COUNT_OF(RESERVED_NAMES); reserved_index++)
            {
                if (string_equals(name, string(RESERVED_NAMES[reserved_index])))
                {
                    return true;
                }
            }
            return false;
        }

        static void _emit_name(compiler_t *compiler, string_t name)
        {
            if (_is_reserved(name))
            {
                _output(compiler, "_");
            }
            _output_string(compiler, name);
        }

        // A member written beside its owner's name - an HLSL cbuffer's, whose members live in the global namespace - is
        // `<owner>_<member>`, the member's name as written: the owner's name before it keeps it from being a reserved
        // word, so it is never renamed. One function writes it at the declaration and at every use:
        // before, the declaration cut the owner's name at 127 bytes and renamed a reserved member (`plain__auto`)
        // while the use wrote both whole, and the two differed. With no owner it is the member's own name.
        static void _emit_owned_name(compiler_t *compiler, string_t owner, string_t name)
        {
            if (!owner.length)
            {
                _emit_name(compiler, name);
                return;
            }
            _output_string(compiler, owner);
            _output(compiler, "_");
            _output_string(compiler, name);
        }

        static void _emit_block_struct_name(compiler_t *compiler, uniform_declaration_t *block)
        {
            _output(compiler, "_");
            _output_string(compiler, block->name);
            _output(compiler, "_uniform_t");
        }

        // ---- types -----------------------------------------------------------------

        // The sampled-texture spelling row by texel: 0 float4, 1 depth, 2 int4, 3 uint4
        // (cube maps are never integer - the parser rejects them).
        static uint32_t _sampled_texture_row(type_t type)
        {
            if (type.depth)
            {
                return 1;
            }
            return type.scalar == scalar_t::int32 ? 2 : type.scalar == scalar_t::uint32 ? 3
                                                                                        : 0;
        }

        static void _emit_type(compiler_t *compiler, type_t type)
        {
            switch (type.kind)
            {
            case type_kind_t::void_type:
                _output(compiler, "void");
                return;
            case type_kind_t::scalar:
                _output(compiler, _scalar_name(type.scalar));
                return;
            case type_kind_t::vector:
                _output_format(compiler, "%s%u", _scalar_name(type.scalar), type.rows);
                return;
            case type_kind_t::matrix:
                _output_format(compiler, "float%ux%u", type.rows, type.columns);
                return;
            case type_kind_t::structure:
                _emit_name(compiler, type.structure->name);
                return;
            case type_kind_t::texture2d:
            {
                static const char *MSL[4][4] = {{"texture2d<float>", "texture2d_array<float>", "texturecube<float>", "texture3d<float>"}, {"depth2d<float>", "depth2d_array<float>", "depthcube<float>", "texture3d<float>"}, {"texture2d<int>", "texture2d_array<int>", "texturecube<int>", "texture3d<int>"}, {"texture2d<uint>", "texture2d_array<uint>", "texturecube<uint>", "texture3d<uint>"}};
                static const char *HLSL[4][4] = {{"Texture2D", "Texture2DArray", "TextureCube", "Texture3D"}, {"Texture2D<float>", "Texture2DArray<float>", "TextureCube<float>", "Texture3D<float>"}, {"Texture2D<int4>", "Texture2DArray<int4>", "TextureCube<int4>", "Texture3D<int4>"}, {"Texture2D<uint4>", "Texture2DArray<uint4>", "TextureCube<uint4>", "Texture3D<uint4>"}};
                _output(compiler, (_msl(compiler) ? MSL : HLSL)[_sampled_texture_row(type)][(uint32_t)type.dimension]);
                return;
            }
            case type_kind_t::sampler:
                _output(compiler, _msl(compiler) ? "sampler" : (type.depth ? "SamplerComparisonState" : "SamplerState"));
                return;
            case type_kind_t::storage_buffer:
                if (_msl(compiler))
                {
                    _output(compiler, type.readwrite ? "device " : "const device ");
                    _emit_type(compiler, _storage_element_type(type));
                    _output(compiler, " *");
                }
                else
                {
                    _output(compiler, type.readwrite ? "RWStructuredBuffer<" : "StructuredBuffer<");
                    _emit_type(compiler, _storage_element_type(type));
                    _output(compiler, ">");
                }
                return;
            case type_kind_t::storage_texture2d:
            {
                static const char *MSL[4] = {"texture2d", "texture2d_array", "texturecube", "texture3d"};
                static const char *HLSL[4] = {"Texture2D", "Texture2DArray", "TextureCube", "Texture3D"};
                if (_msl(compiler))
                {
                    _output_format(compiler, "%s<%s, access::%s>", MSL[(uint32_t)type.dimension], _scalar_name(type.scalar), type.readwrite ? "write" : "read");
                }
                else
                {
                    _output_format(compiler, "%s%s<%s4>", type.readwrite ? "RW" : "", HLSL[(uint32_t)type.dimension], _scalar_name(type.scalar));
                }
                return;
            }
            default:
                _output(compiler, "?");
                return;
            }
        }

        // ---- binding slots ---------------------------------------------------------
        // SDL numbers registers consecutively across categories ("sampled textures,
        // followed by storage textures, followed by storage buffers"); the language
        // numbers each category from 0. The checker computed the per-category counts.

        static uint32_t _uniform_space(compiler_t *compiler)
        {
            return compiler->stage == stage_t::vertex ? 1 : compiler->stage == stage_t::fragment ? 3
                                                                                                 : 2;
        }

        static uint32_t _resource_space(compiler_t *compiler) { return compiler->stage == stage_t::fragment ? 2 : 0; }

        static void _emit_msl_binding(compiler_t *compiler, resource_declaration_t *resource)
        {
            uint32_t samplers = compiler->sampler_slot_count;
            uint32_t readonly_textures = compiler->readonly_storage_texture_slot_count;
            uint32_t uniforms = compiler->uniform_slot_count;
            uint32_t readonly_buffers = compiler->readonly_storage_buffer_slot_count;
            switch (resource->kind)
            {
            case resource_kind_t::texture2d:
                _output_format(compiler, " [[texture(%u)]]", resource->slot);
                return;
            case resource_kind_t::sampler:
                _output_format(compiler, " [[sampler(%u)]]", resource->slot);
                return;
            case resource_kind_t::storage_texture:
                _output_format(compiler, " [[texture(%u)]]", samplers + (resource->type.readwrite ? readonly_textures : 0) + resource->slot);
                return;
            case resource_kind_t::storage_buffer:
                _output_format(compiler, " [[buffer(%u)]]", uniforms + (resource->type.readwrite ? readonly_buffers : 0) + resource->slot);
                return;
            }
        }

        static void _emit_hlsl_register(compiler_t *compiler, resource_declaration_t *resource)
        {
            uint32_t samplers = compiler->sampler_slot_count;
            uint32_t readonly_textures = compiler->readonly_storage_texture_slot_count;
            uint32_t readwrite_textures = compiler->readwrite_storage_texture_slot_count;
            uint32_t space = _resource_space(compiler);
            switch (resource->kind)
            {
            case resource_kind_t::texture2d:
                _output_format(compiler, " : register(t%u, space%u)", resource->slot, space);
                return;
            case resource_kind_t::sampler:
                _output_format(compiler, " : register(s%u, space%u)", resource->slot, space);
                return;
            case resource_kind_t::storage_texture:
                if (resource->type.readwrite)
                {
                    _output_format(compiler, " : register(u%u, space1)", resource->slot);
                }
                else
                {
                    _output_format(compiler, " : register(t%u, space%u)", samplers + resource->slot, space);
                }
                return;
            case resource_kind_t::storage_buffer:
                if (resource->type.readwrite)
                {
                    _output_format(compiler, " : register(u%u, space1)", readwrite_textures + resource->slot);
                }
                else
                {
                    _output_format(compiler, " : register(t%u, space%u)", samplers + readonly_textures + resource->slot, space);
                }
                return;
            }
        }

        // "threadgroup T &name" / "threadgroup T (&name)[N]" for MSL helper parameters
        static void _emit_shared_parameter(compiler_t *compiler, shared_declaration_t *shared)
        {
            _output(compiler, "threadgroup ");
            _emit_type(compiler, shared->type);
            if (shared->type.array_count)
            {
                _output(compiler, " (&");
                _emit_name(compiler, shared->name);
                _output_format(compiler, ")[%u]", shared->type.array_count);
            }
            else
            {
                _output(compiler, " &");
                _emit_name(compiler, shared->name);
            }
        }

        // "type name[N]"
        static void _emit_declarator(compiler_t *compiler, type_t type, string_t name)
        {
            _emit_type(compiler, type);
            _output(compiler, " ");
            _emit_name(compiler, name);
            if (type.array_count)
            {
                _output_format(compiler, "[%u]", type.array_count);
            }
        }

        // Number of scalars in a type, for HLSL's flat zero initialiser lists: at most MAXIMUM_TYPE_SCALARS, counted where
        // the type was made, so no product here wraps.
        static uint32_t _flat_scalar_count(type_t type)
        {
            uint32_t count = 1;
            if (type.array_count)
            {
                count = type.array_count;
            }
            type = _type_element(type);
            if (type.kind == type_kind_t::structure)
            {
                uint32_t members = 0;
                for (uint32_t member_index = 0; member_index < type.structure->members.length; member_index++)
                {
                    members += _flat_scalar_count(type.structure->members.data[member_index].type);
                }
                return count * members;
            }
            return count * _type_component_count(type);
        }

        static void _emit_zero_initializer(compiler_t *compiler, type_t type)
        {
            if (_msl(compiler))
            {
                _output(compiler, "{}");
                return;
            }
            if (!type.array_count && type.kind != type_kind_t::structure)
            {
                _output(compiler, "(");
                _emit_type(compiler, type);
                _output(compiler, ")0");
                return;
            }
            uint32_t count = _flat_scalar_count(type);
            _output(compiler, "{");
            for (uint32_t scalar_index = 0; scalar_index < count && !compiler->output_too_large; scalar_index++)
            {
                _output(compiler, scalar_index ? ", 0" : "0");
            }
            _output(compiler, "}");
        }

        // ---- expressions -----------------------------------------------------------

        enum precedence_t : uint32_t
        {
            PRECEDENCE_ASSIGN = 1,
            PRECEDENCE_TERNARY = 2,
            PRECEDENCE_LOGICAL_OR = 3,
            PRECEDENCE_LOGICAL_AND = 4,
            PRECEDENCE_BITWISE_OR = 5,
            PRECEDENCE_BITWISE_XOR = 6,
            PRECEDENCE_BITWISE_AND = 7,
            PRECEDENCE_EQUALITY = 8,
            PRECEDENCE_RELATIONAL = 9,
            PRECEDENCE_SHIFT = 10,
            PRECEDENCE_ADDITIVE = 11,
            PRECEDENCE_MULTIPLICATIVE = 12,
            PRECEDENCE_UNARY = 13,
            PRECEDENCE_POSTFIX = 14,
            PRECEDENCE_PRIMARY = 15,
        };

        static uint32_t _operator_precedence(token_kind_t kind)
        {
            switch (kind)
            {
            case token_kind_t::logical_or:
                return PRECEDENCE_LOGICAL_OR;
            case token_kind_t::logical_and:
                return PRECEDENCE_LOGICAL_AND;
            case token_kind_t::bitwise_or:
                return PRECEDENCE_BITWISE_OR;
            case token_kind_t::bitwise_xor:
                return PRECEDENCE_BITWISE_XOR;
            case token_kind_t::bitwise_and:
                return PRECEDENCE_BITWISE_AND;
            case token_kind_t::equal:
            case token_kind_t::not_equal:
                return PRECEDENCE_EQUALITY;
            case token_kind_t::less:
            case token_kind_t::greater:
            case token_kind_t::less_equal:
            case token_kind_t::greater_equal:
                return PRECEDENCE_RELATIONAL;
            case token_kind_t::shift_left:
            case token_kind_t::shift_right:
                return PRECEDENCE_SHIFT;
            case token_kind_t::plus:
            case token_kind_t::minus:
                return PRECEDENCE_ADDITIVE;
            case token_kind_t::star:
            case token_kind_t::slash:
            case token_kind_t::percent:
                return PRECEDENCE_MULTIPLICATIVE;
            default:
                return PRECEDENCE_ASSIGN;
            }
        }

        static const char *_operator_spelling(token_kind_t kind)
        {
            switch (kind)
            {
            case token_kind_t::plus:
                return "+";
            case token_kind_t::minus:
                return "-";
            case token_kind_t::star:
                return "*";
            case token_kind_t::slash:
                return "/";
            case token_kind_t::percent:
                return "%";
            case token_kind_t::assign:
                return "=";
            case token_kind_t::plus_assign:
                return "+=";
            case token_kind_t::minus_assign:
                return "-=";
            case token_kind_t::star_assign:
                return "*=";
            case token_kind_t::slash_assign:
                return "/=";
            case token_kind_t::percent_assign:
                return "%=";
            case token_kind_t::and_assign:
                return "&=";
            case token_kind_t::or_assign:
                return "|=";
            case token_kind_t::xor_assign:
                return "^=";
            case token_kind_t::shift_left_assign:
                return "<<=";
            case token_kind_t::shift_right_assign:
                return ">>=";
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
            case token_kind_t::bitwise_and:
                return "&";
            case token_kind_t::bitwise_or:
                return "|";
            case token_kind_t::bitwise_xor:
                return "^";
            case token_kind_t::shift_left:
                return "<<";
            case token_kind_t::shift_right:
                return ">>";
            case token_kind_t::increment:
                return "++";
            case token_kind_t::decrement:
                return "--";
            default:
                return "?";
            }
        }

        static void _emit_expression(compiler_t *compiler, expression_t *expression, uint32_t parent_precedence);

        static bool _is_matrix_type(type_t type) { return type.kind == type_kind_t::matrix && type.array_count == 0; }

        // The extra arguments MSL functions carry for the resources they use.
        static void _emit_resource_arguments(compiler_t *compiler, function_t *function, bool leading_comma)
        {
            if (!_msl(compiler))
            {
                return;
            }
            bool comma = leading_comma;
            for (uint32_t block_index = 0; block_index < function->used_blocks.length; block_index++)
            {
                _output(compiler, comma ? ", " : "");
                _emit_name(compiler, function->used_blocks.data[block_index]->name);
                comma = true;
            }
            for (uint32_t resource_index = 0; resource_index < function->used_resources.length; resource_index++)
            {
                _output(compiler, comma ? ", " : "");
                _emit_name(compiler, function->used_resources.data[resource_index]->name);
                comma = true;
            }
            for (uint32_t shared_index = 0; shared_index < function->used_shared.length; shared_index++)
            {
                _output(compiler, comma ? ", " : "");
                _emit_name(compiler, function->used_shared.data[shared_index]->name);
                comma = true;
            }
        }

        static void _emit_resource_parameters(compiler_t *compiler, function_t *function, bool leading_comma)
        {
            if (!_msl(compiler))
            {
                return;
            }
            bool comma = leading_comma;
            for (uint32_t block_index = 0; block_index < function->used_blocks.length; block_index++)
            {
                uniform_declaration_t *block = function->used_blocks.data[block_index];
                _output(compiler, comma ? ", constant " : "constant ");
                _emit_block_struct_name(compiler, block);
                _output(compiler, " &");
                _emit_name(compiler, block->name);
                comma = true;
            }
            for (uint32_t resource_index = 0; resource_index < function->used_resources.length; resource_index++)
            {
                resource_declaration_t *resource = function->used_resources.data[resource_index];
                _output(compiler, comma ? ", " : "");
                _emit_type(compiler, resource->type);
                _output(compiler, " ");
                _emit_name(compiler, resource->name);
                comma = true;
            }
            for (uint32_t shared_index = 0; shared_index < function->used_shared.length; shared_index++)
            {
                _output(compiler, comma ? ", " : "");
                _emit_shared_parameter(compiler, function->used_shared.data[shared_index]);
                comma = true;
            }
        }

        // The entry point's resource arguments with their binding attributes (MSL only;
        // HLSL resources are globals).
        static void _emit_entry_resource_parameters(compiler_t *compiler, function_t *entry, bool *comma)
        {
            if (!_msl(compiler))
            {
                return;
            }
            for (uint32_t block_index = 0; block_index < entry->used_blocks.length; block_index++)
            {
                uniform_declaration_t *block = entry->used_blocks.data[block_index];
                _output(compiler, *comma ? ", constant " : "constant ");
                _emit_block_struct_name(compiler, block);
                _output(compiler, " &");
                _emit_name(compiler, block->name);
                _output_format(compiler, " [[buffer(%u)]]", block->slot);
                *comma = true;
            }
            for (uint32_t resource_index = 0; resource_index < entry->used_resources.length; resource_index++)
            {
                resource_declaration_t *resource = entry->used_resources.data[resource_index];
                _output(compiler, *comma ? ", " : "");
                _emit_type(compiler, resource->type);
                _output(compiler, " ");
                _emit_name(compiler, resource->name);
                _emit_msl_binding(compiler, resource);
                *comma = true;
            }
        }

        // Emits `argument` converted to `wanted` when the checker recorded a scalar splat.
        static void _emit_argument(compiler_t *compiler, expression_t *argument, type_t wanted)
        {
            if (wanted.kind == type_kind_t::vector && argument->type.kind == type_kind_t::scalar)
            {
                if (_msl(compiler))
                {
                    _emit_type(compiler, wanted);
                    _output(compiler, "(");
                    _emit_expression(compiler, argument, PRECEDENCE_ASSIGN);
                    _output(compiler, ")");
                }
                else
                {
                    _output(compiler, "(");
                    _emit_type(compiler, wanted);
                    _output(compiler, ")(");
                    _emit_expression(compiler, argument, PRECEDENCE_ASSIGN);
                    _output(compiler, ")");
                }
                return;
            }
            _emit_expression(compiler, argument, PRECEDENCE_ASSIGN);
        }

        static void _emit_call_arguments(compiler_t *compiler, expression_t *call, uint32_t first_index)
        {
            for (uint32_t argument_index = first_index; argument_index < call->arguments.length; argument_index++)
            {
                if (argument_index > first_index)
                {
                    _output(compiler, ", ");
                }
                type_t wanted = call->argument_types.length ? call->argument_types.data[argument_index] : call->arguments.data[argument_index]->type;
                _emit_argument(compiler, call->arguments.data[argument_index], wanted);
            }
        }

        static void _emit_constructor(compiler_t *compiler, expression_t *call)
        {
            type_t target = call->type;
            uint32_t count = call->arguments.length;
            if (target.kind == type_kind_t::matrix)
            {
                if (!_msl(compiler))
                {
                    _output(compiler, "transpose("); // our arguments are columns; HLSL's constructor takes rows
                }
                _emit_type(compiler, target);
                _output(compiler, "(");
                if (count == target.columns)
                {
                    _emit_call_arguments(compiler, call, 0);
                }
                else if (_msl(compiler))
                {
                    // MSL: group the scalars into column vectors explicitly
                    for (uint32_t column = 0; column < target.columns; column++)
                    {
                        if (column)
                        {
                            _output(compiler, ", ");
                        }
                        _emit_type(compiler, _type_vector(scalar_t::float32, target.rows));
                        _output(compiler, "(");
                        for (uint32_t row = 0; row < target.rows; row++)
                        {
                            if (row)
                            {
                                _output(compiler, ", ");
                            }
                            _emit_expression(compiler, call->arguments.data[column * target.rows + row], PRECEDENCE_ASSIGN);
                        }
                        _output(compiler, ")");
                    }
                }
                else
                {
                    _emit_call_arguments(compiler, call, 0);
                }
                _output(compiler, ")");
                if (!_msl(compiler))
                {
                    _output(compiler, ")");
                }
                return;
            }
            if (count == 1 && !_msl(compiler))
            {
                // HLSL: casts cover splat, conversion and scalar constructors uniformly
                _output(compiler, "(");
                _emit_type(compiler, target);
                _output(compiler, ")(");
                _emit_expression(compiler, call->arguments.data[0], PRECEDENCE_ASSIGN);
                _output(compiler, ")");
                return;
            }
            _emit_type(compiler, target);
            _output(compiler, "(");
            _emit_call_arguments(compiler, call, 0);
            _output(compiler, ")");
        }

        // MSL takes array layers as a separate argument: (uv, layer) for arrays, the vector itself otherwise.
        static void _emit_msl_texture_coordinate(compiler_t *compiler, type_t texture, expression_t *coordinate)
        {
            if (texture.dimension == texture_dimension_t::two_d_array)
            {
                _output(compiler, "(");
                _emit_expression(compiler, coordinate, PRECEDENCE_ASSIGN);
                _output(compiler, ").xy, uint((");
                _emit_expression(compiler, coordinate, PRECEDENCE_ASSIGN);
                _output(compiler, ").z)");
                return;
            }
            _emit_expression(compiler, coordinate, PRECEDENCE_ASSIGN);
        }

        static void _emit_msl_storage_coordinate(compiler_t *compiler, type_t texture, expression_t *coordinate)
        {
            if (texture.dimension == texture_dimension_t::two_d_array)
            {
                _output(compiler, "(");
                _emit_expression(compiler, coordinate, PRECEDENCE_ASSIGN);
                _output(compiler, ").xy, (");
                _emit_expression(compiler, coordinate, PRECEDENCE_ASSIGN);
                _output(compiler, ").z");
                return;
            }
            _emit_expression(compiler, coordinate, PRECEDENCE_ASSIGN);
        }

        static void _emit_intrinsic(compiler_t *compiler, expression_t *call)
        {
            uint32_t intrinsic_count = 0;
            const intrinsic_t &intrinsic = _intrinsic_table(&intrinsic_count)[call->intrinsic];
            bool msl = _msl(compiler);
            expression_t **arguments = call->arguments.data;
            switch (intrinsic.family)
            {
            case intrinsic_family_t::sample:
            case intrinsic_family_t::sample_level:
            case intrinsic_family_t::sample_bias:
            case intrinsic_family_t::sample_grad:
            {
                texture_dimension_t dimension = arguments[0]->type.dimension;
                _emit_expression(compiler, arguments[0], PRECEDENCE_POSTFIX);
                if (msl)
                {
                    _output(compiler, ".sample(");
                    _emit_expression(compiler, arguments[1], PRECEDENCE_ASSIGN);
                    _output(compiler, ", ");
                    _emit_msl_texture_coordinate(compiler, arguments[0]->type, arguments[2]);
                    if (intrinsic.family == intrinsic_family_t::sample_level || intrinsic.family == intrinsic_family_t::sample_bias)
                    {
                        _output(compiler, intrinsic.family == intrinsic_family_t::sample_level ? ", level(" : ", bias(");
                        _emit_expression(compiler, arguments[3], PRECEDENCE_ASSIGN);
                        _output(compiler, ")");
                    }
                    if (intrinsic.family == intrinsic_family_t::sample_grad)
                    {
                        // the gradient option is per texture shape; arrays take the 2D one
                        _output(compiler, dimension == texture_dimension_t::cube ? ", gradientcube(" : dimension == texture_dimension_t::three_d ? ", gradient3d("
                                                                                                                                                 : ", gradient2d(");
                        _emit_expression(compiler, arguments[3], PRECEDENCE_ASSIGN);
                        _output(compiler, ", ");
                        _emit_expression(compiler, arguments[4], PRECEDENCE_ASSIGN);
                        _output(compiler, ")");
                    }
                    _output(compiler, ")");
                }
                else
                {
                    _output(compiler, intrinsic.family == intrinsic_family_t::sample ? ".Sample(" : intrinsic.family == intrinsic_family_t::sample_level ? ".SampleLevel("
                                                                                                : intrinsic.family == intrinsic_family_t::sample_bias    ? ".SampleBias("
                                                                                                                                                         : ".SampleGrad(");
                    _emit_call_arguments(compiler, call, 1);
                    _output(compiler, ")");
                }
                return;
            }
            case intrinsic_family_t::gather:
            {
                static const char *MSL_COMPONENTS[4] = {"component::x", "component::y", "component::z", "component::w"};
                static const char *HLSL_METHODS[4] = {".Gather(", ".GatherGreen(", ".GatherBlue(", ".GatherAlpha("};
                uint32_t component = call->texture_component;
                texture_dimension_t dimension = arguments[0]->type.dimension;
                _emit_expression(compiler, arguments[0], PRECEDENCE_POSTFIX);
                if (msl)
                {
                    _output(compiler, ".gather(");
                    _emit_expression(compiler, arguments[1], PRECEDENCE_ASSIGN);
                    _output(compiler, ", ");
                    _emit_msl_texture_coordinate(compiler, arguments[0]->type, arguments[2]);
                    if (component)
                    {
                        // the component comes after the offset, which cube maps do not have; depth textures have no component (0 only)
                        _output_format(compiler, "%s%s", dimension == texture_dimension_t::cube ? ", " : ", int2(0), ", MSL_COMPONENTS[component]);
                    }
                    _output(compiler, ")");
                }
                else
                {
                    _output(compiler, HLSL_METHODS[component]);
                    _emit_expression(compiler, arguments[1], PRECEDENCE_ASSIGN);
                    _output(compiler, ", ");
                    _emit_argument(compiler, arguments[2], call->argument_types.data[2]);
                    _output(compiler, ")");
                }
                return;
            }
            case intrinsic_family_t::float_to_half:
            case intrinsic_family_t::half_to_float:
                if (msl)
                {
                    // the half's bits in a uint (low 16), as HLSL's f32tof16 / f16tof32 define it
                    static const char *SUFFIX[4] = {"", "2", "3", "4"};
                    const char *suffix = SUFFIX[call->type.rows - 1];
                    if (intrinsic.family == intrinsic_family_t::float_to_half)
                    {
                        _output_format(compiler, "uint%s(as_type<ushort%s>(half%s(", suffix, suffix, suffix);
                    }
                    else
                    {
                        _output_format(compiler, "float%s(as_type<half%s>(ushort%s(", suffix, suffix, suffix);
                    }
                    _emit_expression(compiler, arguments[0], PRECEDENCE_ASSIGN);
                    _output(compiler, ")))");
                    return;
                }
                break;
            case intrinsic_family_t::pack:
            case intrinsic_family_t::unpack:
                if (msl && !intrinsic.msl_name)
                {
                    // pack_half2x16 / unpack_half2x16: Metal packs halves by reinterpretation
                    _output(compiler, intrinsic.family == intrinsic_family_t::pack ? "as_type<uint>(half2(" : "float2(as_type<half2>(");
                    _emit_expression(compiler, arguments[0], PRECEDENCE_ASSIGN);
                    _output(compiler, "))");
                    return;
                }
                break;
            case intrinsic_family_t::ldexp:
                if (!msl)
                {
                    // HLSL's exponent is a float
                    _output(compiler, "ldexp(");
                    _emit_expression(compiler, arguments[0], PRECEDENCE_ASSIGN);
                    _output(compiler, ", (");
                    _emit_type(compiler, call->type);
                    _output(compiler, ")(");
                    _emit_argument(compiler, arguments[1], call->argument_types.data[1]);
                    _output(compiler, "))");
                    return;
                }
                break;
            case intrinsic_family_t::sincos:
                if (msl)
                {
                    // Metal returns the sine and writes the cosine through a reference
                    _emit_expression(compiler, arguments[1], PRECEDENCE_ASSIGN);
                    _output(compiler, " = sincos(");
                    _emit_expression(compiler, arguments[0], PRECEDENCE_ASSIGN);
                    _output(compiler, ", ");
                    _emit_expression(compiler, arguments[2], PRECEDENCE_ASSIGN);
                    _output(compiler, ")");
                    return;
                }
                break;
            case intrinsic_family_t::sample_compare:
            {
                bool fragment = compiler->stage == stage_t::fragment;
                _emit_expression(compiler, arguments[0], PRECEDENCE_POSTFIX);
                if (msl)
                {
                    _output(compiler, ".sample_compare(");
                    _emit_expression(compiler, arguments[1], PRECEDENCE_ASSIGN);
                    _output(compiler, ", ");
                    _emit_msl_texture_coordinate(compiler, arguments[0]->type, arguments[2]);
                    _output(compiler, ", ");
                    _emit_argument(compiler, arguments[3], call->argument_types.data[3]);
                    _output(compiler, fragment ? ")" : ", level(0))"); // no derivatives outside fragment shaders
                }
                else
                {
                    _output(compiler, fragment ? ".SampleCmp(" : ".SampleCmpLevelZero(");
                    _emit_call_arguments(compiler, call, 1);
                    _output(compiler, ")");
                }
                return;
            }
            case intrinsic_family_t::atomic:
            case intrinsic_family_t::atomic_compare_exchange:
            {
                bool compare_exchange = intrinsic.family == intrinsic_family_t::atomic_compare_exchange;
                uint32_t value_count = compare_exchange ? 2 : 1;
                bool has_original = call->arguments.length == 1 + value_count + 1;
                if (msl)
                {
                    // [original = ] atomic_op_explicit((device atomic_uint *)&(target), value, memory_order_relaxed)
                    if (has_original)
                    {
                        _emit_expression(compiler, arguments[1 + value_count], PRECEDENCE_ASSIGN);
                        _output(compiler, " = ");
                    }
                    else if (!compare_exchange)
                    {
                        _output(compiler, "(void)");
                    }
                    const char *space = call->atomic_shared ? "threadgroup" : "device";
                    const char *atomic_type = call->argument_types.data[0].scalar == scalar_t::int32 ? "atomic_int" : "atomic_uint";
                    _output_format(compiler, "%s((%s %s *)&(", compare_exchange ? "_atomic_compare_exchange" : intrinsic.msl_name, space, atomic_type);
                    _emit_expression(compiler, arguments[0], PRECEDENCE_ASSIGN);
                    _output(compiler, "), ");
                    for (uint32_t value_index = 1; value_index <= value_count; value_index++)
                    {
                        if (value_index > 1)
                        {
                            _output(compiler, ", ");
                        }
                        _emit_argument(compiler, arguments[value_index], call->argument_types.data[value_index]);
                    }
                    _output(compiler, compare_exchange ? ")" : ", memory_order_relaxed)");
                }
                else
                {
                    // InterlockedOp(target, value[, original]); CompareExchange needs the original, CompareStore has none
                    const char *name = compare_exchange ? (has_original ? "InterlockedCompareExchange" : "InterlockedCompareStore") : intrinsic.hlsl_name;
                    _output_format(compiler, "%s(", name);
                    _emit_expression(compiler, arguments[0], PRECEDENCE_ASSIGN);
                    for (uint32_t value_index = 1; value_index <= value_count; value_index++)
                    {
                        _output(compiler, ", ");
                        _emit_argument(compiler, arguments[value_index], call->argument_types.data[value_index]);
                    }
                    if (has_original)
                    {
                        _output(compiler, ", ");
                        _emit_expression(compiler, arguments[1 + value_count], PRECEDENCE_ASSIGN);
                    }
                    _output(compiler, ")");
                }
                return;
            }
            case intrinsic_family_t::load:
            {
                bool sampled = arguments[0]->type.kind == type_kind_t::texture2d;
                _emit_expression(compiler, arguments[0], PRECEDENCE_POSTFIX);
                if (msl)
                {
                    _output(compiler, ".read(");
                    _emit_msl_storage_coordinate(compiler, arguments[0]->type, arguments[1]);
                    if (sampled && call->arguments.length == 3)
                    {
                        _output(compiler, ", ");
                        _emit_expression(compiler, arguments[2], PRECEDENCE_ASSIGN);
                    }
                    _output(compiler, ")");
                }
                else if (sampled)
                {
                    // Load packs the mip level into the coordinate's last component
                    _output(compiler, arguments[0]->type.dimension == texture_dimension_t::two_d ? ".Load(int3(" : ".Load(int4(");
                    _emit_expression(compiler, arguments[1], PRECEDENCE_ASSIGN);
                    _output(compiler, ", ");
                    if (call->arguments.length == 3)
                    {
                        _emit_expression(compiler, arguments[2], PRECEDENCE_ASSIGN);
                    }
                    else
                    {
                        _output(compiler, "0");
                    }
                    _output(compiler, "))");
                }
                else
                {
                    _output(compiler, "[");
                    _emit_expression(compiler, arguments[1], PRECEDENCE_ASSIGN);
                    _output(compiler, "]");
                }
                return;
            }
            case intrinsic_family_t::store:
                _emit_expression(compiler, arguments[0], PRECEDENCE_POSTFIX);
                if (msl)
                {
                    _output(compiler, ".write(");
                    _emit_expression(compiler, arguments[2], PRECEDENCE_ASSIGN);
                    _output(compiler, ", ");
                    _emit_msl_storage_coordinate(compiler, arguments[0]->type, arguments[1]);
                    _output(compiler, ")");
                }
                else
                {
                    _output(compiler, "[");
                    _emit_expression(compiler, arguments[1], PRECEDENCE_ASSIGN);
                    _output(compiler, "] = ");
                    _emit_expression(compiler, arguments[2], PRECEDENCE_ASSIGN);
                }
                return;
            case intrinsic_family_t::barrier:
                _output(compiler, msl ? "threadgroup_barrier(mem_flags::mem_threadgroup | mem_flags::mem_device)" : "AllMemoryBarrierWithGroupSync()");
                return;
            case intrinsic_family_t::texture_size:
                if (msl)
                {
                    texture_dimension_t dimension = arguments[0]->type.dimension;
                    _output(compiler, _texture_size_rows(dimension) == 3 ? "uint3(" : "uint2(");
                    _emit_expression(compiler, arguments[0], PRECEDENCE_POSTFIX);
                    _output(compiler, ".get_width(), ");
                    _emit_expression(compiler, arguments[0], PRECEDENCE_POSTFIX);
                    _output(compiler, ".get_height()");
                    if (dimension == texture_dimension_t::two_d_array || dimension == texture_dimension_t::three_d)
                    {
                        _output(compiler, ", ");
                        _emit_expression(compiler, arguments[0], PRECEDENCE_POSTFIX);
                        _output(compiler, dimension == texture_dimension_t::three_d ? ".get_depth()" : ".get_array_size()");
                    }
                    _output(compiler, ")");
                }
                else
                {
                    _output(compiler, "_texture_size(");
                    _emit_expression(compiler, arguments[0], PRECEDENCE_ASSIGN);
                    _output(compiler, ")");
                }
                return;
            case intrinsic_family_t::as_float:
            case intrinsic_family_t::as_int:
            case intrinsic_family_t::as_uint:
                if (msl)
                {
                    _output(compiler, "as_type<");
                    _emit_type(compiler, call->type);
                    _output(compiler, ">(");
                    _emit_expression(compiler, arguments[0], PRECEDENCE_ASSIGN);
                    _output(compiler, ")");
                    return;
                }
                break;
            case intrinsic_family_t::unary_float:
                if (msl && string_equals(string(intrinsic.name), string("radians")))
                {
                    _output(compiler, "(");
                    _emit_expression(compiler, arguments[0], PRECEDENCE_MULTIPLICATIVE + 1);
                    _output(compiler, " * 0.017453292519943295f)");
                    return;
                }
                if (msl && string_equals(string(intrinsic.name), string("degrees")))
                {
                    _output(compiler, "(");
                    _emit_expression(compiler, arguments[0], PRECEDENCE_MULTIPLICATIVE + 1);
                    _output(compiler, " * 57.29577951308232f)");
                    return;
                }
                break;
            case intrinsic_family_t::unary_numeric:
                if (!msl && string_equals(string(intrinsic.name), string("sign")))
                {
                    // HLSL's sign() returns int; keep the operand type
                    _output(compiler, "(");
                    _emit_type(compiler, call->type);
                    _output(compiler, ")sign(");
                    _emit_expression(compiler, arguments[0], PRECEDENCE_ASSIGN);
                    _output(compiler, ")");
                    return;
                }
                break;
            default:
                break;
            }
            const char *name = msl ? (intrinsic.msl_name ? intrinsic.msl_name : intrinsic.name) : (intrinsic.hlsl_name ? intrinsic.hlsl_name : intrinsic.name);
            _output(compiler, name);
            _output(compiler, "(");
            _emit_call_arguments(compiler, call, 0);
            _output(compiler, ")");
        }

        static void _emit_literal_float(compiler_t *compiler, string_t text)
        {
            bool has_point = false;
            for (uint32_t character_index = 0; character_index < text.length; character_index++)
            {
                char character = text.data[character_index];
                has_point = has_point || character == '.' || character == 'e' || character == 'E';
            }
            _output_string(compiler, text);
            _output(compiler, has_point ? "f" : ".0f");
        }

        static void _emit_identifier(compiler_t *compiler, expression_t *expression)
        {
            variable_t *variable = expression->variable;
            if (variable->kind == variable_kind_t::uniform_member)
            {
                if (_msl(compiler))
                {
                    _emit_name(compiler, variable->block->name);
                    _output(compiler, ".");
                    _emit_name(compiler, variable->name);
                }
                else
                {
                    _emit_owned_name(compiler, variable->block->name, variable->name);
                }
                return;
            }
            _emit_name(compiler, variable->name);
        }

        static void _emit_expression(compiler_t *compiler, expression_t *expression, uint32_t parent_precedence)
        {
            bool msl = _msl(compiler);
            switch (expression->kind)
            {
            case expression_kind_t::literal_bool:
                _output(compiler, expression->bool_value ? "true" : "false");
                return;
            case expression_kind_t::literal_int:
                _output_string(compiler, expression->text);
                return;
            case expression_kind_t::literal_uint:
                _output_string(compiler, expression->text);
                _output(compiler, "u");
                return;
            case expression_kind_t::literal_float:
                _emit_literal_float(compiler, expression->text);
                return;
            case expression_kind_t::identifier:
                _emit_identifier(compiler, expression);
                return;
            case expression_kind_t::member:
                _emit_expression(compiler, expression->first, PRECEDENCE_POSTFIX);
                _output(compiler, ".");
                _emit_name(compiler, expression->text);
                return;
            case expression_kind_t::swizzle:
            {
                _emit_expression(compiler, expression->first, PRECEDENCE_POSTFIX);
                _output(compiler, ".");
                static const char COMPONENTS[] = "xyzw";
                for (uint32_t component_index = 0; component_index < expression->swizzle_count; component_index++)
                {
                    _output_format(compiler, "%c", COMPONENTS[expression->swizzle[component_index]]);
                }
                return;
            }
            case expression_kind_t::index:
            {
                expression_t *base = expression->first;
                if (!msl && base->kind == expression_kind_t::index && _is_matrix_type(base->first->type))
                {
                    // ours: matrix[column][row]; HLSL: matrix[row][column]
                    _emit_expression(compiler, base->first, PRECEDENCE_POSTFIX);
                    _output(compiler, "[");
                    _emit_expression(compiler, expression->second, PRECEDENCE_ASSIGN);
                    _output(compiler, "][");
                    _emit_expression(compiler, base->second, PRECEDENCE_ASSIGN);
                    _output(compiler, "]");
                    return;
                }
                if (!msl && _is_matrix_type(base->type))
                {
                    // a column: HLSL indexes rows, so gather the column element by element
                    // (the index is evaluated once per row; only side-effect-free indices
                    // take this path, anything else goes through transpose())
                    expression_kind_t index_kind = expression->second->kind;
                    if (index_kind == expression_kind_t::literal_int || index_kind == expression_kind_t::literal_uint || index_kind == expression_kind_t::identifier)
                    {
                        _emit_type(compiler, expression->type);
                        _output(compiler, "(");
                        for (uint32_t row = 0; row < base->type.rows; row++)
                        {
                            _output(compiler, row ? ", " : "");
                            _emit_expression(compiler, base, PRECEDENCE_POSTFIX);
                            _output_format(compiler, "[%u][", row);
                            _emit_expression(compiler, expression->second, PRECEDENCE_ASSIGN);
                            _output(compiler, "]");
                        }
                        _output(compiler, ")");
                        return;
                    }
                    _output(compiler, "transpose(");
                    _emit_expression(compiler, base, PRECEDENCE_ASSIGN);
                    _output(compiler, ")[");
                    _emit_expression(compiler, expression->second, PRECEDENCE_ASSIGN);
                    _output(compiler, "]");
                    return;
                }
                _emit_expression(compiler, base, PRECEDENCE_POSTFIX);
                _output(compiler, "[");
                _emit_expression(compiler, expression->second, PRECEDENCE_ASSIGN);
                _output(compiler, "]");
                return;
            }
            case expression_kind_t::call:
                switch (expression->call_kind)
                {
                case call_kind_t::constructor:
                    _emit_constructor(compiler, expression);
                    return;
                case call_kind_t::intrinsic:
                    _emit_intrinsic(compiler, expression);
                    return;
                default:
                    _emit_name(compiler, expression->text);
                    _output(compiler, "(");
                    _emit_call_arguments(compiler, expression, 0);
                    _emit_resource_arguments(compiler, expression->function, expression->arguments.length > 0);
                    _output(compiler, ")");
                    return;
                }
            case expression_kind_t::unary:
                if (parent_precedence > PRECEDENCE_UNARY)
                {
                    _output(compiler, "(");
                }
                _output(compiler, _operator_spelling(expression->operator_kind));
                _emit_expression(compiler, expression->first, PRECEDENCE_UNARY);
                if (parent_precedence > PRECEDENCE_UNARY)
                {
                    _output(compiler, ")");
                }
                return;
            case expression_kind_t::increment:
                if (expression->postfix)
                {
                    _emit_expression(compiler, expression->first, PRECEDENCE_POSTFIX);
                    _output(compiler, _operator_spelling(expression->operator_kind));
                }
                else
                {
                    if (parent_precedence > PRECEDENCE_UNARY)
                    {
                        _output(compiler, "(");
                    }
                    _output(compiler, _operator_spelling(expression->operator_kind));
                    _emit_expression(compiler, expression->first, PRECEDENCE_UNARY);
                    if (parent_precedence > PRECEDENCE_UNARY)
                    {
                        _output(compiler, ")");
                    }
                }
                return;
            case expression_kind_t::binary:
            {
                type_t left = expression->first->type;
                type_t right = expression->second->type;
                bool matrix_product = expression->operator_kind == token_kind_t::star && (_is_matrix_type(left) || _is_matrix_type(right)) && left.kind != type_kind_t::scalar && right.kind != type_kind_t::scalar;
                if (matrix_product && !msl)
                {
                    _output(compiler, "mul(");
                    _emit_expression(compiler, expression->first, PRECEDENCE_ASSIGN);
                    _output(compiler, ", ");
                    _emit_expression(compiler, expression->second, PRECEDENCE_ASSIGN);
                    _output(compiler, ")");
                    return;
                }
                uint32_t precedence = _operator_precedence(expression->operator_kind);
                bool parenthesise = precedence < parent_precedence;
                if (parenthesise)
                {
                    _output(compiler, "(");
                }
                _emit_expression(compiler, expression->first, precedence);
                _output_format(compiler, " %s ", _operator_spelling(expression->operator_kind));
                _emit_expression(compiler, expression->second, precedence + 1);
                if (parenthesise)
                {
                    _output(compiler, ")");
                }
                return;
            }
            case expression_kind_t::assign:
            {
                bool parenthesise = PRECEDENCE_ASSIGN < parent_precedence;
                if (parenthesise)
                {
                    _output(compiler, "(");
                }
                _emit_expression(compiler, expression->first, PRECEDENCE_ASSIGN + 1);
                if (!msl && expression->operator_kind == token_kind_t::star_assign && _is_matrix_type(expression->first->type) && expression->second->type.kind != type_kind_t::scalar)
                {
                    // HLSL has no matrix "*="; spell it out as "a = mul(a, b)"
                    _output(compiler, " = mul(");
                    _emit_expression(compiler, expression->first, PRECEDENCE_ASSIGN);
                    _output(compiler, ", ");
                    _emit_expression(compiler, expression->second, PRECEDENCE_ASSIGN);
                    _output(compiler, ")");
                }
                else
                {
                    _output_format(compiler, " %s ", _operator_spelling(expression->operator_kind));
                    _emit_expression(compiler, expression->second, PRECEDENCE_ASSIGN);
                }
                if (parenthesise)
                {
                    _output(compiler, ")");
                }
                return;
            }
            case expression_kind_t::ternary:
            {
                bool parenthesise = PRECEDENCE_TERNARY < parent_precedence;
                if (parenthesise)
                {
                    _output(compiler, "(");
                }
                _emit_expression(compiler, expression->first, PRECEDENCE_TERNARY + 1);
                _output(compiler, " ? ");
                _emit_expression(compiler, expression->second, PRECEDENCE_TERNARY);
                _output(compiler, " : ");
                _emit_expression(compiler, expression->third, PRECEDENCE_TERNARY);
                if (parenthesise)
                {
                    _output(compiler, ")");
                }
                return;
            }
            case expression_kind_t::initializer_list:
                if (expression->arguments.length == 0)
                {
                    _emit_zero_initializer(compiler, expression->type);
                    return;
                }
                _output(compiler, "{");
                for (uint32_t element_index = 0; element_index < expression->arguments.length; element_index++)
                {
                    _output(compiler, element_index ? ", " : "");
                    _emit_expression(compiler, expression->arguments.data[element_index], PRECEDENCE_ASSIGN);
                }
                _output(compiler, "}");
                return;
            default:
                _output(compiler, "/* ? */");
                return;
            }
        }

        // ---- statements ------------------------------------------------------------

        static void _emit_statement(compiler_t *compiler, statement_t *statement);

        static void _emit_body(compiler_t *compiler, statement_t *body)
        {
            if (body->kind == statement_kind_t::block)
            {
                _emit_statement(compiler, body);
                return;
            }
            _output_indent(compiler);
            _output(compiler, "{\n");
            compiler->indent++;
            _emit_statement(compiler, body);
            compiler->indent--;
            _output_indent(compiler);
            _output(compiler, "}\n");
        }

        static void _emit_declaration(compiler_t *compiler, statement_t *statement)
        {
            if (statement->is_constant)
            {
                _output(compiler, "const ");
            }
            _emit_declarator(compiler, statement->declared_type, statement->name);
            _output(compiler, " = ");
            if (statement->expression)
            {
                _emit_expression(compiler, statement->expression, PRECEDENCE_ASSIGN);
            }
            else
            {
                _emit_zero_initializer(compiler, statement->declared_type);
            }
        }

        static void _emit_statement(compiler_t *compiler, statement_t *statement)
        {
            switch (statement->kind)
            {
            case statement_kind_t::block:
                _output_indent(compiler);
                _output(compiler, "{\n");
                compiler->indent++;
                for (uint32_t statement_index = 0; statement_index < statement->statements.length; statement_index++)
                {
                    _emit_statement(compiler, statement->statements.data[statement_index]);
                }
                compiler->indent--;
                _output_indent(compiler);
                _output(compiler, "}\n");
                return;
            case statement_kind_t::declaration:
                _output_indent(compiler);
                _emit_declaration(compiler, statement);
                _output(compiler, ";\n");
                return;
            case statement_kind_t::expression:
                _output_indent(compiler);
                _emit_expression(compiler, statement->expression, PRECEDENCE_ASSIGN);
                _output(compiler, ";\n");
                return;
            case statement_kind_t::if_statement:
                _output_indent(compiler);
                _output(compiler, "if (");
                _emit_expression(compiler, statement->condition, PRECEDENCE_ASSIGN);
                _output(compiler, ")\n");
                _emit_body(compiler, statement->body);
                if (statement->else_body)
                {
                    _output_indent(compiler);
                    if (statement->else_body->kind == statement_kind_t::if_statement)
                    {
                        _output(compiler, "else ");
                        // "else if": emit inline without the indent
                        uint32_t saved_length = compiler->output.length;
                        _emit_statement(compiler, statement->else_body);
                        // the nested if wrote its own indent right after "else "; remove those spaces
                        uint32_t indent_length = compiler->indent * 4;
                        if (compiler->output.length >= saved_length + indent_length)
                        {
                            memmove(compiler->output.data + saved_length, compiler->output.data + saved_length + indent_length, compiler->output.length - saved_length - indent_length);
                            compiler->output.length -= indent_length;
                        }
                    }
                    else
                    {
                        _output(compiler, "else\n");
                        _emit_body(compiler, statement->else_body);
                    }
                }
                return;
            case statement_kind_t::for_statement:
                _output_indent(compiler);
                _output(compiler, "for (");
                if (statement->initializer)
                {
                    if (statement->initializer->kind == statement_kind_t::declaration)
                    {
                        _emit_declaration(compiler, statement->initializer);
                    }
                    else
                    {
                        _emit_expression(compiler, statement->initializer->expression, PRECEDENCE_ASSIGN);
                    }
                }
                _output(compiler, "; ");
                if (statement->condition)
                {
                    _emit_expression(compiler, statement->condition, PRECEDENCE_ASSIGN);
                }
                _output(compiler, "; ");
                if (statement->step)
                {
                    _emit_expression(compiler, statement->step, PRECEDENCE_ASSIGN);
                }
                _output(compiler, ")\n");
                _emit_body(compiler, statement->body);
                return;
            case statement_kind_t::while_statement:
                _output_indent(compiler);
                _output(compiler, "while (");
                _emit_expression(compiler, statement->condition, PRECEDENCE_ASSIGN);
                _output(compiler, ")\n");
                _emit_body(compiler, statement->body);
                return;
            case statement_kind_t::do_statement:
                _output_indent(compiler);
                _output(compiler, "do\n");
                _emit_body(compiler, statement->body);
                _output_indent(compiler);
                _output(compiler, "while (");
                _emit_expression(compiler, statement->condition, PRECEDENCE_ASSIGN);
                _output(compiler, ");\n");
                return;
            case statement_kind_t::return_statement:
                _output_indent(compiler);
                if (statement->expression)
                {
                    _output(compiler, "return ");
                    _emit_expression(compiler, statement->expression, PRECEDENCE_ASSIGN);
                    _output(compiler, ";\n");
                }
                else
                {
                    _output(compiler, "return;\n");
                }
                return;
            case statement_kind_t::break_statement:
                _output_indent(compiler);
                _output(compiler, "break;\n");
                return;
            case statement_kind_t::continue_statement:
                _output_indent(compiler);
                _output(compiler, "continue;\n");
                return;
            case statement_kind_t::discard_statement:
                _output_indent(compiler);
                _output(compiler, _msl(compiler) ? "discard_fragment();\n" : "discard;\n");
                return;
            default:
                return;
            }
        }

        // ---- declarations ----------------------------------------------------------

        // A pad of 4 bytes: `_pad_<n>`, or `_<owner>_pad_<n>` beside an owner's name.
        static void _emit_pad(compiler_t *compiler, layout_target_t layout, string_t owner, uint32_t pad_index)
        {
            _output(compiler, layout == layout_target_t::cpp ? "float32_t _" : "float _");
            if (owner.length)
            {
                _output_string(compiler, owner);
                _output(compiler, "_");
            }
            _output_format(compiler, "pad_%u;\n", pad_index);
        }

        // Struct members with explicit padding so that the backend's natural layout lands
        // every member on its pyco base offset. `owner`, when it is not empty, is the name every member and pad is written
        // beside (HLSL cbuffers put members in the global namespace): `_emit_owned_name`.
        static void _emit_padded_members(compiler_t *compiler, struct_declaration_t *structure, layout_target_t layout, string_t owner)
        {
            uint32_t cursor = 0;
            uint32_t pad_index = 0;
            for (uint32_t member_index = 0; member_index < structure->members.length; member_index++)
            {
                member_t &member = structure->members.data[member_index];
                uint32_t size = 0;
                uint32_t alignment = 0;
                _natural_layout(layout, member.type, &size, &alignment);
                PYCO_ASSERT(member.offset >= cursor && member.offset % alignment == 0);
                while (cursor < member.offset)
                {
                    _output_indent(compiler);
                    _emit_pad(compiler, layout, owner, pad_index++);
                    cursor += 4;
                }
                _output_indent(compiler);
                if (layout == layout_target_t::cpp)
                {
                    type_t element = _type_element(member.type);
                    const char *cpp_type = nullptr;
                    uint32_t cpp_array = 0;
                    switch (element.kind)
                    {
                    case type_kind_t::scalar:
                        cpp_type = element.scalar == scalar_t::int32 ? "int32_t" : element.scalar == scalar_t::uint32 ? "uint32_t"
                                                                                                                      : "float32_t";
                        break;
                    case type_kind_t::vector:
                        if (element.scalar == scalar_t::float32)
                        {
                            cpp_type = element.rows == 2 ? "pyco::vector2_t" : element.rows == 3 ? "pyco::vector3_t"
                                                                                                 : "pyco::vector4_t";
                        }
                        else
                        {
                            cpp_type = element.scalar == scalar_t::int32 ? "int32_t" : "uint32_t";
                            cpp_array = element.rows;
                        }
                        break;
                    case type_kind_t::matrix:
                        cpp_type = "pyco::matrix4_t";
                        break;
                    default:
                        cpp_type = nullptr;
                        break;
                    }
                    if (cpp_type)
                    {
                        _output(compiler, cpp_type);
                    }
                    else
                    {
                        _output_string(compiler, element.structure->name);
                    }
                    _output(compiler, " ");
                    _output_string(compiler, member.name); // the C++ declarations are written beside no owner, the name as declared
                    if (member.type.array_count)
                    {
                        _output_format(compiler, "[%u]", member.type.array_count);
                    }
                    if (cpp_array)
                    {
                        _output_format(compiler, "[%u]", cpp_array);
                    }
                    _output(compiler, ";\n");
                }
                else
                {
                    bool flat = false;
                    PYCO_UNUSED(flat);
                    _emit_type(compiler, member.type);
                    _output(compiler, " ");
                    _emit_owned_name(compiler, owner, member.name);
                    if (member.type.array_count)
                    {
                        _output_format(compiler, "[%u]", member.type.array_count);
                    }
                    _output(compiler, ";\n");
                }
                cursor = member.offset + size;
            }
            while (cursor < structure->uniform_size)
            {
                _output_indent(compiler);
                _emit_pad(compiler, layout, owner, pad_index++);
                cursor += 4;
            }
        }

        static void _emit_struct(compiler_t *compiler, struct_declaration_t *structure)
        {
            _output(compiler, "struct ");
            _emit_name(compiler, structure->name);
            _output(compiler, "\n{\n");
            compiler->indent = 1;
            if (structure->used_in_uniform)
            {
                _emit_padded_members(compiler, structure, _msl(compiler) ? layout_target_t::msl : layout_target_t::hlsl, {});
            }
            else
            {
                for (uint32_t member_index = 0; member_index < structure->members.length; member_index++)
                {
                    member_t &member = structure->members.data[member_index];
                    _output_indent(compiler);
                    _emit_declarator(compiler, member.type, member.name);
                    _output(compiler, ";\n");
                }
            }
            compiler->indent = 0;
            _output(compiler, "};\n\n");
        }

        static void _emit_uniform_block(compiler_t *compiler, uniform_declaration_t *block)
        {
            if (_msl(compiler))
            {
                _output(compiler, "struct ");
                _emit_block_struct_name(compiler, block);
                _output(compiler, "\n{\n");
                compiler->indent = 1;
                _emit_padded_members(compiler, block->structure, layout_target_t::msl, {});
                compiler->indent = 0;
                _output(compiler, "};\n\n");
                return;
            }
            uint32_t space = _uniform_space(compiler);
            _output(compiler, "cbuffer ");
            _output_string(compiler, block->name);
            _output_format(compiler, " : register(b%u, space%u)\n{\n", block->slot, space);
            compiler->indent = 1;
            _emit_padded_members(compiler, block->structure, layout_target_t::hlsl, block->name);
            compiler->indent = 0;
            _output(compiler, "};\n\n");
        }

        static void _emit_parameters(compiler_t *compiler, function_t *function)
        {
            _output(compiler, "(");
            for (uint32_t parameter_index = 0; parameter_index < function->parameters.length; parameter_index++)
            {
                parameter_t &parameter = function->parameters.data[parameter_index];
                if (parameter_index)
                {
                    _output(compiler, ", ");
                }
                if (parameter.qualifier != parameter_qualifier_t::in)
                {
                    if (_msl(compiler))
                    {
                        _output(compiler, "thread ");
                        _emit_type(compiler, parameter.type);
                        _output(compiler, " &");
                        _emit_name(compiler, parameter.name);
                        continue;
                    }
                    _output(compiler, parameter.qualifier == parameter_qualifier_t::out ? "out " : "inout ");
                }
                _emit_declarator(compiler, parameter.type, parameter.name);
            }
            _emit_resource_parameters(compiler, function, function->parameters.length > 0);
            _output(compiler, ")");
        }

        static void _emit_function_signature(compiler_t *compiler, function_t *function)
        {
            if (_msl(compiler))
            {
                _output(compiler, "static ");
            }
            _emit_type(compiler, function->return_type);
            _output(compiler, " ");
            if (function->is_entry)
            {
                _output(compiler, "_");
            }
            _emit_name(compiler, function->name);
            _emit_parameters(compiler, function);
        }

        static void _emit_function(compiler_t *compiler, function_t *function)
        {
            _emit_function_signature(compiler, function);
            _output(compiler, "\n");
            compiler->indent = 0;
            _emit_statement(compiler, function->body);
            _output(compiler, "\n");
        }

        static void _emit_global_constant(compiler_t *compiler, variable_t *constant)
        {
            _output(compiler, _msl(compiler) ? "constant " : "static const ");
            _emit_declarator(compiler, constant->type, constant->name);
            _output(compiler, " = ");
            _emit_expression(compiler, constant->initializer, PRECEDENCE_ASSIGN);
            _output(compiler, ";\n");
        }

        // ---- entry point wrapper ---------------------------------------------------

        static bool _is_varying(const member_t &member) { return member.annotation == annotation_t::none; }
        static bool _is_flat(const member_t &member) { return member.type.scalar != scalar_t::float32; }

        static void _emit_stage_member_attribute(compiler_t *compiler, const member_t &member, uint32_t varying_index, bool input)
        {
            bool msl = _msl(compiler);
            switch (member.annotation)
            {
            case annotation_t::location:
                if (msl)
                {
                    _output_format(compiler, " [[attribute(%u)]]", member.annotation_index);
                }
                else
                {
                    _output_format(compiler, " : TEXCOORD%u", member.annotation_index);
                }
                return;
            case annotation_t::record_index:
                // pyco base's per-instance attribute (graphics binds the index buffer at RECORD_INDEX_VERTEX_BUFFER)
                if (msl)
                {
                    _output_format(compiler, " [[attribute(%u)]]", graphics::RECORD_INDEX_LOCATION);
                }
                else
                {
                    _output_format(compiler, " : TEXCOORD%u", graphics::RECORD_INDEX_LOCATION);
                }
                return;
            case annotation_t::position:
                _output(compiler, msl ? " [[position]]" : " : SV_Position");
                return;
            case annotation_t::target:
                if (msl)
                {
                    _output_format(compiler, " [[color(%u)]]", member.annotation_index);
                }
                else
                {
                    _output_format(compiler, " : SV_Target%u", member.annotation_index);
                }
                return;
            case annotation_t::vertex_id:
                _output(compiler, " : SV_VertexID");
                return;
            case annotation_t::instance_id:
                _output(compiler, " : SV_InstanceID");
                return;
            case annotation_t::front_facing:
                _output(compiler, " : SV_IsFrontFace");
                return;
            default:
                if (msl)
                {
                    _output_format(compiler, _is_flat(member) ? " [[user(locn%u)]] [[flat]]" : " [[user(locn%u)]]", varying_index);
                }
                else
                {
                    _output_format(compiler, " : TEXCOORD%u", varying_index);
                }
                return;
            }
            PYCO_UNUSED(input);
        }

        // MSL keeps system values out of [[stage_in]]; they become separate arguments.
        static bool _in_stage_struct(compiler_t *compiler, const member_t &member)
        {
            if (!_msl(compiler))
            {
                return true;
            }
            return member.annotation != annotation_t::vertex_id && member.annotation != annotation_t::instance_id && member.annotation != annotation_t::front_facing;
        }

        static uint32_t _emit_stage_struct(compiler_t *compiler, struct_declaration_t *structure, const char *suffix, bool input)
        {
            uint32_t emitted = 0;
            uint32_t varying_index = 0;
            for (uint32_t member_index = 0; member_index < structure->members.length; member_index++)
            {
                const member_t &member = structure->members.data[member_index];
                if (!_in_stage_struct(compiler, member))
                {
                    continue;
                }
                if (emitted == 0)
                {
                    _output(compiler, "struct _");
                    _output_string(compiler, compiler->entry->name);
                    _output_format(compiler, "%s\n{\n", suffix);
                }
                _output(compiler, "    ");
                if (!_msl(compiler) && _is_varying(member) && _is_flat(member))
                {
                    _output(compiler, "nointerpolation ");
                }
                _emit_declarator(compiler, member.type, member.name);
                _emit_stage_member_attribute(compiler, member, varying_index, input);
                _output(compiler, ";\n");
                if (_is_varying(member))
                {
                    varying_index++;
                }
                emitted++;
            }
            if (emitted)
            {
                _output(compiler, "};\n\n");
            }
            return emitted;
        }

        static void _emit_compute_entry(compiler_t *compiler)
        {
            function_t *entry = compiler->entry;
            bool msl = _msl(compiler);
            struct_declaration_t *input = entry->parameters.length ? entry->parameters.data[0].type.structure : nullptr;

            _emit_function(compiler, entry);

            if (msl)
            {
                _output(compiler, "kernel void ");
            }
            else
            {
                _output_format(compiler, "[numthreads(%u, %u, %u)]\n", entry->threadgroup_size[0], entry->threadgroup_size[1], entry->threadgroup_size[2]);
                _output(compiler, "void ");
            }
            _emit_name(compiler, entry->name);
            _output(compiler, "(");
            bool comma = false;
            bool wants[4] = {};
            if (input)
            {
                for (uint32_t member_index = 0; member_index < input->members.length; member_index++)
                {
                    const member_t &member = input->members.data[member_index];
                    wants[0] = wants[0] || member.annotation == annotation_t::global_id;
                    wants[1] = wants[1] || member.annotation == annotation_t::local_id;
                    wants[2] = wants[2] || member.annotation == annotation_t::group_id;
                    wants[3] = wants[3] || member.annotation == annotation_t::local_index;
                }
            }
            static const char *MSL_SYSTEM[] = {"uint3 _global_id [[thread_position_in_grid]]", "uint3 _local_id [[thread_position_in_threadgroup]]", "uint3 _group_id [[threadgroup_position_in_grid]]", "uint _local_index [[thread_index_in_threadgroup]]"};
            static const char *HLSL_SYSTEM[] = {"uint3 _global_id : SV_DispatchThreadID", "uint3 _local_id : SV_GroupThreadID", "uint3 _group_id : SV_GroupID", "uint _local_index : SV_GroupIndex"};
            for (uint32_t system_index = 0; system_index < 4; system_index++)
            {
                if (!wants[system_index])
                {
                    continue;
                }
                _output(compiler, comma ? ", " : "");
                _output(compiler, msl ? MSL_SYSTEM[system_index] : HLSL_SYSTEM[system_index]);
                comma = true;
            }
            _emit_entry_resource_parameters(compiler, entry, &comma);
            _output(compiler, ")\n{\n");
            compiler->indent = 1;
            if (msl)
            {
                for (uint32_t shared_index = 0; shared_index < entry->used_shared.length; shared_index++)
                {
                    shared_declaration_t *shared = entry->used_shared.data[shared_index];
                    _output_indent(compiler);
                    _output(compiler, "threadgroup ");
                    _emit_declarator(compiler, shared->type, shared->name);
                    _output(compiler, ";\n");
                }
            }
            if (input)
            {
                _output_indent(compiler);
                _emit_declarator(compiler, entry->parameters.data[0].type, string("_input"));
                _output(compiler, " = ");
                _emit_zero_initializer(compiler, entry->parameters.data[0].type);
                _output(compiler, ";\n");
                for (uint32_t member_index = 0; member_index < input->members.length; member_index++)
                {
                    const member_t &member = input->members.data[member_index];
                    _output_indent(compiler);
                    _output(compiler, "_input.");
                    _emit_name(compiler, member.name);
                    _output(compiler, " = ");
                    _output(compiler, member.annotation == annotation_t::global_id ? "_global_id" : member.annotation == annotation_t::local_id ? "_local_id"
                                                                                                : member.annotation == annotation_t::group_id   ? "_group_id"
                                                                                                                                                : "_local_index");
                    _output(compiler, ";\n");
                }
            }
            _output_indent(compiler);
            _output(compiler, "_");
            _emit_name(compiler, entry->name);
            _output(compiler, "(");
            if (input)
            {
                _output(compiler, "_input");
            }
            _emit_resource_arguments(compiler, entry, input != nullptr);
            _output(compiler, ");\n");
            compiler->indent = 0;
            _output(compiler, "}\n");
        }

        static void _emit_entry(compiler_t *compiler)
        {
            function_t *entry = compiler->entry;
            bool msl = _msl(compiler);
            bool vertex = compiler->stage == stage_t::vertex;
            if (compiler->stage == stage_t::compute)
            {
                _emit_compute_entry(compiler);
                return;
            }
            struct_declaration_t *input = entry->parameters.length ? entry->parameters.data[0].type.structure : nullptr;
            type_t output_type = entry->return_type;
            struct_declaration_t *output = output_type.kind == type_kind_t::structure ? output_type.structure : nullptr;

            uint32_t stage_in_members = input ? _emit_stage_struct(compiler, input, "_in_t", true) : 0;
            uint32_t stage_out_members = output ? _emit_stage_struct(compiler, output, "_out_t", false) : 0;
            if (!output && output_type.kind != type_kind_t::void_type && msl)
            {
                _output(compiler, "struct _");
                _output_string(compiler, entry->name);
                _output(compiler, "_out_t\n{\n    ");
                _emit_type(compiler, output_type);
                _output_format(compiler, " _target [[color(%u)]];\n};\n\n", entry->annotation_index);
                stage_out_members = 1;
            }

            // user function under its reserved name
            _emit_function(compiler, entry);

            // signature
            if (msl)
            {
                _output(compiler, vertex ? "vertex " : "fragment ");
                if (output_type.kind == type_kind_t::void_type)
                {
                    _output(compiler, "void");
                }
                else
                {
                    _output(compiler, "_");
                    _output_string(compiler, entry->name);
                    _output(compiler, "_out_t");
                }
            }
            else
            {
                if (output)
                {
                    _output(compiler, "_");
                    _output_string(compiler, entry->name);
                    _output(compiler, "_out_t");
                }
                else
                {
                    _emit_type(compiler, output_type);
                }
            }
            _output(compiler, " ");
            _emit_name(compiler, entry->name);
            _output(compiler, "(");
            bool comma = false;
            if (stage_in_members)
            {
                _output(compiler, "_");
                _output_string(compiler, entry->name);
                _output(compiler, msl ? "_in_t _stage_in [[stage_in]]" : "_in_t _stage_in");
                comma = true;
            }
            if (msl && input)
            {
                for (uint32_t member_index = 0; member_index < input->members.length; member_index++)
                {
                    const member_t &member = input->members.data[member_index];
                    if (_in_stage_struct(compiler, member))
                    {
                        continue;
                    }
                    _output(compiler, comma ? ", " : "");
                    // Metal's instance_id includes the base instance; pyco base's @instance_id is zero-based within the draw
                    const char *attribute = member.annotation == annotation_t::vertex_id ? "uint _vertex_id [[vertex_id]]" : member.annotation == annotation_t::instance_id ? "uint _instance_id [[instance_id]], uint _base_instance [[base_instance]]"
                                                                                                                                                                            : "bool _front_facing [[front_facing]]";
                    _output(compiler, attribute);
                    comma = true;
                }
            }
            _emit_entry_resource_parameters(compiler, entry, &comma);
            _output(compiler, ")");
            if (!msl && !output && output_type.kind != type_kind_t::void_type)
            {
                _output_format(compiler, " : SV_Target%u", entry->annotation_index);
            }
            _output(compiler, "\n{\n");
            compiler->indent = 1;

            // gather the input struct
            if (input)
            {
                _output_indent(compiler);
                _emit_declarator(compiler, entry->parameters.data[0].type, string("_input"));
                _output(compiler, " = ");
                _emit_zero_initializer(compiler, entry->parameters.data[0].type);
                _output(compiler, ";\n");
                for (uint32_t member_index = 0; member_index < input->members.length; member_index++)
                {
                    const member_t &member = input->members.data[member_index];
                    _output_indent(compiler);
                    _output(compiler, "_input.");
                    _emit_name(compiler, member.name);
                    _output(compiler, " = ");
                    if (_in_stage_struct(compiler, member))
                    {
                        _output(compiler, "_stage_in.");
                        _emit_name(compiler, member.name);
                    }
                    else
                    {
                        _output(compiler, member.annotation == annotation_t::vertex_id ? "_vertex_id" : member.annotation == annotation_t::instance_id ? "_instance_id - _base_instance"
                                                                                                                                                       : "_front_facing");
                    }
                    _output(compiler, ";\n");
                }
            }

            // call
            _output_indent(compiler);
            if (output_type.kind != type_kind_t::void_type)
            {
                _emit_declarator(compiler, output_type, string("_output"));
                _output(compiler, " = ");
            }
            _output(compiler, "_");
            _emit_name(compiler, entry->name);
            _output(compiler, "(");
            if (input)
            {
                _output(compiler, "_input");
            }
            _emit_resource_arguments(compiler, entry, input != nullptr);
            _output(compiler, ");\n");

            // scatter the output
            if (output)
            {
                _output_indent(compiler);
                _output(compiler, "_");
                _output_string(compiler, entry->name);
                _output(compiler, "_out_t _stage_out = ");
                if (msl)
                {
                    _output(compiler, "{}");
                }
                else
                {
                    _output(compiler, "(");
                    _output(compiler, "_");
                    _output_string(compiler, entry->name);
                    _output(compiler, "_out_t)0");
                }
                _output(compiler, ";\n");
                for (uint32_t member_index = 0; member_index < output->members.length; member_index++)
                {
                    const member_t &member = output->members.data[member_index];
                    _output_indent(compiler);
                    _output(compiler, "_stage_out.");
                    _emit_name(compiler, member.name);
                    _output(compiler, " = _output.");
                    _emit_name(compiler, member.name);
                    _output(compiler, ";\n");
                }
                _output_indent(compiler);
                _output(compiler, "return _stage_out;\n");
            }
            else if (output_type.kind != type_kind_t::void_type)
            {
                _output_indent(compiler);
                if (msl)
                {
                    _output(compiler, "_");
                    _output_string(compiler, entry->name);
                    _output(compiler, "_out_t _stage_out = {};\n");
                    _output_indent(compiler);
                    _output(compiler, "_stage_out._target = _output;\n");
                    _output_indent(compiler);
                    _output(compiler, "return _stage_out;\n");
                }
                else
                {
                    _output(compiler, "return _output;\n");
                }
            }
            compiler->indent = 0;
            _output(compiler, "}\n");
            PYCO_UNUSED(stage_out_members);
        }

        // ---- module ----------------------------------------------------------------

        // Backend functions for the intrinsics without a direct spelling on this target (the
        // checker recorded the uses, helper_t), ahead of everything that may call them.
        static void _emit_helpers(compiler_t *compiler)
        {
            bool msl = _msl(compiler);
            const uint8_t *used = compiler->used_helpers;
            static const char *VECTOR_SUFFIX[4] = {"", "2", "3", "4"};
            if (msl && used[(uint32_t)helper_t::atomic_compare_exchange] && compiler->stage == stage_t::compute)
            {
                // Metal only has the weak form; retry on spurious failure so the caller sees the value that was there.
                static const char *SPACES[] = {"device", "threadgroup"};
                static const char *SCALARS[] = {"uint", "int"};
                for (uint32_t space_index = 0; space_index < 2; space_index++)
                {
                    for (uint32_t scalar_index = 0; scalar_index < 2; scalar_index++)
                    {
                        _output_format(compiler, "static %s _atomic_compare_exchange(%s atomic_%s *target, %s compare, %s value)\n{\n    %s expected = compare;\n    while (!atomic_compare_exchange_weak_explicit(target, &expected, value, memory_order_relaxed, memory_order_relaxed) && expected == compare)\n    {\n    }\n    return expected;\n}\n\n", SCALARS[scalar_index], SPACES[space_index], SCALARS[scalar_index], SCALARS[scalar_index], SCALARS[scalar_index], SCALARS[scalar_index]);
                    }
                }
            }
            for (uint32_t rows = 1; rows <= 4; rows++)
            {
                uint8_t bit = (uint8_t)(1u << (rows - 1));
                const char *suffix = VECTOR_SUFFIX[rows - 1];
                if (msl && (used[(uint32_t)helper_t::firstbithigh] & bit))
                {
                    // HLSL's contract: the index of the highest set bit, all ones for 0 (Metal's clz says 32)
                    if (rows == 1)
                    {
                        _output(compiler, "static uint _firstbithigh(uint x)\n{\n    return x == 0u ? 0xffffffffu : 31u - clz(x);\n}\n\n");
                    }
                    else
                    {
                        _output_format(compiler, "static uint%s _firstbithigh(uint%s x)\n{\n    return select(uint%s(31u) - clz(x), uint%s(0xffffffffu), x == uint%s(0u));\n}\n\n", suffix, suffix, suffix, suffix, suffix);
                    }
                }
                if (msl && (used[(uint32_t)helper_t::firstbitlow] & bit))
                {
                    if (rows == 1)
                    {
                        _output(compiler, "static uint _firstbitlow(uint x)\n{\n    return x == 0u ? 0xffffffffu : ctz(x);\n}\n\n");
                    }
                    else
                    {
                        _output_format(compiler, "static uint%s _firstbitlow(uint%s x)\n{\n    return select(ctz(x), uint%s(0xffffffffu), x == uint%s(0u));\n}\n\n", suffix, suffix, suffix, suffix);
                    }
                }
                if (!msl && (used[(uint32_t)helper_t::frexp] & bit))
                {
                    // C's contract: an int exponent and a mantissa with the sign of x (HLSL's exponent is a float)
                    _output_format(compiler, "float%s _frexp(float%s x, out int%s exponent)\n{\n    float%s e;\n    float%s m = frexp(abs(x), e);\n    exponent = (int%s)e;\n    return (float%s)sign(x) * m;\n}\n\n", suffix, suffix, suffix, suffix, suffix, suffix, suffix);
                }
            }
            if (!msl)
            {
                // HLSL has f32tof16 / f16tof32 and nothing else; the unorm / snorm conversions round to nearest like Metal's
                static const struct
                {
                    helper_t helper;
                    const char *text;
                } PACKING[] = {
                    {helper_t::pack_half2x16, "uint _pack_half2x16(float2 v)\n{\n    return f32tof16(v.x) | (f32tof16(v.y) << 16);\n}\n\n"},
                    {helper_t::unpack_half2x16, "float2 _unpack_half2x16(uint p)\n{\n    return float2(f16tof32(p & 65535u), f16tof32(p >> 16));\n}\n\n"},
                    {helper_t::pack_unorm4x8, "uint _pack_unorm4x8(float4 v)\n{\n    uint4 s = (uint4)round(saturate(v) * 255.0);\n    return s.x | (s.y << 8) | (s.z << 16) | (s.w << 24);\n}\n\n"},
                    {helper_t::unpack_unorm4x8, "float4 _unpack_unorm4x8(uint p)\n{\n    return (float4)(uint4(p, p >> 8, p >> 16, p >> 24) & 255u) / 255.0;\n}\n\n"},
                    {helper_t::pack_snorm4x8, "uint _pack_snorm4x8(float4 v)\n{\n    int4 s = (int4)round(clamp(v, -1.0, 1.0) * 127.0);\n    return ((uint)s.x & 255u) | (((uint)s.y & 255u) << 8) | (((uint)s.z & 255u) << 16) | (((uint)s.w & 255u) << 24);\n}\n\n"},
                    {helper_t::unpack_snorm4x8, "float4 _unpack_snorm4x8(uint p)\n{\n    int4 s = (int4)uint4(p << 24, p << 16, p << 8, p) >> 24;\n    return clamp((float4)s / 127.0, -1.0, 1.0);\n}\n\n"},
                    {helper_t::pack_unorm2x16, "uint _pack_unorm2x16(float2 v)\n{\n    uint2 s = (uint2)round(saturate(v) * 65535.0);\n    return s.x | (s.y << 16);\n}\n\n"},
                    {helper_t::unpack_unorm2x16, "float2 _unpack_unorm2x16(uint p)\n{\n    return (float2)(uint2(p, p >> 16) & 65535u) / 65535.0;\n}\n\n"},
                    {helper_t::pack_snorm2x16, "uint _pack_snorm2x16(float2 v)\n{\n    int2 s = (int2)round(clamp(v, -1.0, 1.0) * 32767.0);\n    return ((uint)s.x & 65535u) | (((uint)s.y & 65535u) << 16);\n}\n\n"},
                    {helper_t::unpack_snorm2x16, "float2 _unpack_snorm2x16(uint p)\n{\n    int2 s = (int2)uint2(p << 16, p) >> 16;\n    return clamp((float2)s / 32767.0, -1.0, 1.0);\n}\n\n"},
                };
                for (uint32_t packing_index = 0; packing_index < PYCO_COUNT_OF(PACKING); packing_index++)
                {
                    if (used[(uint32_t)PACKING[packing_index].helper])
                    {
                        _output(compiler, PACKING[packing_index].text);
                    }
                }
            }
        }

        bool _emit(compiler_t *compiler, string_t *text)
        {
            module_t &module = compiler->module;
            function_t *entry = compiler->entry;
            bool msl = _msl(compiler);
            list_init(&compiler->output, compiler->allocator, 4096);
            compiler->output_too_large = false; // each entry point's text is its own
            compiler->output_not_held = false;
            compiler->indent = 0;

            // The name is the caller's bytes: its file name at the platform's separator, written through
            // the one `//` comment rule - before, a newline in it ended the comment and the rest was source.
            string_t name = {};
            string_from(compiler->name, strlen(compiler->name), &name); // past a string_t's bound, said, and no name written
            _output(compiler, "// generated by pyco-shaders from ");
            _output_comment(compiler, filesystem::path_file_name(name));
            _output_format(compiler, " (%s %s). Do not edit.\n", compiler->stage == stage_t::vertex ? "vertex" : compiler->stage == stage_t::fragment ? "fragment"
                                                                                                                                                      : "compute",
                           msl ? "MSL" : "HLSL");
            if (msl)
            {
                _output(compiler, "#include <metal_stdlib>\nusing namespace metal;\n\n");
            }
            else
            {
                _output(compiler, "#pragma pack_matrix(column_major)\n\n");
            }
            _emit_helpers(compiler);

            for (uint32_t struct_index = 0; struct_index < module.structures.length; struct_index++)
            {
                _emit_struct(compiler, module.structures.data[struct_index]);
            }

            for (uint32_t block_index = 0; block_index < entry->used_blocks.length; block_index++)
            {
                _emit_uniform_block(compiler, entry->used_blocks.data[block_index]);
            }

            if (!msl)
            {
                bool texture_kinds[4][4] = {}; // [texel row][dimension] used by this entry, for the _texture_size overloads
                for (uint32_t resource_index = 0; resource_index < entry->used_resources.length; resource_index++)
                {
                    resource_declaration_t *resource = entry->used_resources.data[resource_index];
                    _emit_type(compiler, resource->type);
                    _output(compiler, " ");
                    _emit_name(compiler, resource->name);
                    _emit_hlsl_register(compiler, resource);
                    _output(compiler, ";\n");
                    if (resource->kind == resource_kind_t::texture2d)
                    {
                        texture_kinds[_sampled_texture_row(resource->type)][(uint32_t)resource->type.dimension] = true;
                    }
                }
                for (uint32_t shared_index = 0; shared_index < entry->used_shared.length; shared_index++)
                {
                    shared_declaration_t *shared = entry->used_shared.data[shared_index];
                    _output(compiler, "groupshared ");
                    _emit_declarator(compiler, shared->type, shared->name);
                    _output(compiler, ";\n");
                }
                if (entry->used_resources.length || entry->used_shared.length)
                {
                    _output(compiler, "\n");
                }
                static const char *HLSL_TEXTURE_TYPES[4][4] = {{"Texture2D", "Texture2DArray", "TextureCube", "Texture3D"}, {"Texture2D<float>", "Texture2DArray<float>", "TextureCube<float>", "Texture3D<float>"}, {"Texture2D<int4>", "Texture2DArray<int4>", "TextureCube<int4>", "Texture3D<int4>"}, {"Texture2D<uint4>", "Texture2DArray<uint4>", "TextureCube<uint4>", "Texture3D<uint4>"}};
                for (uint32_t row_index = 0; row_index < 4; row_index++)
                {
                    for (uint32_t dimension_index = 0; dimension_index < 4; dimension_index++)
                    {
                        if (!texture_kinds[row_index][dimension_index])
                        {
                            continue;
                        }
                        bool three = dimension_index == (uint32_t)texture_dimension_t::two_d_array || dimension_index == (uint32_t)texture_dimension_t::three_d;
                        _output_format(compiler, "%s _texture_size(%s _texture)\n{\n    uint _width;\n    uint _height;\n%s    _texture.GetDimensions(_width, _height%s);\n    return %s(_width, _height%s);\n}\n\n", three ? "uint3" : "uint2", HLSL_TEXTURE_TYPES[row_index][dimension_index], three ? "    uint _depth;\n" : "", three ? ", _depth" : "", three ? "uint3" : "uint2", three ? ", _depth" : "");
                    }
                }
            }

            for (uint32_t constant_index = 0; constant_index < module.constants.length; constant_index++)
            {
                _emit_global_constant(compiler, module.constants.data[constant_index]);
            }
            if (module.constants.length)
            {
                _output(compiler, "\n");
            }

            // prototypes first so definition order never matters
            uint32_t reachable_helpers = 0;
            for (uint32_t function_index = 0; function_index < module.functions.length; function_index++)
            {
                function_t *function = module.functions.data[function_index];
                if (!function->reachable || function->is_entry)
                {
                    continue;
                }
                _emit_function_signature(compiler, function);
                _output(compiler, ";\n");
                reachable_helpers++;
            }
            if (reachable_helpers)
            {
                _output(compiler, "\n");
            }
            for (uint32_t function_index = 0; function_index < module.functions.length; function_index++)
            {
                function_t *function = module.functions.data[function_index];
                if (!function->reachable || function->is_entry)
                {
                    continue;
                }
                _emit_function(compiler, function);
            }

            _emit_entry(compiler);
            // The text is the list's characters, its length the emitter's own answer, with no terminator:
            // nothing reads it as a C string, and the result's copy ends its own. Before, a terminator was pushed unasked and
            // the entry took the list's length less one - a terminator refused cut the text's last character, and every
            // character refused made it 2^32 - 1.
            bool ok = compiler->error_count == 0; // a refusal and the bound are each said as an error
            if (ok)
            {
                *text = {compiler->output.data, compiler->output.length};
            }
            return ok;
        }

        // C++ declarations for every uniform block in the module (and the structs they
        // use), in declaration order, padded to the pyco base layout.
        void _emit_cpp_uniforms(compiler_t *compiler, list_t<char> *output)
        {
            list_t<char> saved = compiler->output;
            compiler->output = *output;
            module_t &module = compiler->module;
            for (uint32_t struct_index = 0; struct_index < module.structures.length; struct_index++)
            {
                struct_declaration_t *structure = module.structures.data[struct_index];
                if (!structure->used_in_uniform)
                {
                    continue;
                }
                _output(compiler, "struct ");
                _output_string(compiler, structure->name);
                _output(compiler, "\n{\n");
                compiler->indent = 1;
                _emit_padded_members(compiler, structure, layout_target_t::cpp, {});
                compiler->indent = 0;
                _output(compiler, "};\n");
                _output_format(compiler, "static_assert(sizeof(%.*s) == %u, \"%.*s: size differs from the shader layout\");\n", (int)structure->name.length, structure->name.data, structure->uniform_size, (int)structure->name.length, structure->name.data);
                for (uint32_t member_index = 0; member_index < structure->members.length; member_index++)
                {
                    member_t &member = structure->members.data[member_index];
                    _output_format(compiler, "static_assert(offsetof(%.*s, %.*s) == %u, \"%.*s::%.*s: offset differs from the shader layout\");\n", (int)structure->name.length, structure->name.data, (int)member.name.length, member.name.data, member.offset, (int)structure->name.length, structure->name.data, (int)member.name.length, member.name.data);
                }
                _output(compiler, "\n");
            }
            for (uint32_t block_index = 0; block_index < module.uniform_blocks.length; block_index++)
            {
                uniform_declaration_t *block = module.uniform_blocks.data[block_index];
                struct_declaration_t *structure = block->structure;
                if (!structure->uniform_size)
                {
                    continue;
                }
                _output(compiler, "struct ");
                _output_string(compiler, block->name);
                _output(compiler, "\n{\n");
                compiler->indent = 1;
                _emit_padded_members(compiler, structure, layout_target_t::cpp, {});
                compiler->indent = 0;
                _output(compiler, "};\n");
                _output_format(compiler, "static_assert(sizeof(%.*s) == %u, \"%.*s: size differs from the shader layout\");\n", (int)block->name.length, block->name.data, structure->uniform_size, (int)block->name.length, block->name.data);
                for (uint32_t member_index = 0; member_index < structure->members.length; member_index++)
                {
                    member_t &member = structure->members.data[member_index];
                    _output_format(compiler, "static_assert(offsetof(%.*s, %.*s) == %u, \"%.*s::%.*s: offset differs from the shader layout\");\n", (int)block->name.length, block->name.data, (int)member.name.length, member.name.data, member.offset, (int)block->name.length, block->name.data, (int)member.name.length, member.name.data);
                }
                _output_format(compiler, "constexpr uint32_t %.*s_SLOT = %u;\n\n", (int)block->name.length, block->name.data, block->slot);
            }
            *output = compiler->output;
            compiler->output = saved;
        }
    } // namespace shaders
} // namespace pyco
