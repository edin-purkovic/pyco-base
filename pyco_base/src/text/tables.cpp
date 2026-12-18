// tables.cpp - the tables of a font file pyco base reads itself: the table directory, the cmap,
// hhea, hmtx, maxp and name, for every file face. stb_truetype opens only a face with outlines - glyf and loca, or CFF -
// and is asked here only what needs them: a glyph's shape and whether it has one, and the old `kern` table. A face whose
// file holds bitmaps alone (Noto Color Emoji's CBDT) is one stb refuses to open, and these tables are all such a face
// has; one reader of each serves both kinds, so no question about a face is answered two ways.
//
// Read-only over the bytes, every read bounds-checked against the file's size (`_font_bytes_t`): a damaged file reads
// as one that says nothing where it is damaged. Any thread.

#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace text
    {
        uint32_t _table_offset(const _font_bytes_t &font, uint32_t font_offset, const char *tag)
        {
            uint32_t table_count = _count_within(font, font_offset + 12, 16, _u16_at(font, font_offset + 4));
            for (uint32_t table_index = 0; table_index < table_count; table_index++)
            {
                uint32_t record = font_offset + 12 + 16 * table_index;
                if (record > font.size || font.size - record < 16)
                {
                    return 0;
                }
                if (memcmp(font.data + record, tag, 4) != 0)
                {
                    continue;
                }
                uint32_t offset = _u32_at(font, record + 8);
                uint32_t length = _u32_at(font, record + 12);
                return offset <= font.size && font.size - offset >= length ? offset : 0;
            }
            return 0;
        }

        // How well a cmap subtable maps Unicode, by its format: 12 is the full repertoire, 4 the BMP, 6 and 0 a run of
        // it; 0 = a format this does not read (2, 8, 10, 13, and 14, the variation sequences, which map no codepoint).
        static uint32_t _cmap_rank(uint32_t format)
        {
            switch (format)
            {
            case 12:
                return 3;
            case 4:
                return 2;
            case 6:
            case 0:
                return 1;
            default:
                return 0;
            }
        }

        bool _read_font_tables(const _font_bytes_t &font, uint32_t font_offset, _font_tables_t *out)
        {
            *out = {};
            out->font_offset = font_offset;
            uint32_t cmap = _table_offset(font, font_offset, "cmap");
            uint32_t hhea = _table_offset(font, font_offset, "hhea");
            uint32_t maxp = _table_offset(font, font_offset, "maxp");
            out->hmtx = _table_offset(font, font_offset, "hmtx");
            if (!cmap || !hhea || !out->hmtx || font.size - hhea < 36)
            {
                return false;
            }
            out->ascent = _i16_at(font, hhea + 4);
            out->descent = _i16_at(font, hhea + 6);
            out->line_gap = _i16_at(font, hhea + 8);
            out->metrics_count = _u16_at(font, hhea + 34);
            out->glyph_count = maxp ? _u16_at(font, maxp + 4) : 0xffffu;
            out->cblc = _table_offset(font, font_offset, "CBLC");
            out->cbdt = _table_offset(font, font_offset, "CBDT");
            out->colr = _table_offset(font, font_offset, "COLR");
            out->cpal = _table_offset(font, font_offset, "CPAL");
            out->gsub = _table_offset(font, font_offset, "GSUB");
            // The Unicode subtables - Microsoft's BMP (3, 1) and full (3, 10), and every Unicode platform one (0, *) -
            // the best of them by what its format maps; the first of equals.
            uint32_t best_rank = 0;
            uint32_t record_count = _count_within(font, cmap + 4, 8, _u16_at(font, cmap + 2));
            for (uint32_t record_index = 0; record_index < record_count; record_index++)
            {
                uint32_t record = cmap + 4 + 8 * record_index;
                uint32_t platform = _u16_at(font, record);
                uint32_t encoding = _u16_at(font, record + 2);
                bool unicode = platform == 0 || (platform == 3 && (encoding == 1 || encoding == 10));
                uint32_t subtable = cmap + _u32_at(font, record + 4);
                uint32_t rank = unicode && subtable < font.size ? _cmap_rank(_u16_at(font, subtable)) : 0;
                if (rank > best_rank)
                {
                    best_rank = rank;
                    out->cmap = subtable;
                }
            }
            return best_rank > 0;
        }

        // Format 4's segments: the first whose end is at or past the codepoint, by a binary search over the ends.
        static uint32_t _cmap_segment_glyph(const _font_bytes_t &font, uint32_t subtable, uint32_t codepoint)
        {
            uint32_t ends = subtable + 14;
            uint32_t segment_count = _count_within(font, ends, 8, _u16_at(font, subtable + 6) / 2); // a segment is four arrays' two bytes
            uint32_t starts = ends + 2 * segment_count + 2;                                         // past the reserved pad
            uint32_t deltas = starts + 2 * segment_count;
            uint32_t range_offsets = deltas + 2 * segment_count;
            uint32_t low = 0;
            uint32_t high = segment_count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (_u16_at(font, ends + 2 * middle) < codepoint)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            if (low >= segment_count)
            {
                return 0;
            }
            uint32_t start = _u16_at(font, starts + 2 * low);
            if (codepoint < start)
            {
                return 0;
            }
            uint32_t delta = _u16_at(font, deltas + 2 * low);
            uint32_t range_offset_at = range_offsets + 2 * low;
            uint32_t range_offset = _u16_at(font, range_offset_at);
            if (range_offset == 0)
            {
                return (codepoint + delta) & 0xffffu;
            }
            // The offset is from where it is stored, into the glyph id array after the segments (the spec's own
            // expression); a glyph found there takes the segment's delta too, unless it is 0.
            uint32_t glyph = _u16_at(font, range_offset_at + range_offset + 2 * (codepoint - start));
            return glyph ? (glyph + delta) & 0xffffu : 0;
        }

        // Format 12's groups: a binary search over their ranges.
        static uint32_t _cmap_group_glyph(const _font_bytes_t &font, uint32_t subtable, uint32_t codepoint)
        {
            uint32_t group_count = _count_within(font, subtable + 16, 12, _u32_at(font, subtable + 12));
            uint32_t low = 0;
            uint32_t high = group_count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                uint32_t group = subtable + 16 + 12 * middle;
                if (group > font.size || font.size - group < 12)
                {
                    return 0;
                }
                uint32_t first = _u32_at(font, group);
                uint32_t last = _u32_at(font, group + 4);
                if (codepoint < first)
                {
                    high = middle;
                }
                else if (codepoint > last)
                {
                    low = middle + 1;
                }
                else
                {
                    return _u32_at(font, group + 8) + (codepoint - first);
                }
            }
            return 0;
        }

        uint32_t _cmap_glyph(const _font_bytes_t &font, uint32_t subtable, uint32_t glyph_count, uint32_t codepoint)
        {
            uint32_t glyph = 0;
            switch (_u16_at(font, subtable))
            {
            case 0:
                glyph = codepoint < 256 && 6 + codepoint < _u16_at(font, subtable + 2) ? _u8_at(font, subtable + 6 + codepoint) : 0;
                break;
            case 4:
                glyph = codepoint <= 0xffffu ? _cmap_segment_glyph(font, subtable, codepoint) : 0;
                break;
            case 6:
            {
                uint32_t first = _u16_at(font, subtable + 6);
                uint32_t count = _u16_at(font, subtable + 8);
                glyph = codepoint >= first && codepoint - first < count ? _u16_at(font, subtable + 10 + 2 * (codepoint - first)) : 0;
                break;
            }
            case 12:
                glyph = _cmap_group_glyph(font, subtable, codepoint);
                break;
            default:
                break;
            }
            return glyph < glyph_count ? glyph : 0; // a glyph past the font's last is no glyph: every table of the face is sized by the count
        }

        void _glyph_metrics(const _font_bytes_t &font, const _font_tables_t &tables, uint32_t glyph, int32_t *advance, int32_t *bearing)
        {
            *advance = 0;
            *bearing = 0;
            if (tables.metrics_count == 0)
            {
                return;
            }
            if (glyph < tables.metrics_count)
            {
                *advance = (int32_t)_u16_at(font, tables.hmtx + 4 * glyph);
                *bearing = _i16_at(font, tables.hmtx + 4 * glyph + 2);
                return;
            }
            // past the last long metric: the last advance, and a bearing of its own after them
            *advance = (int32_t)_u16_at(font, tables.hmtx + 4 * (tables.metrics_count - 1));
            *bearing = _i16_at(font, tables.hmtx + 4 * tables.metrics_count + 2 * (glyph - tables.metrics_count));
        }

        const uint8_t *_font_name(const _font_bytes_t &font, uint32_t font_offset, uint32_t platform, uint32_t encoding, uint32_t language, uint32_t name_id, uint32_t *length)
        {
            *length = 0;
            uint32_t name = _table_offset(font, font_offset, "name");
            if (!name)
            {
                return nullptr;
            }
            uint32_t record_count = _count_within(font, name + 6, 12, _u16_at(font, name + 2));
            uint32_t storage = name + _u16_at(font, name + 4);
            for (uint32_t record_index = 0; record_index < record_count; record_index++)
            {
                uint32_t record = name + 6 + 12 * record_index;
                if (_u16_at(font, record) != platform || _u16_at(font, record + 2) != encoding || _u16_at(font, record + 4) != language || _u16_at(font, record + 6) != name_id)
                {
                    continue;
                }
                uint32_t bytes = _u16_at(font, record + 8);
                uint32_t at = storage + _u16_at(font, record + 10);
                if (at > font.size || font.size - at < bytes)
                {
                    return nullptr;
                }
                *length = bytes;
                return font.data + at;
            }
            return nullptr;
        }
    } // namespace text
} // namespace pyco
