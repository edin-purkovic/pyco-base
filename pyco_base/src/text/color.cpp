// color.cpp - color glyphs: what a file face's color tables hold of a glyph - a CBDT strike's
// PNG, or COLR v0 layers in CPAL palette 0's colors - drawn into the atlas's color pages, premultiplied, and the one
// fit that sizes every color glyph against the style it was shaped under.
//
// **The fit**: a color face's reference ink - its U+1F600's, measured once, as OS/2's x-height is
// read from 'x' - is scaled to the style's ascent plus descent and centred on them, one scale per face, so every emoji of
// a face is one size and keeps the placement its designer gave it. A face with no color 😀 fits its ascent and descent.
// Apple Color Emoji's declared band is 1.64 em against 1.25 em of ink, so fitting the band drew its emoji at three
// quarters of the line (an ink probe); the ink is what the eye compares with the text beside it.
//
// **What a color glyph is**: one the face's tables draw in color - a CBDT bitmap (any strike), or a COLR base glyph
// whose layers all take palette colors. A COLR glyph with a layer in the text's own color (palette index 0xFFFF) is
// drawn as its outline glyph in the text's paint - the font's own fallback rendering, exact for any paint - and said
// once; the full answer waits for the Windows build, with Segoe and COLRv1. Synthesis does not reach a color glyph:
// a bitmap is neither sheared nor dilated, and the layers are drawn as the bitmap is.
//
// The tables are read lock-free over the font's bytes (`_font_bytes_t`, every read bounded); the reference is measured
// under the mutex once and published by its flag; rasterising takes the mutex, as every glyph's does.

#include "internal.h"
#include <math.h>
#include <stdio.h> // snprintf: a refusal in words
#include <string.h>

namespace pyco
{
    namespace text
    {
        constexpr uint32_t REFERENCE_CODEPOINT = 0x1F600; // 😀: what a color face's ink is measured by
        constexpr uint32_t FOREGROUND_PALETTE_INDEX = 0xffffu;
        constexpr uint32_t BITMAP_SIZE_RECORD = 48; // CBLC's BitmapSize

        // ---- CBLC and CBDT ----------------------------------------------------------------------

        struct _bitmap_t // a glyph's PNG in a strike, and where it stands: strike pixels, y up from the baseline
        {
            uint32_t png;    // the PNG's start in the file, 0 = none
            uint32_t length; // its bytes
            int32_t bearing_x, bearing_y;
            uint32_t ppem;
        };

        static uint32_t _strike_count(const _font_bytes_t &font, const _font_tables_t &tables) { return tables.cblc ? _count_within(font, tables.cblc + 8, BITMAP_SIZE_RECORD, _u32_at(font, tables.cblc + 4)) : 0; }

        static uint32_t _strike_record(const _font_tables_t &tables, uint32_t strike) { return tables.cblc + 8 + BITMAP_SIZE_RECORD * strike; }

        // A glyph's image in one strike: the index subtable that holds it (formats 1 to 5), then its image (formats 17,
        // 18 and 19, the PNG ones). False where the strike has no image of it, or one in a format this does not read.
        static bool _strike_glyph(const _font_bytes_t &font, const _font_tables_t &tables, uint32_t strike, uint32_t glyph, _bitmap_t *out)
        {
            *out = {};
            uint32_t record = _strike_record(tables, strike);
            uint32_t array = tables.cblc + _u32_at(font, record);
            uint32_t subtable_count = _count_within(font, array, 8, _u32_at(font, record + 8));
            out->ppem = _u8_at(font, record + 45);
            for (uint32_t index = 0; index < subtable_count; index++)
            {
                uint32_t entry = array + 8 * index;
                uint32_t first = _u16_at(font, entry);
                uint32_t last = _u16_at(font, entry + 2);
                if (glyph < first || glyph > last)
                {
                    continue;
                }
                uint32_t subtable = array + _u32_at(font, entry + 4);
                uint32_t index_format = _u16_at(font, subtable);
                uint32_t image_format = _u16_at(font, subtable + 2);
                uint32_t image_data = tables.cbdt + _u32_at(font, subtable + 4);
                uint32_t offset = 0;
                uint32_t length = 0;
                uint32_t metrics = 0; // big metrics in the index subtable (formats 2 and 5), for image format 19
                switch (index_format)
                {
                case 1:
                case 3:
                {
                    uint32_t step = index_format == 1 ? 4 : 2;
                    uint32_t at = subtable + 8 + step * (glyph - first);
                    uint32_t begin = index_format == 1 ? _u32_at(font, at) : _u16_at(font, at);
                    uint32_t end = index_format == 1 ? _u32_at(font, at + step) : _u16_at(font, at + step);
                    offset = begin;
                    length = end > begin ? end - begin : 0;
                    break;
                }
                case 2:
                    length = _u32_at(font, subtable + 8);
                    metrics = subtable + 12;
                    offset = length * (glyph - first);
                    break;
                case 4:
                {
                    uint32_t pairs = _count_within(font, subtable + 12, 4, _u32_at(font, subtable + 8)); // the pairs, the closing one among them
                    uint32_t count = pairs ? pairs - 1 : 0;
                    for (uint32_t pair = 0; pair < count; pair++)
                    {
                        if (_u16_at(font, subtable + 12 + 4 * pair) == glyph)
                        {
                            offset = _u16_at(font, subtable + 12 + 4 * pair + 2);
                            uint32_t end = _u16_at(font, subtable + 12 + 4 * (pair + 1) + 2);
                            length = end > offset ? end - offset : 0;
                            break;
                        }
                    }
                    break;
                }
                case 5:
                {
                    uint32_t image_size = _u32_at(font, subtable + 8);
                    metrics = subtable + 12;
                    uint32_t count = _count_within(font, subtable + 24, 2, _u32_at(font, subtable + 20));
                    for (uint32_t slot = 0; slot < count; slot++)
                    {
                        if (_u16_at(font, subtable + 24 + 2 * slot) == glyph)
                        {
                            offset = image_size * slot;
                            length = image_size;
                            break;
                        }
                    }
                    break;
                }
                default:
                    break;
                }
                if (length == 0)
                {
                    return false;
                }
                uint32_t image = image_data + offset;
                switch (image_format)
                {
                case 17: // small metrics: height, width, bearing x, bearing y, advance; the data's length; the PNG
                    out->bearing_x = (int8_t)_u8_at(font, image + 2);
                    out->bearing_y = (int8_t)_u8_at(font, image + 3);
                    out->length = _u32_at(font, image + 5);
                    out->png = image + 9;
                    break;
                case 18: // big metrics, the horizontal half first
                    out->bearing_x = (int8_t)_u8_at(font, image + 2);
                    out->bearing_y = (int8_t)_u8_at(font, image + 3);
                    out->length = _u32_at(font, image + 8);
                    out->png = image + 12;
                    break;
                case 19: // the metrics are the index subtable's
                    if (!metrics)
                    {
                        return false;
                    }
                    out->bearing_x = (int8_t)_u8_at(font, metrics + 2);
                    out->bearing_y = (int8_t)_u8_at(font, metrics + 3);
                    out->length = _u32_at(font, image);
                    out->png = image + 4;
                    break;
                default:
                    return false;
                }
                return out->png < font.size && out->length > 0 && font.size - out->png >= out->length;
            }
            return false;
        }

        // A glyph's image for a size: from the smallest strike at or above it that holds the glyph - scaled down, never
        // up - else from the largest that holds it. False where no strike does.
        static bool _bitmap_for(const _font_bytes_t &font, const _font_tables_t &tables, uint32_t glyph, float32_t size, _bitmap_t *out)
        {
            *out = {};
            _bitmap_t candidate = {};
            bool above = false;
            for (uint32_t strike = 0; strike < _strike_count(font, tables); strike++)
            {
                if (!_strike_glyph(font, tables, strike, glyph, &candidate) || candidate.ppem == 0)
                {
                    continue;
                }
                bool candidate_above = (float32_t)candidate.ppem >= size;
                bool better = out->png == 0 || (candidate_above && (!above || candidate.ppem < out->ppem)) || (!candidate_above && !above && candidate.ppem > out->ppem);
                if (better)
                {
                    *out = candidate;
                    above = candidate_above;
                }
            }
            return out->png != 0;
        }

        static bool _has_bitmap(const _font_bytes_t &font, const _font_tables_t &tables, uint32_t glyph)
        {
            _bitmap_t bitmap = {};
            return _bitmap_for(font, tables, glyph, 0.0f, &bitmap);
        }

        // ---- COLR v0 and CPAL -------------------------------------------------------------------

        // A base glyph's layers: the first layer record and how many, by a binary search over the sorted records.
        static bool _colr_layers(const _font_bytes_t &font, const _font_tables_t &tables, uint32_t glyph, uint32_t *first, uint32_t *count)
        {
            uint32_t bases = tables.colr + _u32_at(font, tables.colr + 4);
            uint32_t base_count = _count_within(font, bases, 6, _u16_at(font, tables.colr + 2));
            uint32_t low = 0;
            uint32_t high = base_count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                uint32_t found = _u16_at(font, bases + 6 * middle);
                if (found < glyph)
                {
                    low = middle + 1;
                }
                else if (found > glyph)
                {
                    high = middle;
                }
                else
                {
                    *first = _u16_at(font, bases + 6 * middle + 2);
                    uint32_t layers = tables.colr + _u32_at(font, tables.colr + 8);
                    *count = _count_within(font, layers + 4 * *first, 4, _u16_at(font, bases + 6 * middle + 4));
                    return *count > 0;
                }
            }
            return false;
        }

        static void _colr_layer(const _font_bytes_t &font, const _font_tables_t &tables, uint32_t layer, uint32_t *glyph, uint32_t *palette_index)
        {
            uint32_t at = tables.colr + _u32_at(font, tables.colr + 8) + 4 * layer;
            *glyph = _u16_at(font, at);
            *palette_index = _u16_at(font, at + 2);
        }

        // Palette 0's entry as straight sRGB and alpha, 0..1; transparent past the palette.
        static void _cpal_color(const _font_bytes_t &font, const _font_tables_t &tables, uint32_t palette_index, float32_t color[4])
        {
            color[0] = color[1] = color[2] = color[3] = 0.0f;
            uint32_t entries = _u16_at(font, tables.cpal + 2);
            if (palette_index >= entries || _u16_at(font, tables.cpal + 4) == 0)
            {
                return;
            }
            uint32_t record = tables.cpal + _u32_at(font, tables.cpal + 8) + 4 * (_u16_at(font, tables.cpal + 12) + palette_index); // blue, green, red, alpha
            color[0] = (float32_t)_u8_at(font, record + 2) / 255.0f;
            color[1] = (float32_t)_u8_at(font, record + 1) / 255.0f;
            color[2] = (float32_t)_u8_at(font, record) / 255.0f;
            color[3] = (float32_t)_u8_at(font, record + 3) / 255.0f;
        }

        // ---- sbix, a color system face's -------------------------------------
        // Read for two things only - which glyphs have art, and at which strikes - into the face's index as it is published,
        // from the table the system lends, bounded as any font's bytes are; CoreText draws the art, whatever its graphic type
        // ('png ', or Apple's newer ones). Nothing of the table is kept (Apple Color Emoji's is 180 MB).

        bool _sbix_index_build(allocator_t *allocator, const _font_bytes_t &table, uint32_t glyph_count, _sbix_index_t *index)
        {
            *index = {};
            uint32_t strikes = _count_within(table, 8, 4, _u32_at(table, 4));
            uint32_t words = (glyph_count + 31) / 32;
            if (strikes == 0 || words == 0)
            {
                return true; // a table of no strikes: no glyph of it is color, which is its answer
            }
            size_t bytes = ((size_t)strikes + (size_t)strikes * words) * sizeof(uint32_t);
            uint32_t *block = (uint32_t *)allocate_zeroed(allocator, bytes);
            _sbix_ink_t *inks = block ? (_sbix_ink_t *)allocate_zeroed(allocator, (size_t)strikes * sizeof(_sbix_ink_t)) : nullptr;
            if (!block || !inks)
            {
                free(allocator, block, block ? bytes : 0);
                return false; // refused: the face's load is refused with it, never a color face drawing its outlines
            }
            for (uint32_t strike = 0; strike < strikes; strike++)
            {
                uint32_t at = _u32_at(table, 8 + 4 * strike);
                block[strike] = _u16_at(table, at);
                // A glyph's art in the strike: its data offsets differ, and the data lies inside the table.
                uint32_t offsets = _count_within(table, at + 4, 4, glyph_count + 1);
                uint32_t *row = block + strikes + (size_t)strike * words;
                for (uint32_t glyph = 0; glyph + 1 < offsets; glyph++)
                {
                    uint32_t begin = _u32_at(table, at + 4 + 4 * glyph);
                    uint32_t end = _u32_at(table, at + 4 + 4 * (glyph + 1));
                    if (end > begin && (uint64_t)at + end <= table.size)
                    {
                        row[glyph / 32] |= 1u << (glyph % 32);
                    }
                }
            }
            index->block = block;
            index->strikes = strikes;
            index->words = words;
            index->inks = inks;
            return true;
        }

        struct _sbix_loading_t
        {
            allocator_t *allocator;
            uint32_t glyph_count;
            _sbix_index_t *index;
            bool refused;
        };

        static void _sbix_read(void *user_data, const _font_bytes_t &table)
        {
            _sbix_loading_t *loading = (_sbix_loading_t *)user_data;
            loading->refused = !_sbix_index_build(loading->allocator, table, loading->glyph_count, loading->index);
        }

        bool _sbix_index_load(allocator_t *allocator, void *font, uint32_t glyph_count, _sbix_index_t *index)
        {
            *index = {};
            _sbix_loading_t loading = {allocator, glyph_count, index, false};
            _system_table_read(font, 0x73626978u, _sbix_read, &loading); // 'sbix'
            return !loading.refused;
        }

        void _sbix_index_free(allocator_t *allocator, _sbix_index_t *index)
        {
            if (index->block)
            {
                free(allocator, index->block, ((size_t)index->strikes + (size_t)index->strikes * index->words) * sizeof(uint32_t));
                free(allocator, index->inks, (size_t)index->strikes * sizeof(_sbix_ink_t));
            }
            *index = {};
        }

        // The strike a size is drawn from, as CBDT's: the smallest at or above it holding the glyph, else the largest that
        // does. -> its ppem, 0 where no strike holds the glyph.
        uint32_t _sbix_ppem_for(const _sbix_index_t &index, uint32_t glyph, float32_t size)
        {
            uint32_t best = 0;
            bool above = false;
            for (uint32_t strike = 0; strike < index.strikes; strike++)
            {
                uint32_t ppem = _sbix_strike_ppem(index, strike);
                if (ppem == 0 || !_sbix_art(index, strike, glyph))
                {
                    continue;
                }
                bool candidate_above = (float32_t)ppem >= size;
                if (best == 0 || (candidate_above && (!above || ppem < best)) || (!candidate_above && !above && ppem > best))
                {
                    best = ppem;
                    above = candidate_above;
                }
            }
            return best;
        }

        _color_kind_t _color_glyph(_text_context_t *state, _face_t *face, uint32_t glyph)
        {
            _face_t *root = _root_face(state, face);
            if (root->outlines == _outlines_t::system)
            {
                // a color system face's glyph is color where its sbix table holds art for it in some strike:
                // a space, or an outline glyph of a color face, has none and stays an outline glyph
                if (!root->color)
                {
                    return _color_kind_t::none;
                }
                return glyph < root->glyph_count && _sbix_ppem_for(root->sbix, glyph, 0.0f) ? _color_kind_t::sbix : _color_kind_t::none;
            }
            _font_bytes_t font = {root->data, (uint32_t)root->size};
            const _font_tables_t &tables = root->tables;
            if (tables.cblc && tables.cbdt && _has_bitmap(font, tables, glyph))
            {
                return _color_kind_t::bitmap;
            }
            uint32_t first = 0;
            uint32_t count = 0;
            if (tables.colr && tables.cpal && _u16_at(font, tables.colr) == 0 && _colr_layers(font, tables, glyph, &first, &count))
            {
                for (uint32_t layer = first; layer < first + count; layer++)
                {
                    uint32_t layer_glyph = 0;
                    uint32_t palette_index = 0;
                    _colr_layer(font, tables, layer, &layer_glyph, &palette_index);
                    if (palette_index == FOREGROUND_PALETTE_INDEX)
                    {
                        return _color_kind_t::foreground;
                    }
                }
                return _color_kind_t::layers;
            }
            return _color_kind_t::none;
        }

        // ---- pixels -----------------------------------------------------------------------------

        // A glyph's COLR layers as one path's bounds would be: their union, in pixels at `scale`, y down.
        // `*refused` set when a layer's outline was refused, said where it was: its union is then no answer.
        static shapes::bounds_t _layers_bounds(_text_context_t *state, const _font_bytes_t &font, const _face_t *root, uint32_t first, uint32_t count, float32_t scale, bool *refused)
        {
            shapes::bounds_t united = {{1.0f, 1.0f}, {0.0f, 0.0f}}; // empty: minimum past maximum
            allocator_t *scratch = allocator_temporary();
            for (uint32_t layer = first; layer < first + count; layer++)
            {
                uint32_t layer_glyph = 0;
                uint32_t palette_index = 0;
                _colr_layer(font, root->tables, layer, &layer_glyph, &palette_index);
                shapes::path_t path = {};
                shapes::path_init(&path, scratch);
                if (!_glyph_path(state, root, layer_glyph, scale, 0.0f, &path))
                {
                    shapes::path_free(&path);
                    *refused = true;
                    return united;
                }
                shapes::bounds_t box = shapes::bounds(path);
                shapes::path_free(&path);
                if (box.minimum.x > box.maximum.x)
                {
                    continue;
                }
                if (united.minimum.x > united.maximum.x)
                {
                    united = box;
                    continue;
                }
                united.minimum.x = minimum(united.minimum.x, box.minimum.x);
                united.minimum.y = minimum(united.minimum.y, box.minimum.y);
                united.maximum.x = maximum(united.maximum.x, box.maximum.x);
                united.maximum.y = maximum(united.maximum.y, box.maximum.y);
            }
            return united;
        }

        // A color glyph refused for its size, in words: once a face (on its root), not once a frame.
        static void _refuse_color(_face_t *root, const char *why)
        {
            if (!root->said_color_refused)
            {
                root->said_color_refused = true;
                set_error("text: a color glyph of face %u is refused: %s (said once a face)", root->index, why);
            }
        }

        // **A bitmap is bounded before it is decoded**: a font file is untrusted, and a PNG
        // may declare any size. Its IHDR - the first chunk - says its width and height before anything is inflated, and
        // past twice the strike's size it is refused; then nothing of it is decoded. A strike's size is a byte, so a
        // decode is at most 510 pixels square, about 1 MB, whatever the pages; the page bounds what is drawn.
        static bool _bitmap_bounded(_face_t *root, const _font_bytes_t &font, const _bitmap_t &bitmap, uint32_t *width, uint32_t *height)
        {
            static const uint8_t signature[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
            bool png = bitmap.length >= 24 && memcmp(font.data + bitmap.png, signature, 8) == 0 && memcmp(font.data + bitmap.png + 12, "IHDR", 4) == 0;
            *width = png ? _u32_at(font, bitmap.png + 16) : 0;
            *height = png ? _u32_at(font, bitmap.png + 20) : 0;
            uint32_t limit = 2 * bitmap.ppem;
            if (*width == 0 || *height == 0 || *width > limit || *height > limit)
            {
                char why[128];
                snprintf(why, sizeof(why), "its bitmap declares %u x %u, past %u (twice its strike's %u ppem)", *width, *height, limit, bitmap.ppem);
                _refuse_color(root, why);
                return false;
            }
            return true;
        }

        // What a color glyph draws to, checked against a color page before anything is allocated for it - in floating
        // point, before any of it is made an integer: a strike that claims a tiny ppem, or a face whose reference ink is a
        // sliver, would otherwise size a bitmap past any page.
        // **A value rounded as `lroundf` rounds it - half away from zero - through the pixel boundary**:
        // `roundf`, then `float_to_integer` into [low, high]. Every value inside the range is the integer `lroundf` gave; a NaN is
        // `fallback`, where `lroundf` answered an unspecified one.
        static int64_t _rounded(float32_t value, int64_t low, int64_t high, int64_t fallback)
        {
            int64_t rounded = fallback;
            float_to_integer((float64_t)roundf(value), low, high, &rounded);
            return rounded;
        }

        static uint8_t _channel_byte(float32_t value) { return (uint8_t)_rounded(value, 0, 255, 0); }

        // A drawn glyph's place and size through the pixel boundary: `_drawn_bounded` held its size to an
        // atlas entry and refused a NaN, but not its place - which a huge scale puts past 2^31 where the crop is empty, its
        // size then 0. The edges are whole already (`floorf`, `ceilf`), so each is what the cast gave inside the range.
        static void _drawn_extent(float32_t drawn_left, float32_t drawn_top, float32_t drawn_right, float32_t drawn_bottom, int32_t *left, int32_t *top, uint32_t *width, uint32_t *height)
        {
            *left = (int32_t)_rounded(drawn_left, INT32_MIN, INT32_MAX, 0);
            *top = (int32_t)_rounded(drawn_top, INT32_MIN, INT32_MAX, 0);
            *width = drawn_right > drawn_left ? (uint32_t)_rounded(drawn_right - drawn_left, 0, UINT32_MAX, 0) : 0;
            *height = drawn_bottom > drawn_top ? (uint32_t)_rounded(drawn_bottom - drawn_top, 0, UINT32_MAX, 0) : 0;
        }

        static bool _drawn_bounded(_text_context_t *state, _face_t *root, float32_t width, float32_t height)
        {
            float32_t limit = (float32_t)_atlas_entry_maximum(state->self);
            if (!(width <= limit) || !(height <= limit))
            {
                char why[128];
                snprintf(why, sizeof(why), "drawn %.0f x %.0f, past a page's %.0f", (float64_t)width, (float64_t)height, (float64_t)limit);
                _refuse_color(root, why);
                return false;
            }
            return true;
        }

        // A bounded PNG decoded: straight RGBA8 from SDL (`image_decode`), from the context's allocator - the caller
        // frees it - and refused where what it decodes to is not what its IHDR said. Its pixels refused is a refused room,
        // counted, apart from a PNG it cannot read: a reference made then is not kept, and a bad PNG's is.
        static bool _decode_bitmap(_text_context_t *state, _face_t *root, const _font_bytes_t &font, const _bitmap_t &bitmap, image_t *image)
        {
            uint32_t width = 0;
            uint32_t height = 0;
            if (!_bitmap_bounded(root, font, bitmap, &width, &height))
            {
                return false;
            }
            bool refused = false;
            if (!image_decode(image, state->allocator, font.data + bitmap.png, bitmap.length, &refused))
            {
                if (refused)
                {
                    _refused(state); // said by the decode
                }
                return false;
            }
            if (image->width != width || image->height != height)
            {
                image_free(image);
                _refuse_color(root, "its bitmap decodes to another size than its IHDR declares");
                return false;
            }
            return true;
        }

        constexpr uint32_t MAXIMUM_DRAWN_STRIKE = 512; // an sbix strike's ppem is two bytes: past this a canvas of twice it would be more than 4 MB

        // **A system face's glyph drawn by the system at a strike's own size**, its ink cropped by
        // alpha: premultiplied RGBA from the context's allocator (the caller frees it), and where it stands - `left` and
        // `top` in strike pixels from the pen and the baseline, y down. The canvas is twice the strike a side, the pen a
        // quarter in and the baseline at five eighths, room for any ink a strike's art has; a strike past
        // MAXIMUM_DRAWN_STRIKE is refused before anything is allocated. False and nothing kept where it draws no ink.
        bool _sbix_drawn(_text_context_t *state, _face_t *root, uint32_t glyph, uint32_t ppem, image_t *crop, int32_t *left, int32_t *top)
        {
            *crop = {};
            if (ppem == 0 || ppem > MAXIMUM_DRAWN_STRIKE)
            {
                char why[96];
                snprintf(why, sizeof(why), "an sbix strike of %u ppem, past %u", ppem, MAXIMUM_DRAWN_STRIKE);
                _refuse_color(root, why);
                return false;
            }
            uint32_t side = 2 * ppem;
            // Whole pixels, so the canvas the system draws on and the crop read from it stand on one pen: a strike's ppem
            // need not be even, or a multiple of four (a half pixel off where the quad said, the fit with it).
            uint32_t pen_x = ppem / 2;
            uint32_t baseline_y = ppem + ppem / 4;
            size_t bytes = (size_t)side * side * 4;
            uint8_t *canvas = (uint8_t *)allocate_zeroed(state->allocator, bytes);
            if (!canvas)
            {
                set_error("text: the room for a %u x %u sbix canvas was refused", side, side);
                _refused(state); // a refused room, not a refused face: asked again
                return false;
            }
            _system_draw_glyph(root->system_font, glyph, (float32_t)ppem, canvas, side, side, (float32_t)pen_x, (float32_t)baseline_y);
            uint32_t first_column = side;
            uint32_t last_column = 0;
            uint32_t first_row = side;
            uint32_t last_row = 0;
            for (uint32_t row = 0; row < side; row++)
            {
                for (uint32_t column = 0; column < side; column++)
                {
                    if (canvas[((size_t)row * side + column) * 4 + 3] > 0)
                    {
                        first_column = minimum(first_column, column);
                        last_column = maximum(last_column, column);
                        first_row = minimum(first_row, row);
                        last_row = maximum(last_row, row);
                    }
                }
            }
            if (first_column > last_column)
            {
                free(state->allocator, canvas, bytes);
                return false;
            }
            crop->width = last_column - first_column + 1;
            crop->height = last_row - first_row + 1;
            crop->allocator = state->allocator;
            crop->pixels = (uint8_t *)allocate(state->allocator, (size_t)crop->width * crop->height * 4); // written whole below
            if (!crop->pixels)
            {
                free(state->allocator, canvas, bytes);
                *crop = {};
                set_error("text: the room for an sbix glyph's ink was refused");
                _refused(state);
                return false;
            }
            for (uint32_t row = 0; row < crop->height; row++)
            {
                memcpy(crop->pixels + (size_t)row * crop->width * 4, canvas + ((size_t)(first_row + row) * side + first_column) * 4, (size_t)crop->width * 4);
            }
            free(state->allocator, canvas, bytes);
            *left = (int32_t)first_column - (int32_t)pen_x;
            *top = (int32_t)first_row - (int32_t)baseline_y;
            return true;
        }

        // **The reference ink, measured once** on the root: the 😀's, else the face's ascent and descent. Mutex held.
        static void _color_reference_locked(_text_context_t *state, _face_t *root)
        {
            if (atomic_load(&root->color_reference_ready))
            {
                return;
            }
            uint32_t refusals_before = (uint32_t)atomic_load(&state->refusals); // a reference that met a refusal is not kept
            int32_t top = root->ascent;
            int32_t bottom = root->descent;
            _font_bytes_t font = {root->data, (uint32_t)root->size};
            uint32_t glyph = root->outlines == _outlines_t::system ? _system_glyph(root->system_font, REFERENCE_CODEPOINT) : _cmap_glyph(font, root->tables.cmap, root->glyph_count, REFERENCE_CODEPOINT);
            _color_kind_t kind = glyph ? _color_glyph(state, root, glyph) : _color_kind_t::none;
            if (kind == _color_kind_t::sbix)
            {
                // drawn by the system at the largest strike that holds it, the finest measure; its alpha rows to units
                image_t crop = {};
                int32_t crop_left = 0;
                int32_t crop_top = 0; // y down from the baseline
                uint32_t ppem = _sbix_ppem_for(root->sbix, glyph, 1.0e6f);
                if (ppem && _sbix_drawn(state, root, glyph, ppem, &crop, &crop_left, &crop_top))
                {
                    float32_t units = (float32_t)root->units_per_em / (float32_t)ppem;
                    top = (int32_t)_rounded((float32_t)(-crop_top) * units, INT32_MIN, INT32_MAX, top);
                    bottom = (int32_t)_rounded((float32_t)(-crop_top - (int32_t)crop.height) * units, INT32_MIN, INT32_MAX, bottom);
                    // ... and kept in strike pixels as the strike's own ink: what every other strike is mapped onto, so the
                    // reference's own strike maps by exactly 1 and 0 and is drawn as the system drew it
                    _sbix_index_t &index = root->sbix;
                    for (uint32_t strike = 0; strike < index.strikes && index.inks; strike++)
                    {
                        if (_sbix_strike_ppem(index, strike) == ppem)
                        {
                            index.inks[strike] = {true, -crop_top, crop.height};
                            index.reference = strike;
                            index.referenced = true;
                        }
                    }
                    image_free(&crop);
                }
            }
            else if (kind == _color_kind_t::bitmap)
            {
                // the largest strike, the finest measure: its alpha's rows above the threshold, strike pixels to units
                _bitmap_t bitmap = {};
                image_t image = {};
                if (_bitmap_for(font, root->tables, glyph, 1.0e6f, &bitmap) && _decode_bitmap(state, root, font, bitmap, &image))
                {
                    int32_t first_row = -1;
                    int32_t last_row = -1;
                    for (uint32_t row = 0; row < image.height; row++)
                    {
                        for (uint32_t column = 0; column < image.width; column++)
                        {
                            if (image.pixels[((size_t)row * image.width + column) * 4 + 3] > 8)
                            {
                                first_row = first_row < 0 ? (int32_t)row : first_row;
                                last_row = (int32_t)row;
                                break;
                            }
                        }
                    }
                    if (first_row >= 0)
                    {
                        float32_t units = (float32_t)root->units_per_em / (float32_t)bitmap.ppem;
                        top = (int32_t)_rounded((float32_t)(bitmap.bearing_y - first_row) * units, INT32_MIN, INT32_MAX, top);
                        bottom = (int32_t)_rounded((float32_t)(bitmap.bearing_y - last_row - 1) * units, INT32_MIN, INT32_MAX, bottom);
                    }
                    image_free(&image);
                }
            }
            else if (kind == _color_kind_t::layers)
            {
                uint32_t first = 0;
                uint32_t count = 0;
                _colr_layers(font, root->tables, glyph, &first, &count);
                bool refused = false;
                shapes::bounds_t box = _layers_bounds(state, font, root, first, count, 1.0f, &refused);
                if (refused)
                {
                    return; // not ready: asked again by the next color glyph, never a reference made of a refused outline
                }
                if (box.minimum.x <= box.maximum.x)
                {
                    top = (int32_t)_rounded(-box.minimum.y, INT32_MIN, INT32_MAX, top);
                    bottom = (int32_t)_rounded(-box.maximum.y, INT32_MIN, INT32_MAX, bottom);
                }
            }
            if (top <= bottom)
            {
                top = root->ascent;
                bottom = root->descent;
            }
            if ((uint32_t)atomic_load(&state->refusals) != refusals_before)
            {
                return; // said where it was refused: not ready, so the next color glyph asks again, never a fallback kept
            }
            root->color_ink_top = top;
            root->color_ink_bottom = bottom;
            atomic_store(&root->color_reference_ready, 1);
        }

        // The color face's em drawn at `size` under a style of `pixel_size`: its reference ink centred on the style's band.
        static _color_fit_t _color_placed(const _face_t *root, const _face_t *style, float32_t pixel_size, float32_t size)
        {
            _color_fit_t fit = {};
            fit.size = size;
            float32_t ink_centre = 0.5f * (float32_t)(root->color_ink_top + root->color_ink_bottom) * size / (float32_t)root->units_per_em; // above the baseline
            float32_t band_centre = 0.5f * (float32_t)(style->ascent + style->descent) * pixel_size / (float32_t)style->units_per_em;       // above the baseline, the descent being negative
            fit.shift_y = ink_centre - band_centre;
            return fit;
        }

        _color_fit_t _color_fit(_text_context_t *state, _face_t *face, face_t style_face, float32_t pixel_size, bool locked)
        {
            _face_t *root = _root_face(state, face);
            if (!atomic_load(&root->color_reference_ready))
            {
                if (!locked)
                {
                    lock(state->mutex);
                }
                _color_reference_locked(state, root);
                if (!locked)
                {
                    unlock(state->mutex);
                }
            }
            // A ratio of font units, exact in integers, so a face fitted to its own band - a COLR face as its own style,
            // with no 😀 - draws at exactly the size asked and measures as every other face does, to the bit.
            _face_t *style = _face(state, style_face);
            style = style ? style : face;
            int64_t style_band = (int64_t)style->ascent - (int64_t)style->descent;
            int64_t ink = (int64_t)root->color_ink_top - (int64_t)root->color_ink_bottom;
            float32_t size = pixel_size;
            if (style_band > 0 && ink > 0)
            {
                float64_t ratio = (float64_t)(style_band * root->units_per_em) / (float64_t)(ink * style->units_per_em);
                size = (float32_t)((float64_t)pixel_size * ratio);
            }
            return _color_placed(root, style, pixel_size, size);
        }

        _color_fit_t _color_fit_within(_text_context_t *state, _face_t *face, uint32_t glyph, face_t style_face, float32_t pixel_size, float32_t width, bool locked)
        {
            _color_fit_t fit = _color_fit(state, face, style_face, pixel_size, locked);
            float32_t drawn = glyph < face->glyph_count ? (float32_t)face->advances[glyph] * (fit.size / (float32_t)face->units_per_em) : 0.0f;
            if (!(width > 0.0f) || drawn <= width)
            {
                return fit;
            }
            _face_t *style = _face(state, style_face);
            return _color_placed(_root_face(state, face), style ? style : face, pixel_size, fit.size * (width / drawn));
        }

        float32_t _advance_under(_text_context_t *state, _face_t *face, uint32_t glyph, face_t style_face, float32_t pixel_size)
        {
            _color_kind_t kind = glyph < face->glyph_count ? _color_glyph(state, face, glyph) : _color_kind_t::none;
            if (!_color_drawn(kind))
            {
                return _advance_of(state, face, glyph, pixel_size);
            }
            _color_fit_t fit = _color_fit(state, face, style_face, pixel_size, false);
            float32_t scale = fit.size / (float32_t)face->units_per_em; // `_advance_of`'s own expression: at a fit of 1, its answer to the bit
            return (float32_t)face->advances[glyph] * scale;
        }

        // **A strike's bitmap resampled to the drawn size**: each destination pixel the area-weighted average of the source
        // pixels its footprint covers, in linear light with the alpha premultiplied (as `image_thumbnail` averages), and
        // written premultiplied in sRGB. The source stands at (origin_x, origin_y) destination pixels, `scale` destination
        // pixels to a source pixel; what lies outside it is transparent.
        void _color_resample(const image_t &source, bool premultiplied, float32_t origin_x, float32_t origin_y, float32_t scale, uint8_t *out, uint32_t width, uint32_t height, int32_t left, int32_t top)
        {
            // The sRGB curve once, for the 256 values a channel has: the average is of light.
            float32_t light[256];
            for (uint32_t value = 0; value < 256; value++)
            {
                light[value] = color_to_linear({(float32_t)value / 255.0f, 0.0f, 0.0f, 1.0f}).r;
            }
            float32_t inverse = 1.0f / scale;
            for (uint32_t row = 0; row < height; row++)
            {
                float32_t source_top = ((float32_t)(top + (int32_t)row) - origin_y) * inverse;
                float32_t source_bottom = source_top + inverse;
                for (uint32_t column = 0; column < width; column++)
                {
                    float32_t source_left = ((float32_t)(left + (int32_t)column) - origin_x) * inverse;
                    float32_t source_right = source_left + inverse;
                    float32_t sum[4] = {};
                    // the source pixels the footprint touches, through the pixel boundary: a tiny pixel size's
                    // inverse puts the footprint past 2^31; one that is no number, or touches nothing, covers none
                    int32_t row_first = 0;
                    int32_t row_last = 0;
                    int32_t column_first = 0;
                    int32_t column_last = 0;
                    if (!_pixel_span(source_top, source_bottom, (int32_t)source.height, &row_first, &row_last) ||
                        !_pixel_span(source_left, source_right, (int32_t)source.width, &column_first, &column_last))
                    {
                        row_first = row_last = 0;
                    }
                    for (int32_t source_row = row_first; source_row < row_last; source_row++)
                    {
                        float32_t covered_y = minimum(source_bottom, (float32_t)(source_row + 1)) - maximum(source_top, (float32_t)source_row);
                        for (int32_t source_column = column_first; source_column < column_last; source_column++)
                        {
                            float32_t covered_x = minimum(source_right, (float32_t)(source_column + 1)) - maximum(source_left, (float32_t)source_column);
                            float32_t weight = covered_x * covered_y;
                            if (weight <= 0.0f)
                            {
                                continue;
                            }
                            const uint8_t *pixel = source.pixels + ((size_t)source_row * source.width + (size_t)source_column) * 4;
                            float32_t alpha = (float32_t)pixel[3] / 255.0f * weight;
                            if (premultiplied && pixel[3] > 0)
                            {
                                // the system's drawing carries its alpha already: back to straight for the curve, then weighed as any pixel
                                for (uint32_t channel = 0; channel < 3; channel++)
                                {
                                    sum[channel] += color_to_linear({minimum((float32_t)pixel[channel] / (float32_t)pixel[3], 1.0f), 0.0f, 0.0f, 1.0f}).r * alpha;
                                }
                            }
                            else if (!premultiplied)
                            {
                                sum[0] += light[pixel[0]] * alpha;
                                sum[1] += light[pixel[1]] * alpha;
                                sum[2] += light[pixel[2]] * alpha;
                            }
                            sum[3] += alpha;
                        }
                    }
                    float32_t area = inverse * inverse;
                    float32_t alpha = minimum(sum[3] / area, 1.0f);
                    uint8_t *target = out + ((size_t)row * width + column) * 4;
                    if (sum[3] <= 0.0f)
                    {
                        target[0] = target[1] = target[2] = target[3] = 0;
                        continue;
                    }
                    color_t straight = color_from_linear({sum[0] / sum[3], sum[1] / sum[3], sum[2] / sum[3], 1.0f});
                    target[0] = _channel_byte(clamp(straight.r, 0.0f, 1.0f) * alpha * 255.0f);
                    target[1] = _channel_byte(clamp(straight.g, 0.0f, 1.0f) * alpha * 255.0f);
                    target[2] = _channel_byte(clamp(straight.b, 0.0f, 1.0f) * alpha * 255.0f);
                    target[3] = _channel_byte(alpha * 255.0f);
                }
            }
        }

        // Mutex held. **Where a strike's art stands against the reference's** (one face, many scales: `_sbix_ink_t`): `scale`
        // takes its 😀's ink height onto the reference strike's, and `shift` - in em, y down - moves the scaled top onto the
        // reference's top. 1 and 0 for the reference's own strike, exactly, and for a strike without a 😀, which is drawn as
        // it is. The strike's 😀 is drawn once, at the strike's first use; the reference's was drawn when it was measured.
        static void _sbix_strike_mapping_locked(_text_context_t *state, _face_t *root, uint32_t ppem, float32_t *scale, float32_t *shift)
        {
            *scale = 1.0f;
            *shift = 0.0f;
            _sbix_index_t &index = root->sbix;
            uint32_t strike = 0;
            while (strike < index.strikes && _sbix_strike_ppem(index, strike) != ppem)
            {
                strike++;
            }
            if (strike == index.strikes || !index.inks)
            {
                return;
            }
            _sbix_ink_t &ink = index.inks[strike];
            if (!ink.measured)
            {
                ink.measured = true;
                uint32_t reference = _system_glyph(root->system_font, REFERENCE_CODEPOINT);
                image_t crop = {};
                int32_t crop_left = 0;
                int32_t crop_top = 0;
                if (reference && reference < root->glyph_count && _sbix_art(index, strike, reference) && _sbix_drawn(state, root, reference, ppem, &crop, &crop_left, &crop_top))
                {
                    ink.top = -crop_top;
                    ink.height = crop.height;
                    image_free(&crop);
                }
            }
            if (!index.referenced || ink.height == 0 || index.inks[index.reference].height == 0)
            {
                return;
            }
            const _sbix_ink_t &base = index.inks[index.reference];
            float32_t base_ppem = (float32_t)_sbix_strike_ppem(index, index.reference);
            *scale = ((float32_t)base.height / base_ppem) / ((float32_t)ink.height / (float32_t)ppem);
            *shift = ((float32_t)ink.top / (float32_t)ppem) * *scale - (float32_t)base.top / base_ppem;
        }

        // A color glyph's pixels refused: said and counted, NO_ENTRY - not drawn this frame, nothing kept, asked
        // again the next. A refused room, never a refused face.
        static uint32_t _color_pixels_refused(_text_context_t *state, uint32_t width, uint32_t height)
        {
            set_error("text: the room for a %u x %u color glyph was refused", width, height);
            _refused(state);
            return NO_ENTRY;
        }

        uint32_t _rasterize_color_locked(_text_context_t *state, _face_t *face, uint32_t quantised, uint32_t glyph, _color_kind_t kind)
        {
            float32_t size = (float32_t)quantised / (float32_t)SIZE_QUANTUM;
            _face_t *root = _root_face(state, face);
            _font_bytes_t font = {root->data, (uint32_t)root->size};
            allocator_t *scratch = allocator_temporary(); // paths only: the pixels and the mask are the context's, freed below
            int32_t left = 0;
            int32_t top = 0;
            uint32_t width = 0;
            uint32_t height = 0;
            uint8_t *pixels = nullptr;
            if (kind == _color_kind_t::sbix)
            {
                // drawn by the system at the strike for the size, then resampled down as a CBDT bitmap is: CoreText's own
                // scaling of its art is not proportional (😀's ink is 1.23 em at 13 px, 1.25 at 16, 1.00 at 24)
                image_t crop = {};
                int32_t crop_left = 0;
                int32_t crop_top = 0;
                uint32_t ppem = _sbix_ppem_for(root->sbix, glyph, size);
                if (!_sbix_drawn(state, root, glyph, ppem, &crop, &crop_left, &crop_top))
                {
                    return NO_ENTRY;
                }
                // the strike's art onto the reference's em, scaled about the glyph's advance middle so it stays centred
                float32_t mapping = 1.0f;
                float32_t shift = 0.0f;
                _sbix_strike_mapping_locked(state, root, ppem, &mapping, &shift);
                float32_t scale = size / (float32_t)ppem * mapping;
                float32_t centre = 0.5f * (float32_t)root->advances[glyph] * size / (float32_t)root->units_per_em;
                float32_t origin_x = (float32_t)crop_left * scale + centre * (1.0f - mapping); // exact at a mapping of 1: the system's own drawing
                float32_t origin_y = (float32_t)crop_top * scale + shift * size;
                float32_t drawn_left = floorf(origin_x);
                float32_t drawn_top = floorf(origin_y);
                float32_t drawn_right = ceilf(origin_x + (float32_t)crop.width * scale);
                float32_t drawn_bottom = ceilf(origin_y + (float32_t)crop.height * scale);
                if (!_drawn_bounded(state, root, drawn_right - drawn_left, drawn_bottom - drawn_top))
                {
                    image_free(&crop);
                    return NO_ENTRY;
                }
                _drawn_extent(drawn_left, drawn_top, drawn_right, drawn_bottom, &left, &top, &width, &height);
                if (width && height)
                {
                    pixels = allocate_array<uint8_t>(state->allocator, (size_t)width * height * 4);
                    if (!pixels)
                    {
                        image_free(&crop);
                        return _color_pixels_refused(state, width, height);
                    }
                    _color_resample(crop, true, origin_x, origin_y, scale, pixels, width, height, left, top);
                }
                image_free(&crop);
            }
            else if (kind == _color_kind_t::bitmap)
            {
                _bitmap_t bitmap = {};
                uint32_t source_width = 0;
                uint32_t source_height = 0;
                if (!_bitmap_for(font, root->tables, glyph, size, &bitmap) || !_bitmap_bounded(root, font, bitmap, &source_width, &source_height))
                {
                    return NO_ENTRY;
                }
                float32_t scale = size / (float32_t)bitmap.ppem;
                float32_t origin_x = (float32_t)bitmap.bearing_x * scale;
                float32_t origin_y = -(float32_t)bitmap.bearing_y * scale;
                float32_t drawn_left = floorf(origin_x);
                float32_t drawn_top = floorf(origin_y);
                float32_t drawn_right = ceilf(origin_x + (float32_t)source_width * scale);
                float32_t drawn_bottom = ceilf(origin_y + (float32_t)source_height * scale);
                if (!_drawn_bounded(state, root, drawn_right - drawn_left, drawn_bottom - drawn_top))
                {
                    return NO_ENTRY;
                }
                image_t image = {};
                if (!_decode_bitmap(state, root, font, bitmap, &image))
                {
                    return NO_ENTRY;
                }
                _drawn_extent(drawn_left, drawn_top, drawn_right, drawn_bottom, &left, &top, &width, &height);
                if (width && height)
                {
                    pixels = allocate_array<uint8_t>(state->allocator, (size_t)width * height * 4);
                    if (!pixels)
                    {
                        image_free(&image);
                        return _color_pixels_refused(state, width, height);
                    }
                    _color_resample(image, false, origin_x, origin_y, scale, pixels, width, height, left, top);
                }
                image_free(&image);
            }
            else
            {
                // COLR v0: each layer an outline filled by `shapes` with exact coverage, in its palette color, composited
                // premultiplied over the layers before it, into the box of them all.
                uint32_t first = 0;
                uint32_t count = 0;
                _colr_layers(font, root->tables, glyph, &first, &count);
                float32_t scale = size / (float32_t)root->units_per_em;
                bool refused = false;
                shapes::bounds_t box = _layers_bounds(state, font, root, first, count, scale, &refused);
                if (refused)
                {
                    return NO_ENTRY; // said where it was refused: not drawn this frame, nothing kept
                }
                if (box.minimum.x <= box.maximum.x)
                {
                    float32_t drawn_left = floorf(box.minimum.x);
                    float32_t drawn_top = floorf(box.minimum.y);
                    float32_t drawn_right = ceilf(box.maximum.x);
                    float32_t drawn_bottom = ceilf(box.maximum.y);
                    if (!_drawn_bounded(state, root, drawn_right - drawn_left, drawn_bottom - drawn_top))
                    {
                        return NO_ENTRY;
                    }
                    _drawn_extent(drawn_left, drawn_top, drawn_right, drawn_bottom, &left, &top, &width, &height);
                }
                if (width && height)
                {
                    pixels = allocate_array<uint8_t>(state->allocator, (size_t)width * height * 4);
                    if (!pixels)
                    {
                        return _color_pixels_refused(state, width, height);
                    }
                    memset(pixels, 0, (size_t)width * height * 4);
                    float32_t composited[4] = {};
                    shapes::mask_t mask = {};
                    if (!shapes::mask_init(&mask, state->allocator, width, height))
                    {
                        free(state->allocator, pixels, (size_t)width * height * 4);
                        return _color_pixels_refused(state, width, height);
                    }
                    shapes::transform_t to_mask = shapes::transform_translate({-(float32_t)left, -(float32_t)top});
                    for (uint32_t layer = first; layer < first + count; layer++)
                    {
                        uint32_t layer_glyph = 0;
                        uint32_t palette_index = 0;
                        _colr_layer(font, root->tables, layer, &layer_glyph, &palette_index);
                        float32_t color[4] = {};
                        _cpal_color(font, root->tables, palette_index, color);
                        shapes::path_t path = {};
                        shapes::path_init(&path, scratch);
                        if (!_glyph_path(state, root, layer_glyph, scale, 0.0f, &path))
                        {
                            shapes::path_free(&path);
                            shapes::mask_free(&mask);
                            free(state->allocator, pixels, (size_t)width * height * 4);
                            return NO_ENTRY; // a layer refused, and said: never a glyph drawn without it, kept in the atlas
                        }
                        memset(mask.coverage, 0, (size_t)width * height);
                        bool filled = shapes::fill(&mask, path, to_mask, shapes::fill_rule_t::nonzero, scratch);
                        shapes::path_free(&path);
                        if (!filled)
                        {
                            shapes::mask_free(&mask);
                            free(state->allocator, pixels, (size_t)width * height * 4);
                            _refused(state); // the fill's room, said there: never a glyph kept without a layer
                            return NO_ENTRY;
                        }
                        for (size_t pixel = 0; pixel < (size_t)width * height; pixel++)
                        {
                            float32_t alpha = color[3] * (float32_t)mask.coverage[pixel] / 255.0f;
                            if (alpha <= 0.0f)
                            {
                                continue;
                            }
                            uint8_t *target = pixels + pixel * 4;
                            for (uint32_t channel = 0; channel < 4; channel++)
                            {
                                composited[channel] = (float32_t)target[channel] / 255.0f;
                            }
                            float32_t keep = 1.0f - alpha;
                            for (uint32_t channel = 0; channel < 3; channel++)
                            {
                                target[channel] = _channel_byte(clamp(color[channel] * alpha + composited[channel] * keep, 0.0f, 1.0f) * 255.0f);
                            }
                            target[3] = _channel_byte(clamp(alpha + composited[3] * keep, 0.0f, 1.0f) * 255.0f);
                        }
                    }
                    shapes::mask_free(&mask);
                }
            }
            uint32_t entry = _atlas_place_color(state, pixels ? width : 0, pixels ? height : 0, pixels);
            if (pixels)
            {
                free(state->allocator, pixels, (size_t)width * height * 4);
            }
            if (entry == NO_ENTRY)
            {
                return NO_ENTRY;
            }
            _entry_t *record = &state->entries.data[entry];
            record->face = face->index;
            record->key = _glyph_key(face->index, quantised, glyph, 0);
            record->bearing_x = pixels ? left : 0;
            record->bearing_y = pixels ? top : 0;
            map_set(&state->glyphs, record->key, entry); // a cache: refused, the entry stays unkeyed - drawn this frame, aged out as any
            return entry;
        }
    } // namespace text
} // namespace pyco
