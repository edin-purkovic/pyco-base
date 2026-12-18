// encoding.cpp - what a file is, told from its bytes: its encoding, UTF-16 to UTF-8 and back, and
// the indentation it is written with. Pure: bytes in, an answer out, nothing of a
// buffer or an editor.

#include "internal.h"

namespace pyco
{
    namespace text
    {
        // ---- the encoding ----------------------------------------------------------------------

        text_encoding_t detect_encoding(const void *bytes, size_t length, uint32_t *bom_length)
        {
            const uint8_t *data = (const uint8_t *)bytes;
            uint32_t mark = 0;
            text_encoding_t encoding = text_encoding_t::utf8;
            // UTF-32's marks first: FF FE 00 00 begins with UTF-16 LE's.
            if (length >= 4 && ((data[0] == 0xff && data[1] == 0xfe && data[2] == 0 && data[3] == 0) || (data[0] == 0 && data[1] == 0 && data[2] == 0xfe && data[3] == 0xff)))
            {
                encoding = text_encoding_t::binary;
                mark = 4;
            }
            else if (length >= 3 && data[0] == 0xef && data[1] == 0xbb && data[2] == 0xbf)
            {
                mark = 3;
            }
            else if (length >= 2 && data[0] == 0xff && data[1] == 0xfe)
            {
                encoding = text_encoding_t::utf16_le;
                mark = 2;
            }
            else if (length >= 2 && data[0] == 0xfe && data[1] == 0xff)
            {
                encoding = text_encoding_t::utf16_be;
                mark = 2;
            }
            else
            {
                // No mark: a NUL decides. Every odd byte a NUL and no even one is UTF-16 LE's ASCII,
                // the reverse BE's; a NUL anywhere else is binary.
                bool could_be_le = true;
                bool could_be_be = true;
                bool zero = false;
                size_t sniffed = length < TEXT_SNIFF_BYTES ? length : TEXT_SNIFF_BYTES;
                for (size_t index = 0; index < sniffed; index++)
                {
                    bool odd = (index & 1) != 0;
                    bool is_zero = data[index] == 0;
                    zero = zero || is_zero;
                    could_be_le = could_be_le && odd == is_zero;
                    could_be_be = could_be_be && odd != is_zero;
                    if (is_zero && !could_be_le && !could_be_be)
                    {
                        break;
                    }
                }
                if (zero)
                {
                    encoding = could_be_le ? text_encoding_t::utf16_le : (could_be_be ? text_encoding_t::utf16_be : text_encoding_t::binary);
                }
            }
            if (bom_length)
            {
                *bom_length = mark;
            }
            return encoding;
        }

        // ---- UTF-16 <-> UTF-8 --------------------------------------------------------------------

        static uint32_t _unit(const uint8_t *data, bool big_endian) { return big_endian ? ((uint32_t)data[0] << 8) | data[1] : ((uint32_t)data[1] << 8) | data[0]; }

        // The next codepoint of UTF-16 at `*at`, and where the one after it starts; U+FFFD for an
        // unpaired surrogate or a last byte alone.
        static uint32_t _next_utf16(const uint8_t *data, size_t length, bool big_endian, size_t *at, bool *replaced)
        {
            if (*at + 2 > length)
            {
                *at = length; // a byte with no second
                *replaced = true;
                return REPLACEMENT_CHARACTER;
            }
            uint32_t unit = _unit(data + *at, big_endian);
            *at += 2;
            if (unit >= 0xd800 && unit <= 0xdbff)
            {
                uint32_t low = *at + 2 <= length ? _unit(data + *at, big_endian) : 0;
                if (low >= 0xdc00 && low <= 0xdfff)
                {
                    *at += 2;
                    return 0x10000 + ((unit - 0xd800) << 10) + (low - 0xdc00);
                }
                *replaced = true; // a high surrogate whose low one is not there: the next unit is read for itself
                return REPLACEMENT_CHARACTER;
            }
            if (unit >= 0xdc00 && unit <= 0xdfff)
            {
                *replaced = true;
                return REPLACEMENT_CHARACTER;
            }
            return unit;
        }

        string_t utf16_to_utf8(const void *bytes, size_t length, bool big_endian, allocator_t *allocator, bool *replaced)
        {
            const uint8_t *data = (const uint8_t *)bytes;
            bool lost = false;
            // Measured first, then written: the text is the size it is, and a guess at it is a copy.
            size_t size = 0;
            char scratch[4];
            for (size_t at = 0; at < length;)
            {
                size += encode(_next_utf16(data, length, big_endian, &at, &lost), scratch);
            }
            if (size > UINT32_MAX)
            {
                set_error("text: utf16_to_utf8: %zu bytes of UTF-16 are %zu of UTF-8, more than a string holds", length, size);
                return {};
            }
            char *text = (char *)allocate(allocator, size + 1, 1);
            if (!text)
            {
                set_error("text: utf16_to_utf8: the room for %zu bytes of UTF-8 was refused", size);
                return {};
            }
            size_t written = 0;
            for (size_t at = 0; at < length;)
            {
                written += encode(_next_utf16(data, length, big_endian, &at, &lost), text + written);
            }
            text[written] = 0;
            if (replaced)
            {
                *replaced = lost;
            }
            return {text, (uint32_t)written};
        }

        bool decode_text(const void *bytes, size_t length, allocator_t *allocator, decoded_text_t *out)
        {
            *out = {};
            uint32_t mark = 0;
            out->encoding = detect_encoding(bytes, length, &mark);
            if (out->encoding == text_encoding_t::binary)
            {
                mark = 0; // its bytes as they are: a mark of an encoding it is not read in (UTF-32's) stays in the text
            }
            out->bom = mark > 0;
            const char *text = (const char *)bytes + mark;
            size_t text_length = length - mark;
            if (out->encoding == text_encoding_t::utf16_le || out->encoding == text_encoding_t::utf16_be)
            {
                out->text = utf16_to_utf8(text, text_length, out->encoding == text_encoding_t::utf16_be, allocator, &out->replaced);
                out->converted = out->text.data != nullptr;
                out->_allocator = allocator;
                return out->converted; // the conversion set the error: longer than a string holds, or its room refused
            }
            if (text_length > UINT32_MAX)
            {
                set_error("text: decode_text: %zu bytes, more than a string holds", text_length);
                return false;
            }
            out->text = {text, (uint32_t)text_length};
            return true;
        }

        void decoded_text_free(decoded_text_t *decoded)
        {
            if (decoded->converted)
            {
                free(decoded->_allocator, (void *)decoded->text.data, (size_t)decoded->text.length + 1);
            }
            *decoded = {};
        }

        static uint32_t _put_unit(uint8_t *out, uint32_t unit, bool big_endian)
        {
            out[big_endian ? 0 : 1] = (uint8_t)(unit >> 8);
            out[big_endian ? 1 : 0] = (uint8_t)(unit & 0xff);
            return 2;
        }

        static uint32_t _put_codepoint(uint8_t *out, uint32_t codepoint, bool big_endian)
        {
            if (codepoint < 0x10000)
            {
                return _put_unit(out, codepoint, big_endian);
            }
            uint32_t value = codepoint - 0x10000;
            _put_unit(out, 0xd800 + (value >> 10), big_endian);
            _put_unit(out + 2, 0xdc00 + (value & 0x3ff), big_endian);
            return 4;
        }

        // How many bytes the sequence a lead byte begins is; 1 for a byte that begins none.
        static uint32_t _sequence_length(uint8_t lead) { return lead >= 0xc2 && lead <= 0xdf ? 2 : (lead >= 0xe0 && lead <= 0xef ? 3 : (lead >= 0xf0 && lead <= 0xf4 ? 4 : 1)); }

        uint32_t utf16_write(utf16_writer_t *writer, string_t chunk, bool last, uint8_t *out)
        {
            uint32_t written = 0;
            uint32_t at = 0;
            for (;;)
            {
                // While what the last chunk ended inside is being read, the text is read through a
                // window - the carried bytes and as many of this chunk's as a sequence can still need -
                // so a sequence across the seam decodes as it does in the whole text.
                uint8_t window[PYCO_COUNT_OF(writer->pending) + 3];
                string_t text = chunk;
                uint32_t offset = at;
                if (writer->pending_length)
                {
                    uint32_t length = 0;
                    for (uint32_t index = 0; index < writer->pending_length; index++)
                    {
                        window[length++] = writer->pending[index];
                    }
                    for (uint32_t index = at; index < chunk.length && length < PYCO_COUNT_OF(window); index++)
                    {
                        window[length++] = (uint8_t)chunk.data[index];
                    }
                    text = {(const char *)window, length};
                    offset = 0;
                }
                if (offset >= text.length)
                {
                    break;
                }
                if (offset + _sequence_length((uint8_t)text.data[offset]) > text.length && !last)
                {
                    // The text so far ends inside a sequence: carried to the next chunk, where the rest of it is.
                    uint32_t carried = 0;
                    for (uint32_t index = offset; index < text.length; index++)
                    {
                        writer->pending[carried++] = (uint8_t)text.data[index];
                    }
                    writer->pending_length = carried;
                    break;
                }
                uint32_t codepoint = 0;
                uint32_t used = decode(text, offset, &codepoint) - offset;
                writer->replaced = writer->replaced || (codepoint == REPLACEMENT_CHARACTER && used == 1); // U+FFFD in the text is three bytes, and the text's own
                written += _put_codepoint(out + written, codepoint, writer->big_endian);
                if (used < writer->pending_length)
                {
                    for (uint32_t index = used; index < writer->pending_length; index++)
                    {
                        writer->pending[index - used] = writer->pending[index];
                    }
                    writer->pending_length -= used;
                }
                else
                {
                    at += used - writer->pending_length;
                    writer->pending_length = 0;
                }
            }
            return written;
        }

        // ---- the indentation -----------------------------------------------------------------------

        // The text the guess reads: a string, or a buffer however its pieces lie. One algorithm over
        // both - a line is where it starts and how long it is, and every byte is read by its offset -
        // so an edited document is guessed exactly as the same text in one piece would be.
        struct _indentation_text_t
        {
            string_t text;
            const buffer_t *buffer; // the buffer form; null for the string form
        };

        struct _indentation_line_t
        {
            uint32_t start, length; // the line's bytes, without its \r\n
        };

        static char _byte(const _indentation_text_t &source, uint32_t offset) { return source.buffer ? buffer_at(*source.buffer, offset) : source.text.data[offset]; }

        struct _spaces_difference_t
        {
            uint32_t spaces;
            bool alignment;
        };

        // VS Code's spacesDiff: the indentation two neighbouring content lines differ by, in spaces -
        // past the part they share, both made of one kind only - or by tabs into spaces where both
        // kinds changed in step; and whether the difference looks like aligning under the line above
        // (that line ends in a comma and the new indentation ends where a space of it is). The line
        // above is read past its own indentation, as VS Code reads it: by offset, never a copy.
        static _spaces_difference_t _spaces_difference(const _indentation_text_t &source, _indentation_line_t above, uint32_t above_indent, _indentation_line_t line, uint32_t line_indent)
        {
            _spaces_difference_t result = {};
            uint32_t shared = 0;
            while (shared < above_indent && shared < line_indent && _byte(source, above.start + shared) == _byte(source, line.start + shared))
            {
                shared++;
            }
            uint32_t above_spaces = 0;
            uint32_t above_tabs = 0;
            for (uint32_t index = shared; index < above_indent; index++)
            {
                if (_byte(source, above.start + index) == ' ')
                {
                    above_spaces++;
                }
                else
                {
                    above_tabs++;
                }
            }
            uint32_t line_spaces = 0;
            uint32_t line_tabs = 0;
            for (uint32_t index = shared; index < line_indent; index++)
            {
                if (_byte(source, line.start + index) == ' ')
                {
                    line_spaces++;
                }
                else
                {
                    line_tabs++;
                }
            }
            if ((above_spaces && above_tabs) || (line_spaces && line_tabs))
            {
                return result;
            }
            uint32_t tabs = above_tabs > line_tabs ? above_tabs - line_tabs : line_tabs - above_tabs;
            uint32_t spaces = above_spaces > line_spaces ? above_spaces - line_spaces : line_spaces - above_spaces;
            if (tabs == 0)
            {
                result.spaces = spaces;
                if (spaces && line_spaces >= 1 && line_spaces - 1 < above.length && line_spaces < line.length)
                {
                    if (_byte(source, line.start + line_spaces) != ' ' && _byte(source, above.start + line_spaces - 1) == ' ' && _byte(source, above.start + above.length - 1) == ',')
                    {
                        result.alignment = true; // `const a = b + c,` then `      d = b - c;`
                    }
                }
                return result;
            }
            if (spaces % tabs == 0)
            {
                result.spaces = spaces / tabs;
            }
            return result;
        }

        static indentation_t _detect_indentation(const _indentation_text_t &source, indentation_t fallback, bool *found)
        {
            constexpr uint32_t GUESSES[] = {2, 4, 6, 8, 3, 5, 7}; // the even widths first: a tie goes to them
            constexpr uint32_t WIDEST = 8;
            uint32_t scores[WIDEST + 1] = {};
            uint32_t tab_lines = 0;
            uint32_t space_lines = 0;
            _indentation_line_t above = {};
            uint32_t above_indent = 0;
            uint32_t length = source.buffer ? buffer_length(*source.buffer) : source.text.length;
            uint32_t lines = 0;
            if (source.buffer)
            {
                lines = buffer_line_count(*source.buffer);
            }
            uint32_t at = 0;
            bool more = true;
            for (uint32_t line_index = 0; line_index < INDENTATION_GUESS_LINES && more; line_index++)
            {
                // The line from `at` to its line feed, or to the end: the last line has none.
                uint32_t end = length;
                if (source.buffer)
                {
                    end = line_index + 1 < lines ? buffer_line_offset(*source.buffer, line_index + 1) - 1 : length;
                }
                else
                {
                    const char *feed = at < length ? (const char *)memchr(source.text.data + at, '\n', length - at) : nullptr;
                    end = feed ? (uint32_t)(feed - source.text.data) : length;
                }
                more = end < length;
                _indentation_line_t line = {at, end - at};
                if (line.length && _byte(source, line.start + line.length - 1) == '\r')
                {
                    line.length--;
                }
                at = end + 1;
                uint32_t indent = 0;
                uint32_t spaces = 0;
                uint32_t tabs = 0;
                while (indent < line.length)
                {
                    char character = _byte(source, line.start + indent);
                    if (character != ' ' && character != '\t')
                    {
                        break;
                    }
                    tabs += character == '\t' ? 1 : 0;
                    spaces += character == ' ' ? 1 : 0;
                    indent++;
                }
                if (indent == line.length)
                {
                    continue; // blank, or only whitespace: says nothing
                }
                if (tabs)
                {
                    tab_lines++;
                }
                else if (spaces > 1)
                {
                    space_lines++;
                }
                _spaces_difference_t difference = _spaces_difference(source, above, above_indent, line, indent);
                if (difference.alignment && !(!fallback.tabs && fallback.width == difference.spaces))
                {
                    continue; // aligning, not indenting - unless it is exactly what spaces would indent by
                }
                if (difference.spaces <= WIDEST)
                {
                    scores[difference.spaces]++;
                }
                above = line;
                above_indent = indent;
            }
            indentation_t result = fallback;
            if (found)
            {
                *found = tab_lines != space_lines;
            }
            if (tab_lines != space_lines)
            {
                result.tabs = tab_lines > space_lines;
            }
            if (!result.tabs)
            {
                uint32_t best = 0;
                for (uint32_t guess = 0; guess < PYCO_COUNT_OF(GUESSES); guess++)
                {
                    if (scores[GUESSES[guess]] > best)
                    {
                        best = scores[GUESSES[guess]];
                        result.width = GUESSES[guess];
                    }
                }
                if (result.width == 4 && scores[4] > 0 && scores[2] > 0 && 3 * scores[2] >= 2 * scores[4])
                {
                    result.width = 2; // two over four where it has two thirds of four's: YAML nests by both
                }
            }
            return result;
        }

        indentation_t detect_indentation(string_t text, indentation_t fallback, bool *found) { return _detect_indentation({text, nullptr}, fallback, found); }

        indentation_t detect_indentation(const buffer_t &buffer, indentation_t fallback, bool *found) { return _detect_indentation({{}, &buffer}, fallback, found); }
    } // namespace text
} // namespace pyco
