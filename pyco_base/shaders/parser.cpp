// parser.cpp - tokens to AST. Recursive descent; stops at the first error.

#include "internal.h"

namespace pyco
{
    namespace shaders
    {
        struct parser_t
        {
            compiler_t *compiler;
            bool failed;
            uint32_t depth; // nesting, bounded by _enter / _leave: see below
        };

        static token_t *_peek(parser_t *parser, uint32_t offset = 0)
        {
            uint32_t index = parser->compiler->token_index + offset;
            if (index >= parser->compiler->tokens.length)
            {
                index = parser->compiler->tokens.length - 1;
            }
            return &parser->compiler->tokens.data[index];
        }

        static token_t *_advance(parser_t *parser)
        {
            token_t *token = _peek(parser);
            if (parser->compiler->token_index + 1 < parser->compiler->tokens.length)
            {
                parser->compiler->token_index++;
            }
            return token;
        }

        static bool _at(parser_t *parser, token_kind_t kind) { return _peek(parser)->kind == kind; }

        static bool _at_word(parser_t *parser, const char *word)
        {
            token_t *token = _peek(parser);
            return token->kind == token_kind_t::identifier && string_equals(token->text, string(word));
        }

        static bool _accept(parser_t *parser, token_kind_t kind)
        {
            if (_at(parser, kind))
            {
                _advance(parser);
                return true;
            }
            return false;
        }

        static bool _accept_word(parser_t *parser, const char *word)
        {
            if (_at_word(parser, word))
            {
                _advance(parser);
                return true;
            }
            return false;
        }

        static void _fail(parser_t *parser, const char *expected)
        {
            if (parser->failed)
            {
                return;
            }
            parser->failed = true;
            token_t *token = _peek(parser);
            _error(parser->compiler, token->location, "expected %s, found '%.*s'", expected, (int)token->text.length, token->text.data);
        }

        // A refused allocation: said once by the compiler, and the parse fails as it does for an error.
        static bool _parse_not_held(parser_t *parser)
        {
            _compiler_not_held(parser->compiler);
            parser->failed = true;
            return false;
        }

        static void _fail_at(parser_t *parser, location_t location, const char *message)
        {
            if (parser->failed)
            {
                return;
            }
            parser->failed = true;
            _error(parser->compiler, location, "%s", message);
        }

        // Recursive descent has no bound of its own, and the input is a file. Nested
        // parentheses, unary operators or blocks recursed until the stack ran out - a SIGSEGV
        // with no diagnostic, measured at ~16000 on the main thread's 8 MB stack and far lower
        // on a jobs worker, whose stack is a fraction of that. shaders::compile is a runtime
        // API on the hot-reload path and does run on workers, so a generated or malformed
        // shader could take the application down. Every other malformed input here produces a
        // diagnostic; these now do too.
        //
        // **One count on every edge that closes a recursion**: a prefix operator,
        // `(`, `[` and a call's arguments at _parse_unary; a statement; an initializer list; the
        // arms of `?:` and an assignment's right side, which recurse through no _parse_unary of
        // their own. The tree is counted apart, by the height each node stores when it is made
        // (_new_expression, _finish_statement): a left chain - `1+1+...`, `a.x.x...` - is built
        // by a loop at one level of descent, yet every walk of it descends a level per link.
        //
        // Callers pair _enter with _leave on every path, which is why the guarded functions
        // are thin wrappers around an _inner with a single return: no destructors here to do
        // it automatically.
        static bool _enter(parser_t *parser)
        {
            if (parser->depth >= MAXIMUM_NESTING_DEPTH)
            {
                _fail_at(parser, _peek(parser)->location, "nested too deeply");
                return false;
            }
            parser->depth++;
            return true;
        }

        static void _leave(parser_t *parser) { parser->depth--; }

        static bool _expect(parser_t *parser, token_kind_t kind, const char *expected)
        {
            if (_accept(parser, kind))
            {
                return true;
            }
            _fail(parser, expected);
            return false;
        }

        // `location` is where the name is, which is a different question from where the
        // declaration starts: a diagnostic points at the declaration, a symbol at its name.
        static bool _expect_identifier(parser_t *parser, string_t *name, location_t *location = nullptr)
        {
            if (_at(parser, token_kind_t::identifier))
            {
                token_t *token = _advance(parser);
                *name = token->text;
                if (location)
                {
                    *location = token->location;
                }
                return true;
            }
            _fail(parser, "a name");
            return false;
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

        // texture2d_t[<texel>], sampler_t, [_readwrite]storage_buffer_t<T>, [_readwrite]storage_texture2d_t<T>
        static bool _resource_type_kind(string_t name, type_t *type)
        {
            struct resource_type_name_t
            {
                const char *name;
                type_kind_t kind;
                bool readwrite;
                bool depth;
                texture_dimension_t dimension;
            };
            static const resource_type_name_t NAMES[] = {
                {"texture2d_t", type_kind_t::texture2d, false, false, texture_dimension_t::two_d},
                {"texture2d_array_t", type_kind_t::texture2d, false, false, texture_dimension_t::two_d_array},
                {"texturecube_t", type_kind_t::texture2d, false, false, texture_dimension_t::cube},
                {"texture3d_t", type_kind_t::texture2d, false, false, texture_dimension_t::three_d},
                {"depth_texture2d_t", type_kind_t::texture2d, false, true, texture_dimension_t::two_d},
                {"depth_texture2d_array_t", type_kind_t::texture2d, false, true, texture_dimension_t::two_d_array},
                {"depth_texturecube_t", type_kind_t::texture2d, false, true, texture_dimension_t::cube},
                {"sampler_t", type_kind_t::sampler, false, false, texture_dimension_t::two_d},
                {"compare_sampler_t", type_kind_t::sampler, false, true, texture_dimension_t::two_d},
                {"storage_buffer_t", type_kind_t::storage_buffer, false, false, texture_dimension_t::two_d},
                {"readwrite_storage_buffer_t", type_kind_t::storage_buffer, true, false, texture_dimension_t::two_d},
                {"storage_texture2d_t", type_kind_t::storage_texture2d, false, false, texture_dimension_t::two_d},
                {"readwrite_storage_texture2d_t", type_kind_t::storage_texture2d, true, false, texture_dimension_t::two_d},
                {"storage_texture2d_array_t", type_kind_t::storage_texture2d, false, false, texture_dimension_t::two_d_array},
                {"readwrite_storage_texture2d_array_t", type_kind_t::storage_texture2d, true, false, texture_dimension_t::two_d_array},
                {"storage_texture3d_t", type_kind_t::storage_texture2d, false, false, texture_dimension_t::three_d},
                {"readwrite_storage_texture3d_t", type_kind_t::storage_texture2d, true, false, texture_dimension_t::three_d},
            };
            for (uint32_t name_index = 0; name_index < PYCO_COUNT_OF(NAMES); name_index++)
            {
                if (string_equals(name, string(NAMES[name_index].name)))
                {
                    if (type)
                    {
                        *type = {};
                        type->kind = NAMES[name_index].kind;
                        type->readwrite = NAMES[name_index].readwrite;
                        type->depth = NAMES[name_index].depth;
                        type->dimension = NAMES[name_index].dimension;
                        if (type->kind == type_kind_t::texture2d)
                        {
                            // the texel type: float4 unless a template overrides it, float for depth textures
                            type->scalar = scalar_t::float32;
                            type->rows = NAMES[name_index].depth ? 1 : 4;
                            type->columns = 1;
                        }
                    }
                    return true;
                }
            }
            return false;
        }

        static bool _is_type_name(parser_t *parser, token_t *token)
        {
            if (token->kind != token_kind_t::identifier)
            {
                return false;
            }
            type_t type = {};
            if (_parse_type_name(token->text, &type))
            {
                return true;
            }
            if (_resource_type_kind(token->text, nullptr))
            {
                return true;
            }
            return _find_struct(parser->compiler, token->text) != nullptr;
        }

        // Parses a type name. `allow_void` is only true for function return types.
        static bool _parse_type(parser_t *parser, type_t *type, bool allow_void)
        {
            token_t *token = _peek(parser);
            if (token->kind != token_kind_t::identifier)
            {
                _fail(parser, "a type");
                return false;
            }
            *type = {};
            if (_parse_type_name(token->text, type))
            {
                if (type->kind == type_kind_t::void_type && !allow_void)
                {
                    _fail_at(parser, token->location, "'void' is only valid as a return type");
                    return false;
                }
                _advance(parser);
                return true;
            }
            if (_resource_type_kind(token->text, type))
            {
                _advance(parser);
                if (type->kind == type_kind_t::sampler)
                {
                    return true;
                }
                if (type->kind == type_kind_t::texture2d)
                {
                    // sampled textures default to float4 texels; texture2d_t<int4> / <uint4> declares an integer texture
                    if (!_accept(parser, token_kind_t::less))
                    {
                        return true;
                    }
                    if (type->depth)
                    {
                        _fail_at(parser, token->location, "a depth texture always samples float and takes no texel type");
                        return false;
                    }
                    // A resource is never a texel, refused before it is parsed: so this recurses once at most,
                    // whatever `texture2d_t<texture2d_t<...` a file nests.
                    if (_resource_type_kind(_peek(parser)->text, nullptr))
                    {
                        _fail_at(parser, token->location, "a sampled texture texel type must be float4, int4 or uint4");
                        return false;
                    }
                    type_t texel = {};
                    if (!_parse_type(parser, &texel, false))
                    {
                        return false;
                    }
                    if (texel.kind != type_kind_t::vector || texel.rows != 4 || texel.scalar == scalar_t::boolean)
                    {
                        _fail_at(parser, token->location, "a sampled texture texel type must be float4, int4 or uint4");
                        return false;
                    }
                    if (texel.scalar != scalar_t::float32 && type->dimension == texture_dimension_t::cube)
                    {
                        _fail_at(parser, token->location, "a cube map cannot be integer-typed: integer textures are read with load(...), which has no cube form");
                        return false;
                    }
                    type->scalar = texel.scalar;
                    return _expect(parser, token_kind_t::greater, "'>'");
                }
                // storage resources carry their element / texel type: name<T>
                if (!_expect(parser, token_kind_t::less, "'<' with the element type"))
                {
                    return false;
                }
                // The same for an element: refused as the element's check below would refuse it, before it recurses.
                if (_resource_type_kind(_peek(parser)->text, nullptr))
                {
                    _fail_at(parser, token->location, type->kind == type_kind_t::storage_buffer ? "a storage buffer element must be a scalar, vector, matrix or struct" : "a storage texture texel type must be float4, int4 or uint4");
                    return false;
                }
                type_t element = {};
                if (!_parse_type(parser, &element, false))
                {
                    return false;
                }
                if (type->kind == type_kind_t::storage_buffer)
                {
                    if (element.kind != type_kind_t::scalar && element.kind != type_kind_t::vector && element.kind != type_kind_t::matrix && element.kind != type_kind_t::structure)
                    {
                        _fail_at(parser, token->location, "a storage buffer element must be a scalar, vector, matrix or struct");
                        return false;
                    }
                }
                else if (element.kind != type_kind_t::vector || element.rows != 4 || element.scalar == scalar_t::boolean)
                {
                    _fail_at(parser, token->location, "a storage texture texel type must be float4, int4 or uint4");
                    return false;
                }
                type->scalar = element.scalar;
                type->rows = element.rows;
                type->columns = element.columns;
                type->structure = element.structure;
                if (!_expect(parser, token_kind_t::greater, "'>'"))
                {
                    return false;
                }
                return true;
            }
            struct_declaration_t *structure = _find_struct(parser->compiler, token->text);
            if (structure)
            {
                type->kind = type_kind_t::structure;
                type->structure = structure;
                type->rows = 1;
                type->columns = 1;
                _use(parser->compiler, token->location, token->text.length, symbol_kind_t::structure, structure);
                _advance(parser);
                return true;
            }
            if (!parser->failed)
            {
                parser->failed = true;
                if (string_equals(token->text, string("Texture2D")) || string_equals(token->text, string("SamplerState")))
                {
                    _error(parser->compiler, token->location, "unknown type '%.*s'; pyco base spells the resource types texture2d_t and sampler_t", (int)token->text.length, token->text.data);
                }
                else
                {
                    _error(parser->compiler, token->location, "unknown type '%.*s'", (int)token->text.length, token->text.data);
                }
            }
            return false;
        }

        // **A type's scalars**: its element's - a struct's count, stored when it was declared, or a value's
        // components - times its array's count, in 64 bits. A struct names only structs declared before it, so the count
        // is known wherever a type is made, and every layout's product of it fits 32 bits (MAXIMUM_TYPE_SCALARS).
        static uint64_t _type_scalars(type_t type)
        {
            type_t element = _type_element(type);
            uint64_t scalars = element.kind == type_kind_t::structure ? element.structure->scalars : _type_component_count(element);
            if (scalars == 0)
            {
                scalars = 1;
            }
            return type.array_count ? scalars * type.array_count : scalars;
        }

        static void _fail_scalars(parser_t *parser, location_t location, const char *type_name, uint64_t scalars)
        {
            if (parser->failed)
            {
                return;
            }
            parser->failed = true;
            _error(parser->compiler, location, "'%s' holds %llu scalars; a type holds %u at most", type_name, (unsigned long long)scalars, MAXIMUM_TYPE_SCALARS);
        }

        // Optional "[N]" after a declarator name.
        static bool _parse_array_suffix(parser_t *parser, type_t *type)
        {
            if (!_accept(parser, token_kind_t::left_bracket))
            {
                return true;
            }
            token_t *count = _peek(parser);
            if (count->kind != token_kind_t::int_literal || count->int_value <= 0)
            {
                _fail(parser, "a positive array size");
                return false;
            }
            _advance(parser);
            type_t whole = *type;
            whole.array_count = (uint32_t)count->int_value; // the lexer refuses an int past 2^31 - 1, so this is the literal
            uint64_t scalars = _type_scalars(whole);
            if (scalars > MAXIMUM_TYPE_SCALARS)
            {
                _fail_scalars(parser, count->location, _type_name(parser->compiler, whole), scalars);
                return false;
            }
            type->array_count = whole.array_count;
            if (!_expect(parser, token_kind_t::right_bracket, "']'"))
            {
                return false;
            }
            if (_at(parser, token_kind_t::left_bracket))
            {
                _fail_at(parser, _peek(parser)->location, "arrays of arrays are not supported");
                return false;
            }
            return true;
        }

        struct annotation_name_t
        {
            const char *name;
            annotation_t annotation;
            uint32_t value_count; // 0, 1 or 3
        };

        static const annotation_name_t ANNOTATION_NAMES[] = {
            {"location", annotation_t::location, 1},
            {"position", annotation_t::position, 0},
            {"target", annotation_t::target, 1},
            {"vertex_id", annotation_t::vertex_id, 0},
            {"instance_id", annotation_t::instance_id, 0},
            {"record_index", annotation_t::record_index, 0},
            {"front_facing", annotation_t::front_facing, 0},
            {"uniform", annotation_t::uniform, 1},
            {"texture", annotation_t::texture, 1},
            {"sampler", annotation_t::sampler, 1},
            {"storage_buffer", annotation_t::storage_buffer, 1},
            {"storage_texture", annotation_t::storage_texture, 1},
            {"compute", annotation_t::compute, 3},
            {"global_id", annotation_t::global_id, 0},
            {"local_id", annotation_t::local_id, 0},
            {"group_id", annotation_t::group_id, 0},
            {"local_index", annotation_t::local_index, 0},
        };

        // Optional "@name", "@name(N)" or "@name(X, Y, Z)". values[0] is the index.
        static bool _parse_annotation(parser_t *parser, annotation_t *annotation, uint32_t *values)
        {
            *annotation = annotation_t::none;
            values[0] = values[1] = values[2] = 0;
            if (!_accept(parser, token_kind_t::at))
            {
                return true;
            }
            token_t *name = _peek(parser);
            if (name->kind != token_kind_t::identifier)
            {
                _fail(parser, "an annotation name after '@'");
                return false;
            }
            const annotation_name_t *entry = nullptr;
            for (uint32_t entry_index = 0; entry_index < PYCO_COUNT_OF(ANNOTATION_NAMES); entry_index++)
            {
                if (string_equals(name->text, string(ANNOTATION_NAMES[entry_index].name)))
                {
                    entry = &ANNOTATION_NAMES[entry_index];
                }
            }
            if (!entry)
            {
                parser->failed = true;
                _error(parser->compiler, name->location, "unknown annotation '@%.*s'", (int)name->text.length, name->text.data);
                return false;
            }
            _advance(parser);
            *annotation = entry->annotation;
            if (entry->value_count)
            {
                if (!_expect(parser, token_kind_t::left_parenthesis, "'(' after the annotation"))
                {
                    return false;
                }
                for (uint32_t value_index = 0; value_index < entry->value_count; value_index++)
                {
                    if (value_index && !_expect(parser, token_kind_t::comma, "','"))
                    {
                        return false;
                    }
                    token_t *value = _peek(parser);
                    if (value->kind != token_kind_t::int_literal)
                    {
                        _fail(parser, entry->value_count == 1 ? "an index" : "a threadgroup size");
                        return false;
                    }
                    _advance(parser);
                    values[value_index] = (uint32_t)value->int_value;
                }
                if (!_expect(parser, token_kind_t::right_parenthesis, "')'"))
                {
                    return false;
                }
            }
            else if (_at(parser, token_kind_t::left_parenthesis))
            {
                parser->failed = true;
                _error(parser->compiler, name->location, "'@%s' takes no index", entry->name);
                return false;
            }
            return true;
        }

        // ---- expressions -----------------------------------------------------------

        static expression_t *_parse_expression(parser_t *parser);
        static expression_t *_parse_assignment(parser_t *parser);

        // **A node is made whole, with its children**, so its height - 1 + its tallest
        // child's - is known and judged here, in the one place every expression is made: a node
        // past MAXIMUM_NESTING_DEPTH is refused at its own location, and no walk of the tree
        // (the checker's, the emitter's, _is_lvalue's) descends further.
        static expression_t *_new_expression(parser_t *parser, expression_kind_t kind, location_t location, expression_t *first = nullptr, expression_t *second = nullptr, expression_t *third = nullptr, const list_t<expression_t *> *arguments = nullptr)
        {
            uint32_t below = 0;
            expression_t *children[3] = {first, second, third};
            for (uint32_t child_index = 0; child_index < PYCO_COUNT_OF(children); child_index++)
            {
                if (children[child_index] && children[child_index]->height > below)
                {
                    below = children[child_index]->height;
                }
            }
            if (arguments)
            {
                for (uint32_t argument_index = 0; argument_index < arguments->length; argument_index++)
                {
                    if (arguments->data[argument_index]->height > below)
                    {
                        below = arguments->data[argument_index]->height;
                    }
                }
            }
            if (below >= MAXIMUM_NESTING_DEPTH)
            {
                _fail_at(parser, location, "nested too deeply");
                return nullptr;
            }
            expression_t *expression = _new<expression_t>(parser->compiler);
            if (!expression)
            {
                _parse_not_held(parser);
                return nullptr;
            }
            expression->kind = kind;
            expression->location = location;
            expression->first = first;
            expression->second = second;
            expression->third = third;
            if (arguments)
            {
                expression->arguments = *arguments;
            }
            expression->height = below + 1;
            return expression;
        }

        static bool _parse_arguments(parser_t *parser, list_t<expression_t *> *arguments, token_kind_t close, const char *close_text)
        {
            list_init(arguments, parser->compiler->allocator, 4);
            if (_accept(parser, close))
            {
                return true;
            }
            for (;;)
            {
                expression_t *argument = _parse_assignment(parser);
                if (!argument)
                {
                    return false;
                }
                if (!list_push(arguments, argument))
                {
                    return _parse_not_held(parser);
                }
                if (_accept(parser, token_kind_t::comma))
                {
                    continue;
                }
                return _expect(parser, close, close_text);
            }
        }

        static expression_t *_parse_primary(parser_t *parser)
        {
            token_t *token = _peek(parser);
            switch (token->kind)
            {
            case token_kind_t::int_literal:
            case token_kind_t::uint_literal:
            case token_kind_t::float_literal:
            {
                _advance(parser);
                expression_kind_t kind = token->kind == token_kind_t::int_literal ? expression_kind_t::literal_int : token->kind == token_kind_t::uint_literal ? expression_kind_t::literal_uint
                                                                                                                                                               : expression_kind_t::literal_float;
                expression_t *expression = _new_expression(parser, kind, token->location);
                if (!expression)
                {
                    return nullptr;
                }
                expression->int_value = token->int_value;
                expression->float_value = token->float_value;
                expression->text = token->text;
                return expression;
            }
            case token_kind_t::identifier:
            {
                if (string_equals(token->text, string("true")) || string_equals(token->text, string("false")))
                {
                    _advance(parser);
                    expression_t *expression = _new_expression(parser, expression_kind_t::literal_bool, token->location);
                    if (!expression)
                    {
                        return nullptr;
                    }
                    expression->bool_value = token->text.data[0] == 't';
                    return expression;
                }
                _advance(parser);
                if (_accept(parser, token_kind_t::left_parenthesis))
                {
                    list_t<expression_t *> arguments = {};
                    if (!_parse_arguments(parser, &arguments, token_kind_t::right_parenthesis, "')'"))
                    {
                        return nullptr;
                    }
                    expression_t *call = _new_expression(parser, expression_kind_t::call, token->location, nullptr, nullptr, nullptr, &arguments);
                    if (!call)
                    {
                        return nullptr;
                    }
                    call->text = token->text;
                    call->text_location = token->location;
                    return call;
                }
                expression_t *expression = _new_expression(parser, expression_kind_t::identifier, token->location);
                if (!expression)
                {
                    return nullptr;
                }
                expression->text = token->text;
                expression->text_location = token->location;
                return expression;
            }
            case token_kind_t::left_parenthesis:
            {
                _advance(parser);
                expression_t *inner = _parse_expression(parser);
                if (!inner)
                {
                    return nullptr;
                }
                if (!_expect(parser, token_kind_t::right_parenthesis, "')'"))
                {
                    return nullptr;
                }
                return inner;
            }
            case token_kind_t::left_brace:
                _fail_at(parser, token->location, "initializer lists are only valid as a declaration initializer");
                return nullptr;
            default:
                _fail(parser, "an expression");
                return nullptr;
            }
        }

        static expression_t *_parse_postfix(parser_t *parser)
        {
            expression_t *expression = _parse_primary(parser);
            if (!expression)
            {
                return nullptr;
            }
            for (;;)
            {
                token_t *token = _peek(parser);
                if (token->kind == token_kind_t::left_bracket)
                {
                    _advance(parser);
                    expression_t *index = _parse_expression(parser);
                    if (!index)
                    {
                        return nullptr;
                    }
                    if (!_expect(parser, token_kind_t::right_bracket, "']'"))
                    {
                        return nullptr;
                    }
                    expression_t *node = _new_expression(parser, expression_kind_t::index, token->location, expression, index);
                    if (!node)
                    {
                        return nullptr;
                    }
                    expression = node;
                }
                else if (token->kind == token_kind_t::dot)
                {
                    _advance(parser);
                    string_t name = {};
                    location_t name_location = {};
                    if (!_expect_identifier(parser, &name, &name_location))
                    {
                        return nullptr;
                    }
                    if (_at(parser, token_kind_t::left_parenthesis))
                    {
                        _fail_at(parser, token->location, "method calls are not supported; use sample(texture, sampler, uv) and the other intrinsics");
                        return nullptr;
                    }
                    expression_t *node = _new_expression(parser, expression_kind_t::member, token->location, expression);
                    if (!node)
                    {
                        return nullptr;
                    }
                    node->text = name;
                    node->text_location = name_location; // the '.' is what a diagnostic points at; the name is what a symbol is asked about
                    expression = node;
                }
                else if (token->kind == token_kind_t::increment || token->kind == token_kind_t::decrement)
                {
                    _advance(parser);
                    expression_t *node = _new_expression(parser, expression_kind_t::increment, token->location, expression);
                    if (!node)
                    {
                        return nullptr;
                    }
                    node->operator_kind = token->kind;
                    node->postfix = true;
                    expression = node;
                }
                else
                {
                    return expression;
                }
            }
        }

        static expression_t *_parse_unary_inner(parser_t *parser);

        static expression_t *_parse_unary(parser_t *parser)
        {
            if (!_enter(parser))
            {
                return nullptr;
            }
            expression_t *result = _parse_unary_inner(parser);
            _leave(parser);
            return result;
        }

        static expression_t *_parse_unary_inner(parser_t *parser)
        {
            token_t *token = _peek(parser);
            switch (token->kind)
            {
            case token_kind_t::plus:
                _advance(parser);
                return _parse_unary(parser);
            case token_kind_t::minus:
            case token_kind_t::logical_not:
            case token_kind_t::bitwise_not:
            {
                _advance(parser);
                expression_t *operand = _parse_unary(parser);
                if (!operand)
                {
                    return nullptr;
                }
                expression_t *node = _new_expression(parser, expression_kind_t::unary, token->location, operand);
                if (!node)
                {
                    return nullptr;
                }
                node->operator_kind = token->kind;
                return node;
            }
            case token_kind_t::increment:
            case token_kind_t::decrement:
            {
                _advance(parser);
                expression_t *operand = _parse_unary(parser);
                if (!operand)
                {
                    return nullptr;
                }
                expression_t *node = _new_expression(parser, expression_kind_t::increment, token->location, operand);
                if (!node)
                {
                    return nullptr;
                }
                node->operator_kind = token->kind;
                return node;
            }
            default:
                return _parse_postfix(parser);
            }
        }

        static uint32_t _binary_precedence(token_kind_t kind)
        {
            switch (kind)
            {
            case token_kind_t::logical_or:
                return 1;
            case token_kind_t::logical_and:
                return 2;
            case token_kind_t::bitwise_or:
                return 3;
            case token_kind_t::bitwise_xor:
                return 4;
            case token_kind_t::bitwise_and:
                return 5;
            case token_kind_t::equal:
            case token_kind_t::not_equal:
                return 6;
            case token_kind_t::less:
            case token_kind_t::greater:
            case token_kind_t::less_equal:
            case token_kind_t::greater_equal:
                return 7;
            case token_kind_t::shift_left:
            case token_kind_t::shift_right:
                return 8;
            case token_kind_t::plus:
            case token_kind_t::minus:
                return 9;
            case token_kind_t::star:
            case token_kind_t::slash:
            case token_kind_t::percent:
                return 10;
            default:
                return 0;
            }
        }

        static expression_t *_parse_binary(parser_t *parser, uint32_t minimum_precedence)
        {
            expression_t *left = _parse_unary(parser);
            if (!left)
            {
                return nullptr;
            }
            for (;;)
            {
                token_t *token = _peek(parser);
                uint32_t precedence = _binary_precedence(token->kind);
                if (precedence == 0 || precedence < minimum_precedence)
                {
                    return left;
                }
                _advance(parser);
                expression_t *right = _parse_binary(parser, precedence + 1);
                if (!right)
                {
                    return nullptr;
                }
                expression_t *node = _new_expression(parser, expression_kind_t::binary, token->location, left, right);
                if (!node)
                {
                    return nullptr;
                }
                node->operator_kind = token->kind;
                left = node;
            }
        }

        static expression_t *_parse_ternary(parser_t *parser);

        // The arms of `?:`, counted as one level of descent: `c?1:c?1:...` and `c?(c?...):1` recurse
        // through no _parse_unary of their own, so this is their door.
        static expression_t *_parse_ternary_arms_inner(parser_t *parser, expression_t *condition, token_t *token)
        {
            expression_t *when_true = _parse_assignment(parser);
            if (!when_true)
            {
                return nullptr;
            }
            if (!_expect(parser, token_kind_t::colon, "':'"))
            {
                return nullptr;
            }
            expression_t *when_false = _parse_ternary(parser);
            if (!when_false)
            {
                return nullptr;
            }
            return _new_expression(parser, expression_kind_t::ternary, token->location, condition, when_true, when_false);
        }

        static expression_t *_parse_ternary(parser_t *parser)
        {
            expression_t *condition = _parse_binary(parser, 1);
            if (!condition)
            {
                return nullptr;
            }
            token_t *token = _peek(parser);
            if (!_accept(parser, token_kind_t::question))
            {
                return condition;
            }
            if (!_enter(parser))
            {
                return nullptr;
            }
            expression_t *result = _parse_ternary_arms_inner(parser, condition, token);
            _leave(parser);
            return result;
        }

        static bool _is_assignment(token_kind_t kind)
        {
            switch (kind)
            {
            case token_kind_t::assign:
            case token_kind_t::plus_assign:
            case token_kind_t::minus_assign:
            case token_kind_t::star_assign:
            case token_kind_t::slash_assign:
            case token_kind_t::percent_assign:
            case token_kind_t::and_assign:
            case token_kind_t::or_assign:
            case token_kind_t::xor_assign:
            case token_kind_t::shift_left_assign:
            case token_kind_t::shift_right_assign:
                return true;
            default:
                return false;
            }
        }

        static expression_t *_parse_assignment(parser_t *parser)
        {
            expression_t *left = _parse_ternary(parser);
            if (!left)
            {
                return nullptr;
            }
            token_t *token = _peek(parser);
            if (!_is_assignment(token->kind))
            {
                return left;
            }
            _advance(parser);
            // An assignment's right side, counted: `a=a=a=...` recurses through no _parse_unary of its own.
            if (!_enter(parser))
            {
                return nullptr;
            }
            expression_t *right = _parse_assignment(parser);
            _leave(parser);
            if (!right)
            {
                return nullptr;
            }
            expression_t *node = _new_expression(parser, expression_kind_t::assign, token->location, left, right);
            if (!node)
            {
                return nullptr;
            }
            node->operator_kind = token->kind;
            return node;
        }

        // Not guarded here: every expression path through this reaches _parse_unary exactly
        // once, and that is where a parenthesis's level is counted. Guarding both would charge
        // two levels per nested parenthesis and halve the limit the constant names.
        static expression_t *_parse_expression(parser_t *parser) { return _parse_assignment(parser); }

        // "{ a, b, { c, d } }" - only as a declaration initializer.
        static expression_t *_parse_initializer_inner(parser_t *parser);

        static expression_t *_parse_initializer(parser_t *parser)
        {
            if (!_enter(parser))
            {
                return nullptr;
            }
            expression_t *result = _parse_initializer_inner(parser);
            _leave(parser);
            return result;
        }

        static expression_t *_parse_initializer_inner(parser_t *parser)
        {
            token_t *token = _peek(parser);
            if (token->kind != token_kind_t::left_brace)
            {
                return _parse_assignment(parser);
            }
            _advance(parser);
            list_t<expression_t *> elements = {};
            list_init(&elements, parser->compiler->allocator, 4);
            if (!_accept(parser, token_kind_t::right_brace))
            {
                for (;;)
                {
                    expression_t *element = _parse_initializer(parser);
                    if (!element)
                    {
                        return nullptr;
                    }
                    if (!list_push(&elements, element))
                    {
                        _parse_not_held(parser);
                        return nullptr;
                    }
                    if (_accept(parser, token_kind_t::comma))
                    {
                        if (_accept(parser, token_kind_t::right_brace)) // trailing comma
                        {
                            break;
                        }
                        continue;
                    }
                    if (!_expect(parser, token_kind_t::right_brace, "'}'"))
                    {
                        return nullptr;
                    }
                    break;
                }
            }
            return _new_expression(parser, expression_kind_t::initializer_list, token->location, nullptr, nullptr, nullptr, &elements);
        }

        // ---- statements ------------------------------------------------------------

        static statement_t *_parse_statement(parser_t *parser);

        static statement_t *_new_statement(parser_t *parser, statement_kind_t kind, location_t location)
        {
            statement_t *statement = _new<statement_t>(parser->compiler);
            if (!statement)
            {
                _parse_not_held(parser);
                return nullptr;
            }
            statement->kind = kind;
            statement->location = location;
            return statement;
        }

        // **A statement's height**: 1 + its tallest child's, a statement's or an
        // expression's, so a function body's height is how deep the checker's and the emitter's
        // walk of it goes, statements and expressions together. A statement is made before its
        // children are parsed, so its height is taken where it leaves the parser finished: here,
        // from _parse_statement (every statement a block holds), _parse_block (a function's body)
        // and a for's initializer. Past MAXIMUM_NESTING_DEPTH it is refused at its own location.
        static statement_t *_finish_statement(parser_t *parser, statement_t *statement)
        {
            if (!statement)
            {
                return nullptr;
            }
            uint32_t below = 0;
            expression_t *expressions[3] = {statement->expression, statement->condition, statement->step};
            for (uint32_t expression_index = 0; expression_index < PYCO_COUNT_OF(expressions); expression_index++)
            {
                if (expressions[expression_index] && expressions[expression_index]->height > below)
                {
                    below = expressions[expression_index]->height;
                }
            }
            statement_t *children[3] = {statement->initializer, statement->body, statement->else_body};
            for (uint32_t child_index = 0; child_index < PYCO_COUNT_OF(children); child_index++)
            {
                if (children[child_index] && children[child_index]->height > below)
                {
                    below = children[child_index]->height;
                }
            }
            for (uint32_t statement_index = 0; statement_index < statement->statements.length; statement_index++)
            {
                if (statement->statements.data[statement_index]->height > below)
                {
                    below = statement->statements.data[statement_index]->height;
                }
            }
            if (below >= MAXIMUM_NESTING_DEPTH)
            {
                _fail_at(parser, statement->location, "nested too deeply");
                return nullptr;
            }
            statement->height = below + 1;
            return statement;
        }

        static statement_t *_parse_block(parser_t *parser)
        {
            token_t *open = _peek(parser);
            if (!_expect(parser, token_kind_t::left_brace, "'{'"))
            {
                return nullptr;
            }
            statement_t *block = _new_statement(parser, statement_kind_t::block, open->location);
            if (!block)
            {
                return nullptr;
            }
            list_init(&block->statements, parser->compiler->allocator, 8);
            while (!_at(parser, token_kind_t::right_brace))
            {
                if (_at(parser, token_kind_t::end_of_file))
                {
                    _fail(parser, "'}'");
                    return nullptr;
                }
                statement_t *statement = _parse_statement(parser);
                if (!statement)
                {
                    return nullptr;
                }
                if (!list_push(&block->statements, statement))
                {
                    _parse_not_held(parser);
                    return nullptr;
                }
            }
            _advance(parser);
            return _finish_statement(parser, block);
        }

        // "[const] type name[N] [= initializer];" with the leading "const"/type already peeked.
        static statement_t *_parse_declaration_statement(parser_t *parser, bool require_semicolon)
        {
            token_t *start = _peek(parser);
            statement_t *statement = _new_statement(parser, statement_kind_t::declaration, start->location);
            if (!statement)
            {
                return nullptr;
            }
            statement->is_constant = _accept_word(parser, "const");
            if (!_parse_type(parser, &statement->declared_type, false))
            {
                return nullptr;
            }
            if (_type_is_resource(statement->declared_type))
            {
                _fail_at(parser, start->location, "textures, samplers and storage resources can only be declared at global scope or as function parameters");
                return nullptr;
            }
            if (!_expect_identifier(parser, &statement->name, &statement->name_location))
            {
                return nullptr;
            }
            if (!_parse_array_suffix(parser, &statement->declared_type))
            {
                return nullptr;
            }
            if (_accept(parser, token_kind_t::assign))
            {
                statement->expression = _parse_initializer(parser);
                if (!statement->expression)
                {
                    return nullptr;
                }
            }
            else if (statement->is_constant)
            {
                _fail_at(parser, start->location, "a const declaration needs an initializer");
                return nullptr;
            }
            if (_at(parser, token_kind_t::comma))
            {
                _fail_at(parser, _peek(parser)->location, "declare one variable per statement");
                return nullptr;
            }
            if (require_semicolon && !_expect(parser, token_kind_t::semicolon, "';'"))
            {
                return nullptr;
            }
            return statement;
        }

        static bool _at_declaration(parser_t *parser)
        {
            if (_at_word(parser, "const"))
            {
                return true;
            }
            return _is_type_name(parser, _peek(parser)) && _peek(parser, 1)->kind == token_kind_t::identifier;
        }

        static statement_t *_parse_statement_inner(parser_t *parser);

        static statement_t *_parse_statement(parser_t *parser)
        {
            if (!_enter(parser))
            {
                return nullptr;
            }
            statement_t *result = _finish_statement(parser, _parse_statement_inner(parser));
            _leave(parser);
            return result;
        }

        static statement_t *_parse_statement_inner(parser_t *parser)
        {
            token_t *token = _peek(parser);
            if (token->kind == token_kind_t::left_brace)
            {
                return _parse_block(parser);
            }
            if (token->kind == token_kind_t::semicolon)
            {
                _advance(parser);
                statement_t *empty = _new_statement(parser, statement_kind_t::block, token->location);
                if (!empty)
                {
                    return nullptr;
                }
                list_init(&empty->statements, parser->compiler->allocator, 0);
                return empty;
            }
            if (_at_declaration(parser))
            {
                return _parse_declaration_statement(parser, true);
            }
            if (token->kind == token_kind_t::identifier)
            {
                if (_accept_word(parser, "if"))
                {
                    statement_t *statement = _new_statement(parser, statement_kind_t::if_statement, token->location);
                    if (!statement)
                    {
                        return nullptr;
                    }
                    if (!_expect(parser, token_kind_t::left_parenthesis, "'(' after if"))
                    {
                        return nullptr;
                    }
                    statement->condition = _parse_expression(parser);
                    if (!statement->condition)
                    {
                        return nullptr;
                    }
                    if (!_expect(parser, token_kind_t::right_parenthesis, "')'"))
                    {
                        return nullptr;
                    }
                    statement->body = _parse_statement(parser);
                    if (!statement->body)
                    {
                        return nullptr;
                    }
                    if (_accept_word(parser, "else"))
                    {
                        statement->else_body = _parse_statement(parser);
                        if (!statement->else_body)
                        {
                            return nullptr;
                        }
                    }
                    return statement;
                }
                if (_accept_word(parser, "for"))
                {
                    statement_t *statement = _new_statement(parser, statement_kind_t::for_statement, token->location);
                    if (!statement)
                    {
                        return nullptr;
                    }
                    if (!_expect(parser, token_kind_t::left_parenthesis, "'(' after for"))
                    {
                        return nullptr;
                    }
                    if (!_at(parser, token_kind_t::semicolon))
                    {
                        if (_at_declaration(parser))
                        {
                            statement->initializer = _parse_declaration_statement(parser, false);
                        }
                        else
                        {
                            statement->initializer = _new_statement(parser, statement_kind_t::expression, _peek(parser)->location);
                            if (!statement->initializer)
                            {
                                return nullptr;
                            }
                            statement->initializer->expression = _parse_expression(parser);
                            if (!statement->initializer->expression)
                            {
                                return nullptr;
                            }
                        }
                        if (!_finish_statement(parser, statement->initializer))
                        {
                            return nullptr;
                        }
                    }
                    if (!_expect(parser, token_kind_t::semicolon, "';'"))
                    {
                        return nullptr;
                    }
                    if (!_at(parser, token_kind_t::semicolon))
                    {
                        statement->condition = _parse_expression(parser);
                        if (!statement->condition)
                        {
                            return nullptr;
                        }
                    }
                    if (!_expect(parser, token_kind_t::semicolon, "';'"))
                    {
                        return nullptr;
                    }
                    if (!_at(parser, token_kind_t::right_parenthesis))
                    {
                        statement->step = _parse_expression(parser);
                        if (!statement->step)
                        {
                            return nullptr;
                        }
                    }
                    if (!_expect(parser, token_kind_t::right_parenthesis, "')'"))
                    {
                        return nullptr;
                    }
                    statement->body = _parse_statement(parser);
                    return statement->body ? statement : nullptr;
                }
                if (_accept_word(parser, "while"))
                {
                    statement_t *statement = _new_statement(parser, statement_kind_t::while_statement, token->location);
                    if (!statement)
                    {
                        return nullptr;
                    }
                    if (!_expect(parser, token_kind_t::left_parenthesis, "'(' after while"))
                    {
                        return nullptr;
                    }
                    statement->condition = _parse_expression(parser);
                    if (!statement->condition)
                    {
                        return nullptr;
                    }
                    if (!_expect(parser, token_kind_t::right_parenthesis, "')'"))
                    {
                        return nullptr;
                    }
                    statement->body = _parse_statement(parser);
                    return statement->body ? statement : nullptr;
                }
                if (_accept_word(parser, "do"))
                {
                    statement_t *statement = _new_statement(parser, statement_kind_t::do_statement, token->location);
                    if (!statement)
                    {
                        return nullptr;
                    }
                    statement->body = _parse_statement(parser);
                    if (!statement->body)
                    {
                        return nullptr;
                    }
                    if (!_accept_word(parser, "while"))
                    {
                        _fail(parser, "'while' after the do body");
                        return nullptr;
                    }
                    if (!_expect(parser, token_kind_t::left_parenthesis, "'('"))
                    {
                        return nullptr;
                    }
                    statement->condition = _parse_expression(parser);
                    if (!statement->condition)
                    {
                        return nullptr;
                    }
                    if (!_expect(parser, token_kind_t::right_parenthesis, "')'"))
                    {
                        return nullptr;
                    }
                    if (!_expect(parser, token_kind_t::semicolon, "';'"))
                    {
                        return nullptr;
                    }
                    return statement;
                }
                if (_accept_word(parser, "return"))
                {
                    statement_t *statement = _new_statement(parser, statement_kind_t::return_statement, token->location);
                    if (!statement)
                    {
                        return nullptr;
                    }
                    if (!_at(parser, token_kind_t::semicolon))
                    {
                        statement->expression = _parse_expression(parser);
                        if (!statement->expression)
                        {
                            return nullptr;
                        }
                    }
                    if (!_expect(parser, token_kind_t::semicolon, "';'"))
                    {
                        return nullptr;
                    }
                    return statement;
                }
                if (_accept_word(parser, "break") || _accept_word(parser, "continue") || _accept_word(parser, "discard"))
                {
                    statement_kind_t kind = token->text.data[0] == 'b' ? statement_kind_t::break_statement : token->text.data[0] == 'c' ? statement_kind_t::continue_statement
                                                                                                                                        : statement_kind_t::discard_statement;
                    statement_t *statement = _new_statement(parser, kind, token->location);
                    if (!statement)
                    {
                        return nullptr;
                    }
                    if (!_expect(parser, token_kind_t::semicolon, "';'"))
                    {
                        return nullptr;
                    }
                    return statement;
                }
                if (_at_word(parser, "else"))
                {
                    _fail_at(parser, token->location, "'else' without 'if'");
                    return nullptr;
                }
                if (_at_word(parser, "switch"))
                {
                    _fail_at(parser, token->location, "'switch' is not supported; use if / else");
                    return nullptr;
                }
            }
            statement_t *statement = _new_statement(parser, statement_kind_t::expression, token->location);
            if (!statement)
            {
                return nullptr;
            }
            statement->expression = _parse_expression(parser);
            if (!statement->expression)
            {
                return nullptr;
            }
            if (!_expect(parser, token_kind_t::semicolon, "';'"))
            {
                return nullptr;
            }
            return statement;
        }

        // ---- global declarations ---------------------------------------------------

        static bool _parse_members(parser_t *parser, struct_declaration_t *structure)
        {
            list_init(&structure->members, parser->compiler->allocator, 8);
            structure->depth = 1;
            structure->scalars = 1; // an empty struct counts 1: laid out at 16 bytes, and refused by the checker after this count
            uint64_t scalars = 0;
            if (!_expect(parser, token_kind_t::left_brace, "'{'"))
            {
                return false;
            }
            while (!_accept(parser, token_kind_t::right_brace))
            {
                member_t member = {};
                member.location = _peek(parser)->location;
                if (!_parse_type(parser, &member.type, false))
                {
                    return false;
                }
                if (_type_is_resource(member.type))
                {
                    _fail_at(parser, member.location, "resources cannot be struct members");
                    return false;
                }
                // **The struct chain**: a struct names only structs declared before it, so its depth
                // is known here - 1 + its deepest struct member's - and every type walk (the layouts, the flattening,
                // the scalar count) descends no further than MAXIMUM_NESTING_DEPTH.
                if (member.type.kind == type_kind_t::structure && member.type.structure->depth >= structure->depth)
                {
                    if (member.type.structure->depth >= MAXIMUM_NESTING_DEPTH)
                    {
                        _fail_at(parser, member.location, "nested too deeply");
                        return false;
                    }
                    structure->depth = member.type.structure->depth + 1;
                }
                if (!_expect_identifier(parser, &member.name, &member.name_location))
                {
                    return false;
                }
                if (!_parse_array_suffix(parser, &member.type))
                {
                    return false;
                }
                // **A struct's scalars are its members' together**, counted in 64 bits and refused at the
                // member that passes MAXIMUM_TYPE_SCALARS - each member already within it, its array counted at its size.
                scalars += _type_scalars(member.type);
                if (scalars > MAXIMUM_TYPE_SCALARS)
                {
                    if (!parser->failed)
                    {
                        parser->failed = true;
                        _error(parser->compiler, member.location, "'%.*s' holds %llu scalars; a type holds %u at most", (int)structure->name.length, structure->name.data, (unsigned long long)scalars,
                               MAXIMUM_TYPE_SCALARS);
                    }
                    return false;
                }
                structure->scalars = (uint32_t)scalars;
                uint32_t annotation_values[3] = {};
                if (!_parse_annotation(parser, &member.annotation, annotation_values))
                {
                    return false;
                }
                member.annotation_index = annotation_values[0];
                if (!_expect(parser, token_kind_t::semicolon, "';'"))
                {
                    return false;
                }
                for (uint32_t member_index = 0; member_index < structure->members.length; member_index++)
                {
                    if (string_equals(structure->members.data[member_index].name, member.name))
                    {
                        parser->failed = true;
                        _error(parser->compiler, member.location, "duplicate member '%.*s'", (int)member.name.length, member.name.data);
                        return false;
                    }
                }
                if (!list_push(&structure->members, member))
                {
                    return _parse_not_held(parser);
                }
            }
            return true;
        }

        static bool _parse_struct(parser_t *parser)
        {
            token_t *keyword = _advance(parser); // struct
            struct_declaration_t *structure = _new<struct_declaration_t>(parser->compiler);
            if (!structure)
            {
                return _parse_not_held(parser);
            }
            structure->location = keyword->location;
            if (!_expect_identifier(parser, &structure->name, &structure->name_location))
            {
                return false;
            }
            if (!_parse_members(parser, structure))
            {
                return false;
            }
            if (!_expect(parser, token_kind_t::semicolon, "';' after the struct"))
            {
                return false;
            }
            structure->index = parser->compiler->module.structures.length;
            if (!list_push(&parser->compiler->module.structures, structure))
            {
                return _parse_not_held(parser);
            }
            return true;
        }

        static bool _parse_uniform(parser_t *parser)
        {
            token_t *keyword = _advance(parser); // uniform
            uniform_declaration_t *block = _new<uniform_declaration_t>(parser->compiler);
            if (!block)
            {
                return _parse_not_held(parser);
            }
            block->location = keyword->location;
            if (!_expect_identifier(parser, &block->name, &block->name_location))
            {
                return false;
            }
            struct_declaration_t *structure = _new<struct_declaration_t>(parser->compiler);
            if (!structure)
            {
                return _parse_not_held(parser);
            }
            structure->location = keyword->location;
            structure->name = block->name;
            if (!_parse_members(parser, structure))
            {
                return false;
            }
            annotation_t annotation = annotation_t::none;
            uint32_t annotation_values[3] = {};
            if (!_parse_annotation(parser, &annotation, annotation_values))
            {
                return false;
            }
            uint32_t slot = annotation_values[0];
            if (annotation != annotation_t::uniform)
            {
                _fail_at(parser, keyword->location, "a uniform block needs '@uniform(slot)' after its closing brace");
                return false;
            }
            if (!_expect(parser, token_kind_t::semicolon, "';' after the uniform block"))
            {
                return false;
            }
            block->slot = slot;
            block->structure = structure;
            block->index = parser->compiler->module.uniform_blocks.length;
            if (!list_push(&parser->compiler->module.uniform_blocks, block))
            {
                return _parse_not_held(parser);
            }
            return true;
        }

        static bool _parse_resource(parser_t *parser)
        {
            token_t *keyword = _peek(parser);
            resource_declaration_t *resource = _new<resource_declaration_t>(parser->compiler);
            if (!resource)
            {
                return _parse_not_held(parser);
            }
            resource->location = keyword->location;
            if (!_parse_type(parser, &resource->type, false))
            {
                return false;
            }
            switch (resource->type.kind)
            {
            case type_kind_t::texture2d:
                resource->kind = resource_kind_t::texture2d;
                break;
            case type_kind_t::sampler:
                resource->kind = resource_kind_t::sampler;
                break;
            case type_kind_t::storage_buffer:
                resource->kind = resource_kind_t::storage_buffer;
                break;
            default:
                resource->kind = resource_kind_t::storage_texture;
                break;
            }
            if (!_expect_identifier(parser, &resource->name, &resource->name_location))
            {
                return false;
            }
            annotation_t annotation = annotation_t::none;
            uint32_t annotation_values[3] = {};
            if (!_parse_annotation(parser, &annotation, annotation_values))
            {
                return false;
            }
            resource->slot = annotation_values[0];
            static const annotation_t EXPECTED[] = {annotation_t::texture, annotation_t::sampler, annotation_t::storage_buffer, annotation_t::storage_texture};
            static const char *HINTS[] = {"a texture needs '@texture(slot)'", "a sampler needs '@sampler(slot)'", "a storage buffer needs '@storage_buffer(slot)'", "a storage texture needs '@storage_texture(slot)'"};
            if (annotation != EXPECTED[(uint32_t)resource->kind])
            {
                _fail_at(parser, keyword->location, HINTS[(uint32_t)resource->kind]);
                return false;
            }
            if (!_expect(parser, token_kind_t::semicolon, "';'"))
            {
                return false;
            }
            resource->index = parser->compiler->module.resources.length;
            if (!list_push(&parser->compiler->module.resources, resource))
            {
                return _parse_not_held(parser);
            }
            return true;
        }

        // "shared type name[N];"
        static bool _parse_shared(parser_t *parser)
        {
            token_t *keyword = _advance(parser); // shared
            shared_declaration_t *shared = _new<shared_declaration_t>(parser->compiler);
            if (!shared)
            {
                return _parse_not_held(parser);
            }
            shared->location = keyword->location;
            if (!_parse_type(parser, &shared->type, false))
            {
                return false;
            }
            if (_type_is_resource(shared->type))
            {
                _fail_at(parser, keyword->location, "shared memory holds values, not resources");
                return false;
            }
            if (!_expect_identifier(parser, &shared->name, &shared->name_location))
            {
                return false;
            }
            if (!_parse_array_suffix(parser, &shared->type))
            {
                return false;
            }
            if (_at(parser, token_kind_t::assign))
            {
                _fail_at(parser, keyword->location, "shared memory cannot be initialised; write it from the shader");
                return false;
            }
            if (!_expect(parser, token_kind_t::semicolon, "';'"))
            {
                return false;
            }
            shared->index = parser->compiler->module.shared.length;
            if (!list_push(&parser->compiler->module.shared, shared))
            {
                return _parse_not_held(parser);
            }
            return true;
        }

        static bool _parse_global_constant(parser_t *parser)
        {
            statement_t *declaration = _parse_declaration_statement(parser, true);
            if (!declaration)
            {
                return false;
            }
            variable_t *variable = _new<variable_t>(parser->compiler);
            if (!variable)
            {
                return _parse_not_held(parser);
            }
            variable->name = declaration->name;
            variable->type = declaration->declared_type;
            variable->kind = variable_kind_t::constant;
            variable->is_constant = true;
            variable->initializer = declaration->expression;
            variable->location = declaration->location;
            variable->name_location = declaration->name_location;
            if (!list_push(&parser->compiler->module.constants, variable))
            {
                return _parse_not_held(parser);
            }
            return true;
        }

        static bool _parse_function(parser_t *parser)
        {
            token_t *start = _peek(parser);
            function_t *function = _new<function_t>(parser->compiler);
            if (!function)
            {
                return _parse_not_held(parser);
            }
            function->location = start->location;
            if (!_parse_type(parser, &function->return_type, true))
            {
                return false;
            }
            if (!_expect_identifier(parser, &function->name, &function->name_location))
            {
                return false;
            }
            if (!_expect(parser, token_kind_t::left_parenthesis, "'(' (only functions, structs, uniforms, resources and constants can be declared at global scope)"))
            {
                return false;
            }
            list_init(&function->parameters, parser->compiler->allocator, 4);
            if (!_accept(parser, token_kind_t::right_parenthesis))
            {
                if (_accept_word(parser, "void") && _at(parser, token_kind_t::right_parenthesis))
                {
                    _advance(parser);
                }
                else
                {
                    for (;;)
                    {
                        parameter_t parameter = {};
                        parameter.location = _peek(parser)->location;
                        if (_accept_word(parser, "inout"))
                        {
                            parameter.qualifier = parameter_qualifier_t::inout;
                        }
                        else if (_accept_word(parser, "out"))
                        {
                            parameter.qualifier = parameter_qualifier_t::out;
                        }
                        else
                        {
                            _accept_word(parser, "in");
                        }
                        if (!_parse_type(parser, &parameter.type, false))
                        {
                            return false;
                        }
                        if (!_expect_identifier(parser, &parameter.name, &parameter.name_location))
                        {
                            return false;
                        }
                        if (_at(parser, token_kind_t::left_bracket))
                        {
                            _fail_at(parser, parameter.location, "array parameters are not supported; wrap the array in a struct");
                            return false;
                        }
                        if (!list_push(&function->parameters, parameter))
                        {
                            return _parse_not_held(parser);
                        }
                        if (_accept(parser, token_kind_t::comma))
                        {
                            continue;
                        }
                        if (!_expect(parser, token_kind_t::right_parenthesis, "')'"))
                        {
                            return false;
                        }
                        break;
                    }
                }
            }
            uint32_t annotation_values[3] = {};
            if (!_parse_annotation(parser, &function->annotation, annotation_values))
            {
                return false;
            }
            function->annotation_index = annotation_values[0];
            function->threadgroup_size[0] = annotation_values[0];
            function->threadgroup_size[1] = annotation_values[1];
            function->threadgroup_size[2] = annotation_values[2];
            if (_at(parser, token_kind_t::semicolon))
            {
                _fail_at(parser, start->location, "function prototypes are not needed; functions may be called before their definition");
                return false;
            }
            function->body = _parse_block(parser);
            if (!function->body)
            {
                return false;
            }
            function->index = parser->compiler->module.functions.length;
            if (!list_push(&parser->compiler->module.functions, function))
            {
                return _parse_not_held(parser);
            }
            return true;
        }

        bool _parse(compiler_t *compiler)
        {
            parser_t parser = {compiler, false};
            compiler->token_index = 0;
            list_init(&compiler->module.structures, compiler->allocator, 8);
            list_init(&compiler->module.uniform_blocks, compiler->allocator, 4);
            list_init(&compiler->module.resources, compiler->allocator, 8);
            list_init(&compiler->module.shared, compiler->allocator, 4);
            list_init(&compiler->module.functions, compiler->allocator, 8);
            list_init(&compiler->module.constants, compiler->allocator, 8);

            while (!_at(&parser, token_kind_t::end_of_file))
            {
                bool ok = false;
                if (_at_word(&parser, "struct"))
                {
                    ok = _parse_struct(&parser);
                }
                else if (_at_word(&parser, "uniform"))
                {
                    ok = _parse_uniform(&parser);
                }
                else if (_resource_type_kind(_peek(&parser)->text, nullptr))
                {
                    ok = _parse_resource(&parser);
                }
                else if (_at_word(&parser, "shared") || _at_word(&parser, "groupshared"))
                {
                    ok = _parse_shared(&parser);
                }
                else if (_at_word(&parser, "const"))
                {
                    ok = _parse_global_constant(&parser);
                }
                else if (_at_word(&parser, "cbuffer") || _at_word(&parser, "static"))
                {
                    _fail_at(&parser, _peek(&parser)->location, "use 'uniform name { ... } @uniform(n);' for constant buffers and 'const' for constants");
                    ok = false;
                }
                else
                {
                    ok = _parse_function(&parser);
                }
                if (!ok)
                {
                    return false;
                }
            }
            return !parser.failed;
        }
    } // namespace shaders
} // namespace pyco
