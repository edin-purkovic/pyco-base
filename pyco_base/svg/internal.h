#pragma once
// internal.h - shared between the SVG front end's .cpp files. Never public.

#include "pyco_svg.h"

namespace pyco
{
    namespace svg
    {
        // An element with more attributes than this is malformed rather than ambitious; the
        // fixed array keeps the walk allocation-free, which matters when a compiler run
        // parses thousands of files.
        constexpr uint32_t MAXIMUM_ATTRIBUTES = 64;
        // Nesting depth. Real icon sets are two or three deep; the cap is what stops a
        // crafted file from recursing the walker off the stack.
        constexpr uint32_t MAXIMUM_DEPTH = 64;
        // Longest number text accepted anywhere. Enough for any float64 in full.
        constexpr uint32_t MAXIMUM_NUMBER = 64;

        struct attribute_t
        {
            string_t name;
            string_t value;
            uint32_t line;
            uint32_t column; // of the value, so a diagnostic points at the text that is wrong
        };

        struct element_t
        {
            string_t name;
            attribute_t attributes[MAXIMUM_ATTRIBUTES];
            uint32_t attribute_count;
            bool self_closing;
            uint32_t line;
            uint32_t column;
        };

        enum class node_t : uint32_t
        {
            end = 0, // end of the document
            open,    // <name ...> or <name ... />
            close,   // </name>
        };

        struct parser_t
        {
            const char *text;
            size_t length;
            size_t offset;
            uint32_t line;          // 1-based
            size_t line_offset;     // where the current line starts, for columns
            const char *name;       // file name for diagnostics
            allocator_t *allocator; // the caller's, for geometry that outlives the parse
            allocator_t *arena;     // the result's arena, for messages and decoded text
            list_t<char> messages;
            uint32_t error_count;
        };

        // ---- xml.cpp -------------------------------------------------------------------

        uint32_t _column_at(const parser_t &parser, size_t offset);
        void _error(parser_t *parser, uint32_t line, uint32_t column, const char *format, ...) PYCO_PRINTF_LIKE(4, 5);
        void _error_at(parser_t *parser, const attribute_t &attribute, const char *format, ...) PYCO_PRINTF_LIKE(3, 4);

        // Reads the next node. `element` is filled for `open` and its name for `close`.
        // False means a malformed document; the error is already recorded.
        bool _read_node(parser_t *parser, node_t *node, element_t *element);
        // Consumes everything up to and including the close tag matching an open element.
        bool _skip_children(parser_t *parser, const element_t &element);

        const attribute_t *_find_attribute(const element_t &element, const char *name);

        // ---- geometry.cpp --------------------------------------------------------------

        // A cursor over one attribute's value, which is where every number in SVG lives.
        struct scanner_t
        {
            const char *text;
            uint32_t length;
            uint32_t offset;
        };

        scanner_t _scanner(const attribute_t &attribute);
        void _skip_separators(scanner_t *scanner); // whitespace and commas, SVG's "wsp comma wsp"
        bool _at_end(const scanner_t &scanner);
        bool _read_number(scanner_t *scanner, float32_t *value);
        bool _read_flag(scanner_t *scanner, bool *value); // an arc flag: one '0' or '1', separators optional

        bool _parse_path_data(parser_t *parser, const attribute_t &attribute, shapes::path_t *path);
        bool _parse_transform(parser_t *parser, const attribute_t &attribute, shapes::transform_t *transform);
        // A length with an optional CSS absolute unit (px em-free: px pt pc in cm mm, and a
        // bare number). Percentages are refused - an icon that sizes itself against a
        // viewport pyco base does not have is not something to guess at.
        bool _parse_length(parser_t *parser, const attribute_t &attribute, float32_t *value);
        bool _parse_number_list(parser_t *parser, const attribute_t &attribute, float32_t *values, uint32_t capacity, uint32_t *count);

        // ---- color.cpp -----------------------------------------------------------------

        enum class paint_source_t : uint32_t
        {
            color = 0,    // an actual color
            none,         // "none": do not paint at all
            current_color // "currentColor": tinted where it is drawn
        };

        bool _parse_color(parser_t *parser, const attribute_t &attribute, string_t text, color_t *color, paint_source_t *source);
    } // namespace svg
} // namespace pyco
