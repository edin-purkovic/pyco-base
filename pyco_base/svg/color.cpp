// color.cpp - the color syntaxes an SVG paint attribute may be written in.
//
// none, currentColor, #rgb / #rgba / #rrggbb / #rrggbbaa, rgb() and rgba() with either
// numbers or percentages, and the 148 CSS named colors. A name that is not one of them is
// an error rather than a silent black: a misspelt color that draws anyway is a bug that
// only shows up as "why is this the wrong shade".

#include "internal.h"

namespace pyco
{
    namespace svg
    {
        struct _named_color_t
        {
            const char *name;
            uint8_t red;
            uint8_t green;
            uint8_t blue;
        };

        // Sorted, so a lookup is a binary search rather than 148 comparisons - a compiler
        // run over a whole icon set does this once per paint attribute per file.
        static const _named_color_t NAMED_COLORS[] = {
            {"aliceblue", 240, 248, 255},
            {"antiquewhite", 250, 235, 215},
            {"aqua", 0, 255, 255},
            {"aquamarine", 127, 255, 212},
            {"azure", 240, 255, 255},
            {"beige", 245, 245, 220},
            {"bisque", 255, 228, 196},
            {"black", 0, 0, 0},
            {"blanchedalmond", 255, 235, 205},
            {"blue", 0, 0, 255},
            {"blueviolet", 138, 43, 226},
            {"brown", 165, 42, 42},
            {"burlywood", 222, 184, 135},
            {"cadetblue", 95, 158, 160},
            {"chartreuse", 127, 255, 0},
            {"chocolate", 210, 105, 30},
            {"coral", 255, 127, 80},
            {"cornflowerblue", 100, 149, 237},
            {"cornsilk", 255, 248, 220},
            {"crimson", 220, 20, 60},
            {"cyan", 0, 255, 255},
            {"darkblue", 0, 0, 139},
            {"darkcyan", 0, 139, 139},
            {"darkgoldenrod", 184, 134, 11},
            {"darkgray", 169, 169, 169},
            {"darkgreen", 0, 100, 0},
            {"darkgrey", 169, 169, 169},
            {"darkkhaki", 189, 183, 107},
            {"darkmagenta", 139, 0, 139},
            {"darkolivegreen", 85, 107, 47},
            {"darkorange", 255, 140, 0},
            {"darkorchid", 153, 50, 204},
            {"darkred", 139, 0, 0},
            {"darksalmon", 233, 150, 122},
            {"darkseagreen", 143, 188, 143},
            {"darkslateblue", 72, 61, 139},
            {"darkslategray", 47, 79, 79},
            {"darkslategrey", 47, 79, 79},
            {"darkturquoise", 0, 206, 209},
            {"darkviolet", 148, 0, 211},
            {"deeppink", 255, 20, 147},
            {"deepskyblue", 0, 191, 255},
            {"dimgray", 105, 105, 105},
            {"dimgrey", 105, 105, 105},
            {"dodgerblue", 30, 144, 255},
            {"firebrick", 178, 34, 34},
            {"floralwhite", 255, 250, 240},
            {"forestgreen", 34, 139, 34},
            {"fuchsia", 255, 0, 255},
            {"gainsboro", 220, 220, 220},
            {"ghostwhite", 248, 248, 255},
            {"gold", 255, 215, 0},
            {"goldenrod", 218, 165, 32},
            {"gray", 128, 128, 128},
            {"green", 0, 128, 0},
            {"greenyellow", 173, 255, 47},
            {"grey", 128, 128, 128},
            {"honeydew", 240, 255, 240},
            {"hotpink", 255, 105, 180},
            {"indianred", 205, 92, 92},
            {"indigo", 75, 0, 130},
            {"ivory", 255, 255, 240},
            {"khaki", 240, 230, 140},
            {"lavender", 230, 230, 250},
            {"lavenderblush", 255, 240, 245},
            {"lawngreen", 124, 252, 0},
            {"lemonchiffon", 255, 250, 205},
            {"lightblue", 173, 216, 230},
            {"lightcoral", 240, 128, 128},
            {"lightcyan", 224, 255, 255},
            {"lightgoldenrodyellow", 250, 250, 210},
            {"lightgray", 211, 211, 211},
            {"lightgreen", 144, 238, 144},
            {"lightgrey", 211, 211, 211},
            {"lightpink", 255, 182, 193},
            {"lightsalmon", 255, 160, 122},
            {"lightseagreen", 32, 178, 170},
            {"lightskyblue", 135, 206, 250},
            {"lightslategray", 119, 136, 153},
            {"lightslategrey", 119, 136, 153},
            {"lightsteelblue", 176, 196, 222},
            {"lightyellow", 255, 255, 224},
            {"lime", 0, 255, 0},
            {"limegreen", 50, 205, 50},
            {"linen", 250, 240, 230},
            {"magenta", 255, 0, 255},
            {"maroon", 128, 0, 0},
            {"mediumaquamarine", 102, 205, 170},
            {"mediumblue", 0, 0, 205},
            {"mediumorchid", 186, 85, 211},
            {"mediumpurple", 147, 112, 219},
            {"mediumseagreen", 60, 179, 113},
            {"mediumslateblue", 123, 104, 238},
            {"mediumspringgreen", 0, 250, 154},
            {"mediumturquoise", 72, 209, 204},
            {"mediumvioletred", 199, 21, 133},
            {"midnightblue", 25, 25, 112},
            {"mintcream", 245, 255, 250},
            {"mistyrose", 255, 228, 225},
            {"moccasin", 255, 228, 181},
            {"navajowhite", 255, 222, 173},
            {"navy", 0, 0, 128},
            {"oldlace", 253, 245, 230},
            {"olive", 128, 128, 0},
            {"olivedrab", 107, 142, 35},
            {"orange", 255, 165, 0},
            {"orangered", 255, 69, 0},
            {"orchid", 218, 112, 214},
            {"palegoldenrod", 238, 232, 170},
            {"palegreen", 152, 251, 152},
            {"paleturquoise", 175, 238, 238},
            {"palevioletred", 219, 112, 147},
            {"papayawhip", 255, 239, 213},
            {"peachpuff", 255, 218, 185},
            {"peru", 205, 133, 63},
            {"pink", 255, 192, 203},
            {"plum", 221, 160, 221},
            {"powderblue", 176, 224, 230},
            {"purple", 128, 0, 128},
            {"rebeccapurple", 102, 51, 153},
            {"red", 255, 0, 0},
            {"rosybrown", 188, 143, 143},
            {"royalblue", 65, 105, 225},
            {"saddlebrown", 139, 69, 19},
            {"salmon", 250, 128, 114},
            {"sandybrown", 244, 164, 96},
            {"seagreen", 46, 139, 87},
            {"seashell", 255, 245, 238},
            {"sienna", 160, 82, 45},
            {"silver", 192, 192, 192},
            {"skyblue", 135, 206, 235},
            {"slateblue", 106, 90, 205},
            {"slategray", 112, 128, 144},
            {"slategrey", 112, 128, 144},
            {"snow", 255, 250, 250},
            {"springgreen", 0, 255, 127},
            {"steelblue", 70, 130, 180},
            {"tan", 210, 180, 140},
            {"teal", 0, 128, 128},
            {"thistle", 216, 191, 216},
            {"tomato", 255, 99, 71},
            {"turquoise", 64, 224, 208},
            {"violet", 238, 130, 238},
            {"wheat", 245, 222, 179},
            {"white", 255, 255, 255},
            {"whitesmoke", 245, 245, 245},
            {"yellow", 255, 255, 0},
            {"yellowgreen", 154, 205, 50},
        };

        static bool _find_named_color(string_t name, color_t *color)
        {
            uint32_t low = 0;
            uint32_t high = (uint32_t)PYCO_COUNT_OF(NAMED_COLORS);
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                const _named_color_t &candidate = NAMED_COLORS[middle];
                uint32_t candidate_length = (uint32_t)strlen(candidate.name);
                uint32_t shortest = name.length < candidate_length ? name.length : candidate_length;
                int order = shortest ? memcmp(name.data, candidate.name, shortest) : 0;
                if (order == 0)
                {
                    if (name.length == candidate_length)
                    {
                        *color = color_rgb8(candidate.red, candidate.green, candidate.blue);
                        return true;
                    }
                    order = name.length < candidate_length ? -1 : 1;
                }
                if (order < 0)
                {
                    high = middle;
                }
                else
                {
                    low = middle + 1;
                }
            }
            return false;
        }

        static bool _hex_digit(char character, uint32_t *value)
        {
            if (character >= '0' && character <= '9')
            {
                *value = (uint32_t)(character - '0');
                return true;
            }
            if (character >= 'a' && character <= 'f')
            {
                *value = (uint32_t)(character - 'a') + 10;
                return true;
            }
            if (character >= 'A' && character <= 'F')
            {
                *value = (uint32_t)(character - 'A') + 10;
                return true;
            }
            return false;
        }

        static bool _parse_hex_color(string_t text, color_t *color)
        {
            uint32_t digits[8] = {};
            if (text.length != 4 && text.length != 5 && text.length != 7 && text.length != 9)
            {
                return false;
            }
            for (uint32_t index = 1; index < text.length; ++index)
            {
                if (!_hex_digit(text.data[index], &digits[index - 1]))
                {
                    return false;
                }
            }
            if (text.length <= 5) // #rgb and #rgba: each digit is doubled, so #f00 is #ff0000
            {
                uint32_t alpha = text.length == 5 ? digits[3] : 15;
                *color = color_rgb8((uint8_t)(digits[0] * 17), (uint8_t)(digits[1] * 17), (uint8_t)(digits[2] * 17), (uint8_t)(alpha * 17));
                return true;
            }
            uint32_t alpha = text.length == 9 ? digits[6] * 16 + digits[7] : 255;
            *color = color_rgb8((uint8_t)(digits[0] * 16 + digits[1]), (uint8_t)(digits[2] * 16 + digits[3]),
                                (uint8_t)(digits[4] * 16 + digits[5]), (uint8_t)alpha);
            return true;
        }

        // rgb(r, g, b) / rgba(r, g, b, a). Channels are 0-255 or percentages; alpha is 0-1
        // or a percentage. CSS's space-separated form with a slash before alpha is accepted
        // too, since the separator scanner treats both alike.
        static bool _parse_rgb_color(string_t text, color_t *color)
        {
            uint32_t open = 0;
            while (open < text.length && text.data[open] != '(')
            {
                open++;
            }
            if (open >= text.length || text.data[text.length - 1] != ')')
            {
                return false;
            }
            attribute_t holder = {};
            holder.value = {text.data + open + 1, text.length - open - 2};
            scanner_t scanner = _scanner(holder);
            float32_t channels[4] = {0, 0, 0, 1};
            uint32_t count = 0;
            while (count < 4)
            {
                _skip_separators(&scanner);
                while (!_at_end(scanner) && scanner.text[scanner.offset] == '/')
                {
                    scanner.offset++;
                    _skip_separators(&scanner);
                }
                if (_at_end(scanner))
                {
                    break;
                }
                float32_t value = 0.0f;
                if (!_read_number(&scanner, &value))
                {
                    return false;
                }
                bool percentage = !_at_end(scanner) && scanner.text[scanner.offset] == '%';
                if (percentage)
                {
                    scanner.offset++;
                }
                if (count < 3)
                {
                    channels[count] = percentage ? value / 100.0f : value / 255.0f;
                }
                else
                {
                    channels[count] = percentage ? value / 100.0f : value;
                }
                count++;
            }
            if (count < 3)
            {
                return false;
            }
            _skip_separators(&scanner);
            if (!_at_end(scanner))
            {
                return false;
            }
            for (uint32_t index = 0; index < 4; ++index)
            {
                channels[index] = clamp(channels[index], 0.0f, 1.0f);
            }
            *color = {channels[0], channels[1], channels[2], channels[3]};
            return true;
        }

        bool _parse_color(parser_t *parser, const attribute_t &attribute, string_t text, color_t *color, paint_source_t *source)
        {
            while (text.length > 0 && (text.data[0] == ' ' || text.data[0] == '\t' || text.data[0] == '\n' || text.data[0] == '\r'))
            {
                text.data++;
                text.length--;
            }
            while (text.length > 0 && (text.data[text.length - 1] == ' ' || text.data[text.length - 1] == '\t' ||
                                       text.data[text.length - 1] == '\n' || text.data[text.length - 1] == '\r'))
            {
                text.length--;
            }

            *source = paint_source_t::color;
            if (string_equals(text, string("none")))
            {
                *source = paint_source_t::none;
                return true;
            }
            if (string_equals(text, string("currentColor")) || string_equals(text, string("currentcolor")))
            {
                *source = paint_source_t::current_color;
                return true;
            }
            if (text.length > 0 && text.data[0] == '#')
            {
                if (_parse_hex_color(text, color))
                {
                    return true;
                }
                _error_at(parser, attribute, "'%.*s' is not a hex color; expected #rgb, #rgba, #rrggbb or #rrggbbaa",
                          (int)text.length, text.data);
                return false;
            }
            if (text.length > 4 && (memcmp(text.data, "rgb(", 4) == 0 || memcmp(text.data, "rgba(", 5) == 0))
            {
                if (_parse_rgb_color(text, color))
                {
                    return true;
                }
                _error_at(parser, attribute, "'%.*s' is not a valid rgb() color", (int)text.length, text.data);
                return false;
            }
            if (_find_named_color(text, color))
            {
                return true;
            }
            // url(#gradient) lands here, and saying so beats "unknown color name".
            if (text.length > 4 && memcmp(text.data, "url(", 4) == 0)
            {
                _error_at(parser, attribute, "paint servers (gradients, patterns) are not supported: '%.*s'", (int)text.length, text.data);
                return false;
            }
            _error_at(parser, attribute, "unknown color '%.*s'", (int)text.length, text.data);
            return false;
        }
    } // namespace svg
} // namespace pyco
