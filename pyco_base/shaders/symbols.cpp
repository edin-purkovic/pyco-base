// symbols.cpp - what the compiler resolved, published for an editor.
//
// The compiler already knows which declaration every identifier in a file names - the checker
// resolved every one of them, and `_check_module` checks every function body rather than only
// what an entry point reaches. This file keeps that answer instead of throwing it away: one
// `symbol_t` per declared thing, and one `symbol_reference_t` per identifier occurrence, so a
// consumer asks about a *position* and never about a string.
//
// That distinction is the whole point. Matching a name against the reflection - which is what
// the editor's provider did before this - answers about a word in a comment, cannot tell two
// members named `position` apart, and knows nothing that is not a binding: no struct, no
// function, no parameter, no local.
//
// Nothing here runs unless `compiler_t::symbols` is on: the uses are one entry per identifier
// in the file, and only an editor wants them.

#include "internal.h"
#include <stdarg.h> // va_list: a parameter's text measured, then written
#include <stdio.h>  // vsnprintf
#include <stdlib.h> // qsort
#include <string.h> // memcpy

namespace pyco
{
    namespace shaders
    {
        // ---- recording -------------------------------------------------------------

        void _use(compiler_t *compiler, location_t location, uint32_t length, symbol_kind_t kind, const void *declaration, bool is_declaration)
        {
            if (!compiler->symbols || !length || !location.line || !declaration)
            {
                return;
            }
            use_t use = {};
            use.location = location;
            use.length = length;
            use.kind = kind;
            use.declaration = declaration;
            use.is_declaration = is_declaration;
            if (!list_push(&compiler->uses, use))
            {
                _compiler_not_held(compiler); // a use left out is an editor's answer missing: said, and the compile fails
            }
        }

        void _use_member(compiler_t *compiler, location_t location, uint32_t length, struct_declaration_t *structure, uint32_t member_index, bool is_declaration)
        {
            if (!compiler->symbols || !length || !location.line || !structure)
            {
                return;
            }
            use_t use = {};
            use.location = location;
            use.length = length;
            use.kind = symbol_kind_t::member;
            use.declaration = structure;
            use.member_index = member_index;
            use.is_declaration = is_declaration;
            if (!list_push(&compiler->uses, use))
            {
                _compiler_not_held(compiler); // a use left out is an editor's answer missing: said, and the compile fails
            }
        }

        // A `variable_t` is the *scope's* view of a thing that may be declared elsewhere: a
        // uniform block's member is the block's, a resource is its own declaration, threadgroup
        // memory is its own. The symbol is what the name stands for, not the scope entry.
        void _use_variable(compiler_t *compiler, location_t location, uint32_t length, variable_t *variable)
        {
            if (!compiler->symbols || !variable)
            {
                return;
            }
            switch (variable->kind)
            {
            case variable_kind_t::uniform_member:
                _use_member(compiler, location, length, variable->block ? variable->block->structure : nullptr, variable->member_index);
                return;
            case variable_kind_t::resource:
                _use(compiler, location, length, symbol_kind_t::resource, variable->resource);
                return;
            case variable_kind_t::shared:
                _use(compiler, location, length, symbol_kind_t::shared, variable->shared);
                return;
            case variable_kind_t::parameter:
                _use(compiler, location, length, symbol_kind_t::parameter, variable);
                return;
            case variable_kind_t::constant:
                _use(compiler, location, length, symbol_kind_t::constant, variable);
                return;
            default:
                _use(compiler, location, length, symbol_kind_t::variable, variable);
                return;
            }
        }

        // A swizzle is nobody's declaration - `.xy` is the language, not something the file
        // declares - but what it *is* cannot be read at the use: knowing that `velocity.xy` is a
        // float2 means finding the declaration of `velocity`, which is usually off screen. So the
        // components, the type they make and the type they are of are recorded, and the table
        // gives one symbol to each distinct combination rather than one per occurrence.
        void _use_swizzle(compiler_t *compiler, location_t location, string_t components, type_t result, type_t base)
        {
            if (!compiler->symbols || !components.length || !location.line)
            {
                return;
            }
            use_t use = {};
            use.location = location;
            use.length = components.length;
            use.kind = symbol_kind_t::swizzle;
            use.name = components.data;
            use.type = _type_name(compiler, result); // into the compiler's arena, which outlives the walk that publishes it
            use.owner = _type_name(compiler, base);
            if (!list_push(&compiler->uses, use))
            {
                _compiler_not_held(compiler); // a use left out is an editor's answer missing: said, and the compile fails
            }
        }

        void _use_intrinsic(compiler_t *compiler, location_t location, uint32_t length, uint32_t index)
        {
            uint32_t count = 0;
            const intrinsic_t *table = _intrinsic_table(&count);
            if (index >= count)
            {
                return;
            }
            // The table is static, so its entry is the identity a second use is matched against.
            _use(compiler, location, length, symbol_kind_t::intrinsic, table + index);
        }

        void _keep_variable(compiler_t *compiler, variable_t *variable)
        {
            if (compiler->symbols && !list_push(&compiler->variables, variable))
            {
                _compiler_not_held(compiler);
            }
        }

        // An intrinsic has no declaration to point at, so what it has to say about itself is the
        // shape of its family - the same shapes internal.h documents beside them. The switch has
        // no default on purpose: a family added without a line here is a compiler warning rather
        // than an intrinsic that hovers as nothing.
        static const char *_intrinsic_family_text(intrinsic_family_t family)
        {
            switch (family)
            {
            case intrinsic_family_t::unary_float:
                return "float -> float, per component";
            case intrinsic_family_t::unary_numeric:
                return "numeric -> the same, per component";
            case intrinsic_family_t::unary_uint:
                return "uint -> uint, per component";
            case intrinsic_family_t::binary_float:
                return "float, float -> float";
            case intrinsic_family_t::binary_numeric:
                return "numeric, numeric -> the same";
            case intrinsic_family_t::clamp:
                return "value, minimum, maximum -> the value's type";
            case intrinsic_family_t::lerp:
                return "float, float, t -> float";
            case intrinsic_family_t::smoothstep:
                return "edge, edge, float -> float";
            case intrinsic_family_t::step:
                return "edge, float -> float";
            case intrinsic_family_t::mad:
                return "float, float, float -> float";
            case intrinsic_family_t::dot:
                return "vector, vector -> float";
            case intrinsic_family_t::cross:
                return "float3, float3 -> float3";
            case intrinsic_family_t::length:
                return "vector -> float";
            case intrinsic_family_t::distance:
                return "vector, vector -> float";
            case intrinsic_family_t::normalize:
                return "vector -> the same";
            case intrinsic_family_t::reflect:
                return "incident, normal -> vector";
            case intrinsic_family_t::refract:
                return "incident, normal, eta -> vector";
            case intrinsic_family_t::transpose:
                return "matrix -> matrix";
            case intrinsic_family_t::determinant:
                return "matrix -> float";
            case intrinsic_family_t::any_all:
                return "bool vector -> bool";
            case intrinsic_family_t::is_nan_inf:
                return "float -> bool, per component";
            case intrinsic_family_t::as_float:
                return "int / uint -> float, the bits unchanged";
            case intrinsic_family_t::as_int:
                return "float / uint -> int, the bits unchanged";
            case intrinsic_family_t::as_uint:
                return "float / int -> uint, the bits unchanged";
            case intrinsic_family_t::sample:
                return "texture, sampler, coordinate -> float4 (fragment only)";
            case intrinsic_family_t::sample_level:
                return "texture, sampler, coordinate, level -> float4";
            case intrinsic_family_t::sample_compare:
                return "depth texture, sampler, coordinate, reference -> float";
            case intrinsic_family_t::sample_bias:
                return "texture, sampler, coordinate, bias -> float4 (fragment only)";
            case intrinsic_family_t::sample_grad:
                return "texture, sampler, coordinate, ddx, ddy -> float4";
            case intrinsic_family_t::gather:
                return "texture, sampler, coordinate [, component] -> float4";
            case intrinsic_family_t::texture_size:
                return "texture -> uint2";
            case intrinsic_family_t::derivative:
                return "float -> float (fragment only)";
            case intrinsic_family_t::load:
                return "storage texture, texel -> the texel type";
            case intrinsic_family_t::store:
                return "readwrite storage texture, texel, value -> void (compute only)";
            case intrinsic_family_t::barrier:
                return "-> void (compute only)";
            case intrinsic_family_t::atomic:
                return "target, value [, original] -> void (compute only)";
            case intrinsic_family_t::atomic_compare_exchange:
                return "target, compare, value [, original] -> void (compute only)";
            case intrinsic_family_t::float_to_half:
                return "float -> uint, the half in the low 16 bits";
            case intrinsic_family_t::half_to_float:
                return "uint -> float";
            case intrinsic_family_t::pack:
                return "float vector -> uint";
            case intrinsic_family_t::unpack:
                return "uint -> float vector";
            case intrinsic_family_t::ldexp:
                return "float, int -> float";
            case intrinsic_family_t::frexp:
                return "float, out int -> float";
            case intrinsic_family_t::modf:
                return "float, out float -> float";
            case intrinsic_family_t::sincos:
                return "float, out float, out float -> void";
            }
            return "intrinsic";
        }

        // ---- the published table ----------------------------------------------------

        struct _builder_t
        {
            compiler_t *compiler;
            arena_t *arena; // the program's: everything published outlives the compiler
            list_t<symbol_t> symbols;
            list_t<symbol_reference_t> references;
            list_t<const void *> intrinsics; // the table entries already given a symbol
            list_t<uint32_t> intrinsic_symbols;
            list_t<uint32_t> swizzles; // and the symbols the swizzles already have, matched by their three strings
            // **A room refused anywhere**: the table is whole or not handed out - a symbol left out shifts
            // every index after it, and a use then names another's symbol, silently.
            bool refused;
        };

        // A string into the program's arena; refused, the builder is marked and "" stands in, so nothing is written
        // through a null room and the table, which is then not handed out, can go on to its end. The length is bounded by
        // the text's own (1 MiB), so `length + 1` is no sum that can wrap.
        static const char *_publish(_builder_t *builder, string_t text)
        {
            char *copy = (char *)arena_allocate(builder->arena, (size_t)text.length + 1, 1);
            if (!copy)
            {
                builder->refused = true;
                return "";
            }
            if (text.length)
            {
                memcpy(copy, text.data, text.length);
            }
            copy[text.length] = 0;
            return copy;
        }

        // A formatted string into the program's arena at its own length - measured, then written - so a parameter with a
        // long name is published whole, never cut at a buffer.
        static const char *_publish_format(_builder_t *builder, const char *format, ...)
        {
            va_list arguments;
            va_start(arguments, format);
            int measured = vsnprintf(nullptr, 0, format, arguments);
            va_end(arguments);
            if (measured < 0)
            {
                builder->refused = true; // an encoding error: no format here can make one
                return "";
            }
            char *copy = (char *)arena_allocate(builder->arena, (size_t)measured + 1, 1);
            if (!copy)
            {
                builder->refused = true;
                return "";
            }
            va_start(arguments, format);
            vsnprintf(copy, (size_t)measured + 1, format, arguments);
            va_end(arguments);
            return copy;
        }

        // An array of `count` pointers in the program's arena; refused, the builder is marked and null is answered.
        static const char **_publish_array(_builder_t *builder, uint32_t count)
        {
            const char **array = (const char **)arena_allocate(builder->arena, sizeof(const char *) * (size_t)count);
            builder->refused = builder->refused || !array;
            return array;
        }

        static const char *_publish_type(_builder_t *builder, type_t type)
        {
            return _publish(builder, string(_type_name(builder->compiler, type)));
        }

        // Every symbol is added here, and the index it is given is the index **plus one** that
        // the declaration remembers: a declaration is zeroed when it is made, so 0 has to mean
        // "no symbol" rather than "the first one".
        //
        // **Refused, it answers 0**, the builder marked: never the length, which a refused push left at the previous symbol's
        // index + 1, so the declaration named its neighbour - or 0 for the first, and `data[symbol - 1]` then read index
        // 2^32 - 1.
        static uint32_t _add(_builder_t *builder, const symbol_t &symbol)
        {
            if (!list_push(&builder->symbols, symbol))
            {
                builder->refused = true;
                return 0;
            }
            return builder->symbols.length; // index + 1
        }

        static void _add_members(_builder_t *builder, struct_declaration_t *structure, const char *owner, bool laid_out)
        {
            structure->first_member_symbol = builder->symbols.length + 1;
            for (uint32_t member_index = 0; member_index < structure->members.length; member_index++)
            {
                const member_t &member = structure->members.data[member_index];
                symbol_t symbol = {};
                symbol.kind = symbol_kind_t::member;
                symbol.name = _publish(builder, member.name);
                symbol.type = _publish_type(builder, member.type);
                symbol.owner = owner;
                symbol.offset = member.offset;
                symbol.size = member.size;
                symbol.has_offset = laid_out;
                symbol.line = member.name_location.line;
                symbol.column = member.name_location.column;
                _add(builder, symbol);
            }
        }

        static void _add_function(_builder_t *builder, function_t *function)
        {
            symbol_t symbol = {};
            symbol.kind = symbol_kind_t::function;
            symbol.name = _publish(builder, function->name);
            symbol.type = _publish_type(builder, function->return_type);
            symbol.parameter_count = function->parameters.length;
            symbol.line = function->name_location.line;
            symbol.column = function->name_location.column;
            const char **parameters = function->parameters.length ? _publish_array(builder, function->parameters.length) : nullptr;
            for (uint32_t parameter_index = 0; parameters && parameter_index < function->parameters.length; parameter_index++)
            {
                const parameter_t &parameter = function->parameters.data[parameter_index];
                const char *qualifier = parameter.qualifier == parameter_qualifier_t::inout ? "inout " : (parameter.qualifier == parameter_qualifier_t::out ? "out " : "");
                parameters[parameter_index] = _publish_format(builder, "%s%s %.*s", qualifier, _type_name(builder->compiler, parameter.type), (int)parameter.name.length, parameter.name.data);
            }
            symbol.parameters = parameters;
            function->symbol = _add(builder, symbol);

            // The parameters as symbols of their own, so a hover over one inside the body has
            // something to say and the reference at its declaration has somewhere to point.
            for (uint32_t parameter_index = 0; parameter_index < function->parameters.length; parameter_index++)
            {
                parameter_t &parameter = function->parameters.data[parameter_index];
                symbol_t entry = {};
                entry.kind = symbol_kind_t::parameter;
                entry.name = _publish(builder, parameter.name);
                entry.type = _publish_type(builder, parameter.type);
                entry.owner = function->symbol ? builder->symbols.data[function->symbol - 1].name : nullptr; // 0: its own push refused
                entry.line = parameter.name_location.line;
                entry.column = parameter.name_location.column;
                uint32_t given = _add(builder, entry);
                if (parameter.variable)
                {
                    parameter.variable->symbol = given;
                }
            }
        }

        static void _add_declarations(_builder_t *builder)
        {
            module_t &module = builder->compiler->module;
            for (uint32_t index = 0; index < module.structures.length; index++)
            {
                struct_declaration_t *structure = module.structures.data[index];
                symbol_t symbol = {};
                symbol.kind = symbol_kind_t::structure;
                symbol.name = _publish(builder, structure->name);
                symbol.type = symbol.name;
                symbol.parameter_count = structure->members.length;
                symbol.size = structure->uniform_size;
                symbol.line = structure->name_location.line;
                symbol.column = structure->name_location.column;
                structure->symbol = _add(builder, symbol);
                _add_members(builder, structure, symbol.name, structure->used_in_uniform);
            }
            for (uint32_t index = 0; index < module.uniform_blocks.length; index++)
            {
                uniform_declaration_t *block = module.uniform_blocks.data[index];
                symbol_t symbol = {};
                symbol.kind = symbol_kind_t::uniform_block;
                symbol.name = _publish(builder, block->name);
                symbol.type = symbol.name;
                symbol.slot = block->slot;
                symbol.has_slot = true;
                symbol.parameter_count = block->structure ? block->structure->members.length : 0;
                symbol.size = block->structure ? block->structure->uniform_size : 0;
                symbol.line = block->name_location.line;
                symbol.column = block->name_location.column;
                block->symbol = _add(builder, symbol);
                if (block->structure)
                {
                    // The block's struct is synthesised and is in no module table, so its members
                    // are published here - owned by the block, which is what a person sees.
                    block->structure->symbol = block->symbol;
                    _add_members(builder, block->structure, symbol.name, true);
                }
            }
            for (uint32_t index = 0; index < module.resources.length; index++)
            {
                resource_declaration_t *resource = module.resources.data[index];
                symbol_t symbol = {};
                symbol.kind = symbol_kind_t::resource;
                symbol.name = _publish(builder, resource->name);
                symbol.type = _publish_type(builder, resource->type);
                symbol.slot = resource->slot;
                symbol.has_slot = true;
                symbol.line = resource->name_location.line;
                symbol.column = resource->name_location.column;
                resource->symbol = _add(builder, symbol);
            }
            for (uint32_t index = 0; index < module.shared.length; index++)
            {
                shared_declaration_t *shared = module.shared.data[index];
                symbol_t symbol = {};
                symbol.kind = symbol_kind_t::shared;
                symbol.name = _publish(builder, shared->name);
                symbol.type = _publish_type(builder, shared->type);
                symbol.line = shared->name_location.line;
                symbol.column = shared->name_location.column;
                shared->symbol = _add(builder, symbol);
            }
            for (uint32_t index = 0; index < module.constants.length; index++)
            {
                variable_t *constant = module.constants.data[index];
                symbol_t symbol = {};
                symbol.kind = symbol_kind_t::constant;
                symbol.name = _publish(builder, constant->name);
                symbol.type = _publish_type(builder, constant->type);
                symbol.line = constant->name_location.line;
                symbol.column = constant->name_location.column;
                constant->symbol = _add(builder, symbol);
            }
            for (uint32_t index = 0; index < module.functions.length; index++)
            {
                _add_function(builder, module.functions.data[index]);
            }
            for (uint32_t index = 0; index < builder->compiler->variables.length; index++)
            {
                variable_t *variable = builder->compiler->variables.data[index];
                if (variable->symbol)
                {
                    continue; // a parameter, published with its function
                }
                symbol_t symbol = {};
                symbol.kind = symbol_kind_t::variable;
                symbol.name = _publish(builder, variable->name);
                symbol.type = _publish_type(builder, variable->type);
                symbol.owner = variable->function && variable->function->symbol ? builder->symbols.data[variable->function->symbol - 1].name : nullptr;
                symbol.line = variable->name_location.line;
                symbol.column = variable->name_location.column;
                variable->symbol = _add(builder, symbol);
            }
        }

        // One intrinsic symbol per intrinsic actually used: there are hundreds in the table and
        // a file uses a dozen, and an unused one is not part of this file's answer.
        static uint32_t _intrinsic_symbol(_builder_t *builder, const void *entry)
        {
            for (uint32_t index = 0; index < builder->intrinsics.length; index++)
            {
                if (builder->intrinsics.data[index] == entry)
                {
                    return builder->intrinsic_symbols.data[index];
                }
            }
            const intrinsic_t *intrinsic = (const intrinsic_t *)entry;
            symbol_t symbol = {};
            symbol.kind = symbol_kind_t::intrinsic;
            symbol.name = _publish(builder, string(intrinsic->name));
            // The family reads "what it takes -> what it gives", which is the same two halves a
            // function has: the arguments become the parameters and the rest is the return, so an
            // intrinsic hovers and helps with a signature exactly as a function does. The split
            // respects brackets, because an optional argument is written "[, original]".
            string_t shape = string(_intrinsic_family_text(intrinsic->family));
            uint32_t arrow = shape.length;
            for (uint32_t at = 0; at + 3 < shape.length; at++)
            {
                if (shape.data[at] == ' ' && shape.data[at + 1] == '-' && shape.data[at + 2] == '>' && shape.data[at + 3] == ' ')
                {
                    arrow = at;
                    break;
                }
            }
            symbol.type = arrow < shape.length ? _publish(builder, {shape.data + arrow + 4, shape.length - arrow - 4}) : _publish(builder, shape);
            const char *parameters[8];
            uint32_t parameter_count = 0;
            uint32_t begin = 0;
            uint32_t brackets = 0;
            for (uint32_t at = 0; at <= arrow && parameter_count < PYCO_COUNT_OF(parameters); at++)
            {
                brackets += at < arrow && shape.data[at] == '[' ? 1 : 0;
                brackets -= at < arrow && shape.data[at] == ']' && brackets ? 1 : 0;
                bool split = at == arrow || (shape.data[at] == ',' && !brackets);
                if (!split)
                {
                    continue;
                }
                while (begin < at && shape.data[begin] == ' ')
                {
                    begin++;
                }
                if (at > begin)
                {
                    parameters[parameter_count++] = _publish(builder, {shape.data + begin, at - begin});
                }
                begin = at + 1;
            }
            const char **published = parameter_count ? _publish_array(builder, parameter_count) : nullptr;
            if (published)
            {
                memcpy(published, parameters, sizeof(const char *) * parameter_count);
                symbol.parameters = published;
                symbol.parameter_count = parameter_count;
            }
            uint32_t given = _add(builder, symbol);
            // **The pair, or neither**: a cache whose two lists are out of step answers a later intrinsic
            // with another's symbol. One refused, the builder is marked - the table is not handed out - and the pair is
            // cut back to step.
            if (given)
            {
                bool entry_kept = list_push(&builder->intrinsics, entry);
                bool symbol_kept = entry_kept && list_push(&builder->intrinsic_symbols, given);
                if (!symbol_kept)
                {
                    builder->refused = true;
                    builder->intrinsics.length = builder->intrinsic_symbols.length;
                }
            }
            return given;
        }

        // One symbol per distinct (components, type, of what), which is a handful in any file:
        // `.xyz` of a float4 says the same thing wherever it is written.
        static uint32_t _swizzle_symbol(_builder_t *builder, const use_t &use)
        {
            for (uint32_t index = 0; index < builder->swizzles.length; index++)
            {
                const symbol_t &existing = builder->symbols.data[builder->swizzles.data[index] - 1];
                bool same = strlen(existing.name) == use.length && memcmp(existing.name, use.name, use.length) == 0 && strcmp(existing.type, use.type) == 0 && strcmp(existing.owner, use.owner) == 0;
                if (same)
                {
                    return builder->swizzles.data[index];
                }
            }
            symbol_t symbol = {};
            symbol.kind = symbol_kind_t::swizzle;
            symbol.name = _publish(builder, {use.name, use.length});
            symbol.type = _publish(builder, string(use.type));
            symbol.owner = _publish(builder, string(use.owner));
            symbol.parameter_count = use.length; // the components, which is what makes it plural
            uint32_t given = _add(builder, symbol);
            if (given && !list_push(&builder->swizzles, given))
            {
                builder->refused = true;
            }
            return given;
        }

        static uint32_t _symbol_of(_builder_t *builder, const use_t &use)
        {
            switch (use.kind)
            {
            case symbol_kind_t::structure:
                return ((const struct_declaration_t *)use.declaration)->symbol;
            case symbol_kind_t::member:
            {
                const struct_declaration_t *structure = (const struct_declaration_t *)use.declaration;
                return structure->first_member_symbol ? structure->first_member_symbol + use.member_index : 0;
            }
            case symbol_kind_t::uniform_block:
                return ((const uniform_declaration_t *)use.declaration)->symbol;
            case symbol_kind_t::resource:
                return ((const resource_declaration_t *)use.declaration)->symbol;
            case symbol_kind_t::shared:
                return ((const shared_declaration_t *)use.declaration)->symbol;
            case symbol_kind_t::function:
                return ((const function_t *)use.declaration)->symbol;
            case symbol_kind_t::parameter:
            case symbol_kind_t::variable:
            case symbol_kind_t::constant:
                return ((const variable_t *)use.declaration)->symbol;
            case symbol_kind_t::intrinsic:
                return _intrinsic_symbol(builder, use.declaration);
            case symbol_kind_t::swizzle:
                return _swizzle_symbol(builder, use);
            default:
                return 0;
            }
        }

        static int _compare_references(const void *first, const void *second)
        {
            const symbol_reference_t *left = (const symbol_reference_t *)first;
            const symbol_reference_t *right = (const symbol_reference_t *)second;
            if (left->line != right->line)
            {
                return left->line < right->line ? -1 : 1;
            }
            if (left->column != right->column)
            {
                return left->column < right->column ? -1 : 1;
            }
            return 0;
        }

        symbols_t _build_symbols(compiler_t *compiler, arena_t *arena, bool *held)
        {
            *held = true;
            symbols_t published = {};
            if (!compiler->symbols || compiler->not_held)
            {
                return published; // nothing is published from a module that was not held whole
            }
            _builder_t builder = {};
            builder.compiler = compiler;
            builder.arena = arena;
            list_init(&builder.symbols, compiler->allocator, 128);
            list_init(&builder.references, compiler->allocator, 256);
            list_init(&builder.intrinsics, compiler->allocator, 16);
            list_init(&builder.intrinsic_symbols, compiler->allocator, 16);
            list_init(&builder.swizzles, compiler->allocator, 16);
            _add_declarations(&builder);

            // A declaration is an occurrence of itself: hovering a name where it is declared is
            // the same question as hovering it where it is used, and a go to definition from
            // there lands where it already is rather than nowhere.
            for (uint32_t index = 0; index < builder.symbols.length; index++)
            {
                const symbol_t &symbol = builder.symbols.data[index];
                if (!symbol.line || !symbol.name)
                {
                    continue;
                }
                symbol_reference_t reference = {};
                reference.line = symbol.line;
                reference.column = symbol.column;
                reference.length = (uint32_t)strlen(symbol.name);
                reference.symbol = index;
                reference.declaration = true;
                builder.refused = !list_push(&builder.references, reference) || builder.refused;
            }
            for (uint32_t index = 0; index < compiler->uses.length; index++)
            {
                const use_t &use = compiler->uses.data[index];
                uint32_t symbol = _symbol_of(&builder, use);
                if (!symbol)
                {
                    continue; // a declaration the compile never got far enough to publish - or one whose own push was refused, which has
                              // marked the builder already, so this table is not handed out
                }
                symbol_reference_t reference = {};
                reference.line = use.location.line;
                reference.column = use.location.column;
                reference.length = use.length;
                reference.symbol = symbol - 1;
                reference.declaration = use.is_declaration;
                builder.refused = !list_push(&builder.references, reference) || builder.refused;
            }
            qsort(builder.references.data, builder.references.length, sizeof(symbol_reference_t), _compare_references);

            // The same identifier can be recorded twice - a type name the parser resolved and
            // then the declaration it belongs to - and two references at one position would make
            // the search's answer depend on which it landed on.
            uint32_t kept = 0;
            for (uint32_t index = 0; index < builder.references.length; index++)
            {
                if (kept && _compare_references(&builder.references.data[kept - 1], &builder.references.data[index]) == 0)
                {
                    continue;
                }
                builder.references.data[kept++] = builder.references.data[index];
            }
            builder.references.length = kept;

            symbol_t *symbols = builder.symbols.length ? (symbol_t *)arena_allocate(arena, sizeof(symbol_t) * builder.symbols.length) : nullptr;
            symbol_reference_t *references = builder.references.length ? (symbol_reference_t *)arena_allocate(arena, sizeof(symbol_reference_t) * builder.references.length) : nullptr;
            builder.refused = builder.refused || (builder.symbols.length && !symbols) || (builder.references.length && !references);
            // The checker's own rooms the build reaches count too: a type's spelling (`_type_name`) refused marks the compiler
            // not held and answers "", which the builder would otherwise publish as the type.
            if (builder.refused || compiler->not_held)
            {
                // **Whole or not handed out**: a table a row short, or a symbol another's, is never
                // published. The rooms it had stay in the program's arena until the program goes - bounded by the table.
                *held = false;
                return {};
            }
            if (symbols)
            {
                memcpy(symbols, builder.symbols.data, sizeof(symbol_t) * builder.symbols.length);
                published.symbols = symbols;
                published.symbol_count = builder.symbols.length;
            }
            if (references)
            {
                memcpy(references, builder.references.data, sizeof(symbol_reference_t) * builder.references.length);
                published.references = references;
                published.reference_count = builder.references.length;
            }
            return published;
        }

        const symbol_reference_t *reference_at(const symbols_t &symbols, uint32_t line, uint32_t column)
        {
            uint32_t low = 0;
            uint32_t high = symbols.reference_count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                const symbol_reference_t &reference = symbols.references[middle];
                if (reference.line < line || (reference.line == line && reference.column + reference.length <= column))
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            if (low >= symbols.reference_count)
            {
                return nullptr;
            }
            const symbol_reference_t &reference = symbols.references[low];
            bool covers = reference.line == line && column >= reference.column && column < reference.column + reference.length;
            return covers && reference.symbol < symbols.symbol_count ? &reference : nullptr;
        }
    } // namespace shaders
} // namespace pyco
