// lexer.cpp - source text to tokens.

#include "internal.h"
#include <stdlib.h>

namespace pyco
{
    namespace shaders
    {
        static bool _is_identifier_start(char character) { return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || character == '_'; }
        static bool _is_digit(char character) { return character >= '0' && character <= '9'; }
        static bool _is_hex_digit(char character) { return _is_digit(character) || (character >= 'a' && character <= 'f') || (character >= 'A' && character <= 'F'); }
        static bool _is_identifier_character(char character) { return _is_identifier_start(character) || _is_digit(character); }

        struct lexer_t
        {
            compiler_t *compiler;
            const char *text;
            uint32_t length;
            uint32_t index;
            uint32_t line;
            uint32_t line_start;
        };

        static location_t _location(lexer_t *lexer, uint32_t index) { return {lexer->line, index - lexer->line_start + 1}; }

        static void _push(lexer_t *lexer, token_kind_t kind, uint32_t start, uint32_t end)
        {
            token_t token = {};
            token.kind = kind;
            token.text = {lexer->text + start, end - start};
            token.location = _location(lexer, start);
            if (!list_push(&lexer->compiler->tokens, token))
            {
                _compiler_not_held(lexer->compiler); // said once; the lexer stops at its next loop
            }
        }

        struct operator_entry_t
        {
            const char *text;
            token_kind_t kind;
        };

        // longest first so that ">>=" wins over ">>" and ">"
        static const operator_entry_t OPERATORS[] = {
            {"<<=", token_kind_t::shift_left_assign},
            {">>=", token_kind_t::shift_right_assign},
            {"++", token_kind_t::increment},
            {"--", token_kind_t::decrement},
            {"+=", token_kind_t::plus_assign},
            {"-=", token_kind_t::minus_assign},
            {"*=", token_kind_t::star_assign},
            {"/=", token_kind_t::slash_assign},
            {"%=", token_kind_t::percent_assign},
            {"&=", token_kind_t::and_assign},
            {"|=", token_kind_t::or_assign},
            {"^=", token_kind_t::xor_assign},
            {"==", token_kind_t::equal},
            {"!=", token_kind_t::not_equal},
            {"<=", token_kind_t::less_equal},
            {">=", token_kind_t::greater_equal},
            {"&&", token_kind_t::logical_and},
            {"||", token_kind_t::logical_or},
            {"<<", token_kind_t::shift_left},
            {">>", token_kind_t::shift_right},
            {"@", token_kind_t::at},
            {"(", token_kind_t::left_parenthesis},
            {")", token_kind_t::right_parenthesis},
            {"{", token_kind_t::left_brace},
            {"}", token_kind_t::right_brace},
            {"[", token_kind_t::left_bracket},
            {"]", token_kind_t::right_bracket},
            {",", token_kind_t::comma},
            {";", token_kind_t::semicolon},
            {".", token_kind_t::dot},
            {":", token_kind_t::colon},
            {"?", token_kind_t::question},
            {"+", token_kind_t::plus},
            {"-", token_kind_t::minus},
            {"*", token_kind_t::star},
            {"/", token_kind_t::slash},
            {"%", token_kind_t::percent},
            {"=", token_kind_t::assign},
            {"<", token_kind_t::less},
            {">", token_kind_t::greater},
            {"!", token_kind_t::logical_not},
            {"~", token_kind_t::bitwise_not},
            {"&", token_kind_t::bitwise_and},
            {"|", token_kind_t::bitwise_or},
            {"^", token_kind_t::bitwise_xor},
        };

        static bool _lex_number(lexer_t *lexer)
        {
            const char *text = lexer->text;
            uint32_t start = lexer->index;
            uint32_t index = start;
            bool is_float = false;
            bool is_hex = false;

            if (text[index] == '0' && (text[index + 1] == 'x' || text[index + 1] == 'X'))
            {
                is_hex = true;
                index += 2;
                while (_is_hex_digit(text[index]))
                {
                    index++;
                }
            }
            else
            {
                while (_is_digit(text[index]))
                {
                    index++;
                }
                if (text[index] == '.')
                {
                    is_float = true;
                    index++;
                    while (_is_digit(text[index]))
                    {
                        index++;
                    }
                }
                if (text[index] == 'e' || text[index] == 'E')
                {
                    uint32_t exponent_index = index + 1;
                    if (text[exponent_index] == '+' || text[exponent_index] == '-')
                    {
                        exponent_index++;
                    }
                    if (_is_digit(text[exponent_index]))
                    {
                        is_float = true;
                        index = exponent_index;
                        while (_is_digit(text[index]))
                        {
                            index++;
                        }
                    }
                }
            }

            uint32_t digits_end = index;
            token_t token = {};
            token.location = _location(lexer, start);
            if (is_float || text[index] == 'f' || text[index] == 'F')
            {
                if (is_hex)
                {
                    _error(lexer->compiler, token.location, "hexadecimal float literals are not supported");
                    return false;
                }
                if (text[index] == 'f' || text[index] == 'F')
                {
                    index++;
                }
                token.kind = token_kind_t::float_literal;
                // Not strtod: it reads the process locale, where ',' is the decimal
                // separator, and a .psl always writes '.'. string_to_float64 is C-locale.
                string_to_float64(text + start, &token.float_value);
            }
            else
            {
                unsigned long long value = strtoull(text + start, nullptr, is_hex ? 16 : 10);
                if (text[index] == 'u' || text[index] == 'U')
                {
                    index++;
                    token.kind = token_kind_t::uint_literal;
                    if (value > 0xFFFFFFFFull)
                    {
                        _error(lexer->compiler, token.location, "integer literal does not fit in 32 bits");
                        return false;
                    }
                }
                else
                {
                    token.kind = token_kind_t::int_literal;
                    if (value > 0x7FFFFFFFull)
                    {
                        _error(lexer->compiler, token.location, "integer literal does not fit in int (use the 'u' suffix for uint)");
                        return false;
                    }
                }
                token.int_value = (int64_t)value;
            }
            if (_is_identifier_character(text[index]) || text[index] == '.')
            {
                _error(lexer->compiler, _location(lexer, index), "malformed number");
                return false;
            }
            token.text = {text + start, digits_end - start}; // spelling without suffix
            if (!list_push(&lexer->compiler->tokens, token))
            {
                _compiler_not_held(lexer->compiler);
                return false;
            }
            lexer->index = index;
            return true;
        }

        bool _lex(compiler_t *compiler)
        {
            lexer_t lexer = {};
            lexer.compiler = compiler;
            lexer.text = compiler->source;
            lexer.length = compiler->source_length;
            lexer.line = 1;
            list_init(&compiler->tokens, compiler->allocator, compiler->source_length / 4 + 16);

            const char *text = lexer.text;
            while (lexer.index < lexer.length)
            {
                if (compiler->not_held)
                {
                    return false; // a token was refused: what follows would be lexed into a list one short
                }
                char character = text[lexer.index];
                if (character == '\n')
                {
                    lexer.index++;
                    lexer.line++;
                    lexer.line_start = lexer.index;
                    continue;
                }
                if (character == ' ' || character == '\t' || character == '\r')
                {
                    lexer.index++;
                    continue;
                }
                if (character == '/' && text[lexer.index + 1] == '/')
                {
                    while (lexer.index < lexer.length && text[lexer.index] != '\n')
                    {
                        lexer.index++;
                    }
                    continue;
                }
                if (character == '/' && text[lexer.index + 1] == '*')
                {
                    location_t start = _location(&lexer, lexer.index);
                    lexer.index += 2;
                    bool closed = false;
                    while (lexer.index < lexer.length)
                    {
                        if (text[lexer.index] == '*' && text[lexer.index + 1] == '/')
                        {
                            lexer.index += 2;
                            closed = true;
                            break;
                        }
                        if (text[lexer.index] == '\n')
                        {
                            lexer.line++;
                            lexer.line_start = lexer.index + 1;
                        }
                        lexer.index++;
                    }
                    if (!closed)
                    {
                        _error(compiler, start, "unterminated block comment");
                        return false;
                    }
                    continue;
                }
                if (_is_identifier_start(character))
                {
                    uint32_t start = lexer.index;
                    while (lexer.index < lexer.length && _is_identifier_character(text[lexer.index]))
                    {
                        lexer.index++;
                    }
                    if (lexer.index - start > MAXIMUM_IDENTIFIER_BYTES)
                    {
                        // **The language's bound on a name**: everything that spells one - a type, a
                        // message, a symbol, an emitted name - is bounded by it, so it is refused here, where every name
                        // the compiler sees is first read.
                        _error(compiler, _location(&lexer, start), "an identifier holds at most %u bytes", MAXIMUM_IDENTIFIER_BYTES);
                        return false;
                    }
                    _push(&lexer, token_kind_t::identifier, start, lexer.index);
                    continue;
                }
                if (_is_digit(character) || (character == '.' && _is_digit(text[lexer.index + 1])))
                {
                    if (!_lex_number(&lexer))
                    {
                        return false;
                    }
                    continue;
                }
                bool matched = false;
                for (uint32_t operator_index = 0; operator_index < PYCO_COUNT_OF(OPERATORS); operator_index++)
                {
                    const operator_entry_t &entry = OPERATORS[operator_index];
                    uint32_t entry_length = (uint32_t)strlen(entry.text);
                    if (lexer.index + entry_length <= lexer.length && memcmp(text + lexer.index, entry.text, entry_length) == 0)
                    {
                        _push(&lexer, entry.kind, lexer.index, lexer.index + entry_length);
                        lexer.index += entry_length;
                        matched = true;
                        break;
                    }
                }
                if (!matched)
                {
                    if (character >= 32 && character < 127)
                    {
                        _error(compiler, _location(&lexer, lexer.index), "unexpected character '%c'", character);
                    }
                    else
                    {
                        _error(compiler, _location(&lexer, lexer.index), "unexpected byte 0x%02x", (unsigned char)character);
                    }
                    return false;
                }
            }
            token_t end = {};
            end.kind = token_kind_t::end_of_file;
            end.location = _location(&lexer, lexer.index);
            end.text = string("end of file");
            if (!list_push(&compiler->tokens, end))
            {
                _compiler_not_held(compiler); // the parser reads to this token: refused, nothing is parsed
                return false;
            }
            return !compiler->not_held;
        }
    } // namespace shaders
} // namespace pyco
