// face.cpp - faces. stb_truetype parses the file format - tables, cmap,
// metrics, kerning, glyph outlines - behind this one file, and shapes rasterises: exact
// horizontal coverage, the one anti-aliasing model icons already have. Per face a cmap table
// filled a block at a time and per (face, size) an advance table are published for lock-free
// reads from the workers that measure text; rasterising a glyph into the atlas, the kerning
// cache and everything that touches an atlas entry run under the context's mutex. A glyph is
// keyed by face, size, index and one of three horizontal sub-pixel phases below 32 px; a
// pixel font gets phase 0 only, on integer pens. Icons rasterise into the same atlas, keyed by
// set, index and size.

#include "internal.h"
#include <math.h>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
namespace pyco
{
    namespace text
    {
        void *_stb_allocate(size_t size, void *user_data); // below: the context's allocator, or the process's for a CFF face
        void _stb_free(void *pointer, void *user_data);
    } // namespace text
} // namespace pyco
#define STBTT_malloc(size, user_data) pyco::text::_stb_allocate((size), (user_data))
#define STBTT_free(pointer, user_data) pyco::text::_stb_free((pointer), (user_data))
#define STBTT_assert(expression) PYCO_ASSERT(expression)
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wshadow"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4244 4456 4457 4505 4701 4996)
#endif
#include <stb_truetype.h>
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace pyco
{
    namespace text
    {
        // ---- the compressed fonts -----------------------------------------------------------
        // The stream stb_compress writes (imgui's binary_to_compressed_c; decompression from
        // stb.h, public domain): a 16-byte header, tokens of literals and back-references, an
        // Adler-32 trailer.

        struct _decompress_t
        {
            uint8_t *out;
            uint8_t *out_begin;
            uint8_t *out_end;
            const uint8_t *in_begin;
            bool failed;
        };

        static uint32_t _in2(const uint8_t *input, uint32_t at) { return ((uint32_t)input[at] << 8) + input[at + 1]; }
        static uint32_t _in3(const uint8_t *input, uint32_t at) { return ((uint32_t)input[at] << 16) + _in2(input, at + 1); }
        static uint32_t _in4(const uint8_t *input, uint32_t at) { return ((uint32_t)input[at] << 24) + _in3(input, at + 1); }

        static void _decompress_match(_decompress_t *state, const uint8_t *data, uint32_t length)
        {
            if (state->out + length > state->out_end || data < state->out_begin)
            {
                state->failed = true;
                return;
            }
            for (; length > 0; length--) // overlapping by design: each byte is written before the next is read
            {
                *state->out++ = *data++;
            }
        }

        static void _decompress_literal(_decompress_t *state, const uint8_t *data, uint32_t length)
        {
            if (state->out + length > state->out_end || data < state->in_begin)
            {
                state->failed = true;
                return;
            }
            memcpy(state->out, data, length);
            state->out += length;
        }

        static const uint8_t *_decompress_token(_decompress_t *state, const uint8_t *input)
        {
            if (*input >= 0x20)
            {
                if (*input >= 0x80)
                {
                    _decompress_match(state, state->out - input[1] - 1, (uint32_t)input[0] - 0x80 + 1);
                    input += 2;
                }
                else if (*input >= 0x40)
                {
                    _decompress_match(state, state->out - (_in2(input, 0) - 0x4000 + 1), (uint32_t)input[2] + 1);
                    input += 3;
                }
                else
                {
                    uint32_t length = (uint32_t)input[0] - 0x20 + 1;
                    _decompress_literal(state, input + 1, length);
                    input += 1 + length;
                }
            }
            else
            {
                if (*input >= 0x18)
                {
                    _decompress_match(state, state->out - (_in3(input, 0) - 0x180000 + 1), (uint32_t)input[3] + 1);
                    input += 4;
                }
                else if (*input >= 0x10)
                {
                    _decompress_match(state, state->out - (_in3(input, 0) - 0x100000 + 1), _in2(input, 3) + 1);
                    input += 5;
                }
                else if (*input >= 0x08)
                {
                    uint32_t length = _in2(input, 0) - 0x0800 + 1;
                    _decompress_literal(state, input + 2, length);
                    input += 2 + length;
                }
                else if (*input == 0x07)
                {
                    uint32_t length = _in2(input, 1) + 1;
                    _decompress_literal(state, input + 3, length);
                    input += 3 + length;
                }
                else if (*input == 0x06)
                {
                    _decompress_match(state, state->out - (_in3(input, 1) + 1), (uint32_t)input[4] + 1);
                    input += 5;
                }
                else if (*input == 0x04)
                {
                    _decompress_match(state, state->out - (_in3(input, 1) + 1), _in2(input, 4) + 1);
                    input += 6;
                }
            }
            return input;
        }

        static uint32_t _adler32(const uint8_t *buffer, uint32_t length)
        {
            const uint32_t MODULUS = 65521;
            uint32_t first = 1;
            uint32_t second = 0;
            uint32_t block = length % 5552;
            while (length)
            {
                for (uint32_t index = 0; index < block; index++)
                {
                    first += buffer[index];
                    second += first;
                }
                buffer += block;
                length -= block;
                first %= MODULUS;
                second %= MODULUS;
                block = 5552;
            }
            return (second << 16) + first;
        }

        static uint32_t _decompressed_length(const uint8_t *input) { return _in4(input, 8); }

        static bool _decompress(const uint8_t *input, uint8_t *output, uint32_t output_size)
        {
            if (_in4(input, 0) != 0x57bc0000u || _in4(input, 4) != 0 || _decompressed_length(input) != output_size)
            {
                return false;
            }
            _decompress_t state = {output, output, output + output_size, input, false};
            const uint8_t *cursor = input + 16;
            for (;;)
            {
                const uint8_t *previous = cursor;
                cursor = _decompress_token(&state, cursor);
                if (state.failed)
                {
                    return false;
                }
                if (cursor == previous)
                {
                    if (*cursor == 0x05 && cursor[1] == 0xfa)
                    {
                        return state.out == state.out_end && _adler32(output, output_size) == _in4(cursor, 2);
                    }
                    return false;
                }
            }
        }

        // ---- faces -------------------------------------------------------------------------

        // ---- GPOS pair kerning -------------------------------------------------------------
        // Modern faces keep their kerning in GPOS pair adjustment lookups, most of them behind
        // extension lookups (type 9), which stb_truetype does not follow - Inter's 'AV' came back
        // 0 - so the pair adjustment subtables of every 'kern' feature are found at load and read
        // here, formats 1 (pair sets) and 2 (class pairs), the x advance of the first glyph; a
        // face without them falls back to stb's kern-table reader. Read-only over the font bytes,
        // bounds-checked against its size (`_font_bytes_t`): any thread.

        // `gpos`: where the GPOS table starts in the face's bytes - inside a font file, or 0 for a system face, whose bytes
        // are its GPOS table alone - and NO_ENTRY for a face without one.
        // False when its room was refused: the scratch of wanted lookups, or the list - counted by a first walk
        // and reserved before the second pushes, so no push can be refused. The load is refused whole then, never a face
        // that kerns on one run and not another.
        static bool _find_kern_subtables(_text_context_t *state, _font_bytes_t font, uint32_t gpos, list_t<_kern_subtable_t> *out)
        {
            list_init(out, state->allocator);
            if (gpos == NO_ENTRY || !font.data || gpos + 10 > font.size)
            {
                return true;
            }
            uint32_t feature_list = gpos + _u16_at(font, gpos + 6);
            uint32_t lookup_list = gpos + _u16_at(font, gpos + 8);
            uint32_t feature_count = _u16_at(font, feature_list);
            uint32_t lookup_count = _u16_at(font, lookup_list);
            if (lookup_count == 0)
            {
                return true;
            }
            uint8_t *wanted = allocate_array<uint8_t>(allocator_temporary(), lookup_count); // the lookups the 'kern' features of every script name
            if (!wanted)
            {
                return false;
            }
            for (uint32_t feature_index = 0; feature_index < feature_count; feature_index++)
            {
                uint32_t record = feature_list + 2 + feature_index * 6;
                if (record + 6 > font.size || memcmp(font.data + record, "kern", 4) != 0)
                {
                    continue;
                }
                uint32_t feature = feature_list + _u16_at(font, record + 4);
                uint32_t index_count = _u16_at(font, feature + 2);
                for (uint32_t index = 0; index < index_count; index++)
                {
                    uint32_t lookup = _u16_at(font, feature + 4 + index * 2);
                    if (lookup < lookup_count)
                    {
                        wanted[lookup] = 1;
                    }
                }
            }
            uint32_t found = 0;
            for (uint32_t pass = 0; pass < 2; pass++) // the first counts, the second pushes into the room had between them
            {
                if (pass == 1 && !list_reserve(out, found ? found : 1))
                {
                    return false;
                }
                for (uint32_t lookup_index = 0; lookup_index < lookup_count; lookup_index++)
                {
                    if (!wanted[lookup_index])
                    {
                        continue;
                    }
                    uint32_t lookup = lookup_list + _u16_at(font, lookup_list + 2 + lookup_index * 2);
                    uint32_t type = _u16_at(font, lookup);
                    uint32_t subtable_count = _u16_at(font, lookup + 4);
                    for (uint32_t subtable_index = 0; subtable_index < subtable_count; subtable_index++)
                    {
                        uint32_t subtable = lookup + _u16_at(font, lookup + 6 + subtable_index * 2);
                        uint32_t actual_type = type;
                        if (type == 9) // an extension: the real subtable sits behind a 32-bit offset
                        {
                            actual_type = _u16_at(font, subtable + 2);
                            subtable = subtable + _u32_at(font, subtable + 4);
                        }
                        if (actual_type == 2 && subtable + 16 <= font.size)
                        {
                            if (pass == 0)
                            {
                                found++;
                            }
                            else
                            {
                                list_push(out, {subtable, lookup_index}); // within the room reserved: never refused
                            }
                        }
                    }
                }
            }
            return true;
        }

        static uint32_t _coverage_index(const _font_bytes_t &font, uint32_t coverage, uint32_t glyph)
        {
            uint32_t format = _u16_at(font, coverage);
            uint32_t count = _u16_at(font, coverage + 2);
            if (format == 1)
            {
                uint32_t low = 0;
                uint32_t high = count;
                while (low < high)
                {
                    uint32_t middle = (low + high) / 2;
                    uint32_t value = _u16_at(font, coverage + 4 + middle * 2);
                    if (value < glyph)
                    {
                        low = middle + 1;
                    }
                    else if (value > glyph)
                    {
                        high = middle;
                    }
                    else
                    {
                        return middle;
                    }
                }
                return NO_ENTRY;
            }
            if (format == 2)
            {
                uint32_t low = 0;
                uint32_t high = count;
                while (low < high)
                {
                    uint32_t middle = (low + high) / 2;
                    uint32_t record = coverage + 4 + middle * 6;
                    uint32_t start = _u16_at(font, record);
                    uint32_t end = _u16_at(font, record + 2);
                    if (glyph < start)
                    {
                        high = middle;
                    }
                    else if (glyph > end)
                    {
                        low = middle + 1;
                    }
                    else
                    {
                        return _u16_at(font, record + 4) + glyph - start;
                    }
                }
            }
            return NO_ENTRY;
        }

        static uint32_t _class_of(const _font_bytes_t &font, uint32_t class_definition, uint32_t glyph)
        {
            uint32_t format = _u16_at(font, class_definition);
            if (format == 1)
            {
                uint32_t start = _u16_at(font, class_definition + 2);
                uint32_t count = _u16_at(font, class_definition + 4);
                if (glyph >= start && glyph < start + count)
                {
                    return _u16_at(font, class_definition + 6 + (glyph - start) * 2);
                }
                return 0;
            }
            if (format == 2)
            {
                uint32_t count = _u16_at(font, class_definition + 2);
                uint32_t low = 0;
                uint32_t high = count;
                while (low < high)
                {
                    uint32_t middle = (low + high) / 2;
                    uint32_t record = class_definition + 4 + middle * 6;
                    uint32_t start = _u16_at(font, record);
                    uint32_t end = _u16_at(font, record + 2);
                    if (glyph < start)
                    {
                        high = middle;
                    }
                    else if (glyph > end)
                    {
                        low = middle + 1;
                    }
                    else
                    {
                        return _u16_at(font, record + 4);
                    }
                }
            }
            return 0;
        }

        static uint32_t _bit_count(uint32_t value)
        {
            uint32_t count = 0;
            while (value)
            {
                count += value & 1u;
                value >>= 1;
            }
            return count;
        }

        static uint32_t _value_record_size(uint32_t format) { return _bit_count(format & 0xffu) * 2; }

        // The x advance of a value record, when its format carries one (bit 2, after the two placements).
        static int32_t _x_advance_of(const _font_bytes_t &font, uint32_t record, uint32_t format)
        {
            if (!(format & 0x4u))
            {
                return 0;
            }
            return _i16_at(font, record + _bit_count(format & 0x3u) * 2);
        }

        static bool _pair_value(const _font_bytes_t &font, uint32_t subtable, uint32_t left, uint32_t right, int32_t *value)
        {
            uint32_t format = _u16_at(font, subtable);
            uint32_t coverage_index = _coverage_index(font, subtable + _u16_at(font, subtable + 2), left);
            if (coverage_index == NO_ENTRY)
            {
                return false;
            }
            uint32_t format1 = _u16_at(font, subtable + 4);
            uint32_t format2 = _u16_at(font, subtable + 6);
            uint32_t size1 = _value_record_size(format1);
            uint32_t size2 = _value_record_size(format2);
            if (format == 1)
            {
                uint32_t pair_set_count = _u16_at(font, subtable + 8);
                if (coverage_index >= pair_set_count)
                {
                    return false;
                }
                uint32_t pair_set = subtable + _u16_at(font, subtable + 10 + coverage_index * 2);
                uint32_t count = _u16_at(font, pair_set);
                uint32_t record_size = 2 + size1 + size2;
                uint32_t low = 0;
                uint32_t high = count;
                while (low < high)
                {
                    uint32_t middle = (low + high) / 2;
                    uint32_t record = pair_set + 2 + middle * record_size;
                    uint32_t second = _u16_at(font, record);
                    if (second < right)
                    {
                        low = middle + 1;
                    }
                    else if (second > right)
                    {
                        high = middle;
                    }
                    else
                    {
                        *value = _x_advance_of(font, record + 2, format1);
                        return true;
                    }
                }
                return false;
            }
            if (format == 2)
            {
                uint32_t class1 = _class_of(font, subtable + _u16_at(font, subtable + 8), left);
                uint32_t class2 = _class_of(font, subtable + _u16_at(font, subtable + 10), right);
                uint32_t class1_count = _u16_at(font, subtable + 12);
                uint32_t class2_count = _u16_at(font, subtable + 14);
                if (class1 >= class1_count || class2 >= class2_count)
                {
                    return false;
                }
                uint32_t record = subtable + 16 + (class1 * class2_count + class2) * (size1 + size2);
                *value = _x_advance_of(font, record, format1);
                return true;
            }
            return false;
        }

        // Lookups apply in order and their adjustments add up; within a lookup the first
        // subtable holding the pair decides.
        static int32_t _gpos_kerning(const _face_t *face, uint32_t left, uint32_t right)
        {
            _font_bytes_t font = {face->data, (uint32_t)face->size};
            int32_t total = 0;
            uint32_t current_lookup = NO_ENTRY;
            bool matched = false;
            for (uint32_t index = 0; index < face->kern_subtables.length; index++)
            {
                const _kern_subtable_t &subtable = face->kern_subtables.data[index];
                if (subtable.lookup != current_lookup)
                {
                    current_lookup = subtable.lookup;
                    matched = false;
                }
                int32_t value = 0;
                if (!matched && _pair_value(font, subtable.offset, left, right, &value))
                {
                    total += value;
                    matched = true;
                }
            }
            return total;
        }

        bool _faces_init(_text_context_t *state) { return pool_init(&state->faces, state->allocator, handle_type_t::text_face, MAXIMUM_FACES, state->context_id); }

        // A face lives as long as its context: this runs only as the context is destroyed, its
        // atlas and the glyph map going with it, so no bitmap of a face outlives the face.
        static void _free_face(_text_context_t *state, _face_t *face)
        {
            if (handle_is_valid(face->source.handle))
            {
                // A synthesised oblique or bold owns nothing of its own here: its bitmaps are the
                // atlas's, and every other thing it works from is the source's - the bytes, the
                // parse, the cmap, the advances, the kerning. So it hands nothing back that the
                // source is still holding, and the order the two are freed in does not matter.
                return;
            }
            free(state->allocator, (void *)face->advances, sizeof(int32_t) * (face->glyph_count ? face->glyph_count : 1));
            free(state->allocator, face->inked, sizeof(uint8_t) * (face->glyph_count ? face->glyph_count : 1));
            free(state->allocator, face->inked_ready, sizeof(atomic_int32_t) * (face->glyph_count / CMAP_BLOCK + 1));
            free(state->allocator, face->cmap, sizeof(uint16_t) * CMAP_DIRECT_LIMIT);
            free(state->allocator, face->cmap_ready, sizeof(atomic_int32_t) * CMAP_BLOCK_COUNT);
            map_free(&face->kerning);
            list_free(&face->kern_subtables);
            free(state->allocator, face->info, sizeof(stbtt_fontinfo));
            free(state->allocator, face->owned, face->owned_size);
            if (face->system_font)
            {
                _system_release(face->system_font);
            }
            _sbix_index_free(state->allocator, &face->sbix);
            if (face->identity)
            {
                free(state->allocator, face->identity, strlen(face->identity) + 1);
            }
        }

        void _faces_free(_text_context_t *state)
        {
            for (uint32_t index = 0; index < state->faces.capacity; index++)
            {
                _face_t *face = &state->faces.items[index];
                if (face->active)
                {
                    _free_face(state, face);
                }
            }
            pool_free(&state->faces);
        }

        _face_t *_face(_text_context_t *state, face_t face)
        {
            return pool_get(&state->faces, face.handle);
        }

        // The face at the bottom of a derivation chain: the one that owns the bytes, the parse,
        // the cmap and the kerning map. **Walked, not hopped.** One hop was enough while an
        // oblique was the only derived kind, and a bold oblique is derived *twice* - so a single
        // hop from it lands on the emboldened face in the middle, whose kerning map is the zeroed
        // one a derived face carries. Writing a cache into that map is both a second owner of the
        // same numbers and a leak, since `_free_face` gives nothing back for a derived face.
        _face_t *_root_face(_text_context_t *state, _face_t *face)
        {
            while (face && handle_is_valid(face->source.handle))
            {
                _face_t *next = _face(state, face->source);
                if (!next)
                {
                    break; // a face outliving its source cannot happen - there is no destroy - but answering with what we have beats a null
                }
                face = next;
            }
            return face;
        }

        static stbtt_fontinfo *_info(const _face_t *face) { return (stbtt_fontinfo *)face->info; }

        // **stb's blocks, and the size they were had at**. stb frees with no size, and an allocator's free of
        // size 0 is "unknown" - which an arena, or a count of bytes, cannot take - so each block carries its size in a
        // header in front of it, 16 bytes so the block stays aligned. `user_data` is `stbtt_fontinfo::userdata`: the
        // context's allocator for a glyf face, null - the process's - for a CFF face, whose path in stb writes through its
        // block unasked (GetGlyphShapeT2). stb is reached only through an outline, and every outline is
        // asked under the context's mutex (`_rasterize_locked`, `_rasterize_color_locked`, `_color_reference_locked`).
        static constexpr size_t _STB_HEADER = 16;

        void *_stb_allocate(size_t size, void *user_data)
        {
            allocator_t *allocator = user_data ? (allocator_t *)user_data : allocator_default();
            uint8_t *block = (uint8_t *)allocate(allocator, size + _STB_HEADER, _STB_HEADER);
            if (!block)
            {
                return nullptr; // stb asks every block of the glyf path, and answers no vertices
            }
            memcpy(block, &size, sizeof(size));
            return block + _STB_HEADER;
        }

        void _stb_free(void *pointer, void *user_data)
        {
            if (!pointer)
            {
                return;
            }
            allocator_t *allocator = user_data ? (allocator_t *)user_data : allocator_default();
            uint8_t *block = (uint8_t *)pointer - _STB_HEADER;
            size_t size = 0;
            memcpy(&size, block, sizeof(size));
            free(allocator, block, size + _STB_HEADER);
        }

        // Mutex held. What every face is given once its metrics are read, whatever it was read from: the cmap table and
        // its blocks' flags, the kerning cache, and **the advances at no size** with their ink - built
        // here, before the handle is handed out, and never written again: what `_advance_of` scales to any size. A font
        // file's advances are its hmtx (`_glyph_metrics`), and its ink `stbtt_IsGlyphEmpty`'s - the question the
        // rasteriser answers with `bounds`, asked where there is no path yet - since a synthesised bold dilates only a
        // glyph with ink; a file of bitmaps alone has no outline to dilate; a system face's are the system's answers to
        // the same questions, the ink asked a block at a time when a bold first needs it (`_glyph_inked`).
        // **Every array a face is published with, had before its handle is taken**: a refusal frees what was
        // had, publishes nothing, and is said and counted once - a face is loaded whole or not at all.
        struct _face_arrays_t
        {
            uint16_t *cmap;
            atomic_int32_t *cmap_ready;
            int32_t *advances;
            uint8_t *inked;
            atomic_int32_t *inked_ready; // a system face's alone
            list_t<_kern_subtable_t> kern_subtables;
        };

        static void _face_arrays_free(_text_context_t *state, _face_arrays_t *arrays, uint32_t glyph_count)
        {
            uint32_t glyphs = glyph_count ? glyph_count : 1;
            free(state->allocator, arrays->cmap, sizeof(uint16_t) * CMAP_DIRECT_LIMIT);
            free(state->allocator, arrays->cmap_ready, sizeof(atomic_int32_t) * CMAP_BLOCK_COUNT);
            free(state->allocator, arrays->advances, sizeof(int32_t) * glyphs);
            free(state->allocator, arrays->inked, sizeof(uint8_t) * glyphs);
            free(state->allocator, arrays->inked_ready, sizeof(atomic_int32_t) * (glyph_count / CMAP_BLOCK + 1));
            list_free(&arrays->kern_subtables);
            *arrays = {};
        }

        // Mutex held. What every face is given once its metrics are read, whatever it was read from: the cmap table and
        // its blocks' flags, the kerning subtables, and **the advances at no size** with their ink -
        // built here, before the handle is handed out, and never written again: what `_advance_of` scales to any size. A
        // font file's advances are its hmtx (`_glyph_metrics`), and its ink `stbtt_IsGlyphEmpty`'s - the question the
        // rasteriser answers with `bounds`, asked where there is no path yet - since a synthesised bold dilates only a
        // glyph with ink; a file of bitmaps alone has no outline to dilate; a system face's are the system's answers to
        // the same questions, the ink asked a block at a time when a bold first needs it (`_glyph_inked`).
        static bool _face_arrays(_text_context_t *state, const _face_t &face, uint32_t gpos, const char *who, _face_arrays_t *out)
        {
            *out = {};
            uint32_t glyphs = face.glyph_count ? face.glyph_count : 1;
            bool system = face.outlines == _outlines_t::system;
            out->cmap = allocate_array<uint16_t>(state->allocator, CMAP_DIRECT_LIMIT);
            out->cmap_ready = allocate_array<atomic_int32_t>(state->allocator, CMAP_BLOCK_COUNT);
            out->advances = allocate_array<int32_t>(state->allocator, glyphs);
            out->inked = allocate_array<uint8_t>(state->allocator, glyphs);
            out->inked_ready = system ? allocate_array<atomic_int32_t>(state->allocator, face.glyph_count / CMAP_BLOCK + 1) : nullptr; // asked a block at a time: _glyph_inked
            bool held = out->cmap && out->cmap_ready && out->advances && out->inked && (!system || out->inked_ready);
            held = held && _find_kern_subtables(state, {face.data, (uint32_t)face.size}, gpos, &out->kern_subtables);
            if (held && system)
            {
                held = _system_advances(face.system_font, face.glyph_count, out->advances);
            }
            else if (held)
            {
                _font_bytes_t font = {face.data, (uint32_t)face.size};
                for (uint32_t glyph = 0; glyph < face.glyph_count; glyph++)
                {
                    int32_t advance = 0;
                    int32_t glyph_bearing = 0;
                    _glyph_metrics(font, face.tables, glyph, &advance, &glyph_bearing);
                    out->advances[glyph] = advance;
                    out->inked[glyph] = face.outlines == _outlines_t::font_file && !stbtt_IsGlyphEmpty(_info(&face), (int32_t)glyph) ? 1 : 0;
                }
            }
            if (!held)
            {
                set_error("text: %s: the room for a face of %u glyph(s) was refused", who, face.glyph_count);
                _refused(state);
                _face_arrays_free(state, out, face.glyph_count);
            }
            return held;
        }

        // Mutex held. A face published from the arrays had for it: nothing here can be refused.
        static void _publish_face(_text_context_t *state, _face_t *face, handle_t handle, _face_arrays_t *arrays, face_t *out)
        {
            face->cmap = arrays->cmap;
            face->cmap_ready = arrays->cmap_ready;
            map_init(&face->kerning, state->allocator); // a hint: a cache that keeps nothing on a refusal (_kerning_of)
            face->kern_subtables = arrays->kern_subtables;
            face->advances = arrays->advances;
            face->inked = arrays->inked;
            face->inked_ready = arrays->inked_ready;
            *arrays = {};
            face->active = true;
            *out = {handle};
        }

        // Mutex held. Parses the file - the face of a collection the options name - reads the metrics the module hands
        // out (vertical metrics from hhea, the em from head, x and cap height from OS/2 when it has them, the underline
        // from post, monospace from post's flag or from 'i' and 'M' agreeing) and publishes it. **Its cmap and metrics
        // are read by `tables.cpp`, its outlines by stb**: a file with glyf or CFF is opened by stb as
        // well; a file of CBDT bitmaps alone has no outline (`_outlines_t::none`), its glyphs its color table's. A file
        // with sbix is refused: sbix is drawn by the system alone, and on macOS its one font is a system face, which
        // CoreText draws - read as a file, its glyf glyphs are empty, and an emoji would be found and draw nothing.
        static bool _load_face_locked(_text_context_t *state, const void *bytes, size_t size, const face_options_t &options, uint8_t *owned, size_t owned_size, face_t *out)
        {
            const uint8_t *data = (const uint8_t *)bytes;
            if (size > UINT32_MAX)
            {
                set_error("text: load_face: %zu bytes is past the 4 GB a font file's offsets reach", size);
                return false;
            }
            _font_bytes_t font = {data, (uint32_t)size};
            int32_t face_count = size >= 12 ? stbtt_GetNumberOfFonts(data) : 0;
            if (face_count > 0 && options.collection_index >= (uint32_t)face_count)
            {
                set_error("text: load_face: face %u asked of a collection of %d (from 0)", options.collection_index, face_count);
                return false;
            }
            int32_t font_offset = face_count > 0 ? stbtt_GetFontOffsetForIndex(data, (int32_t)options.collection_index) : -1;
            _font_tables_t tables = {};
            if (font_offset < 0 || !_read_font_tables(font, (uint32_t)font_offset, &tables))
            {
                set_error("text: load_face: not a TrueType / OpenType face (%zu bytes)", size);
                return false;
            }
            uint32_t offset = (uint32_t)font_offset;
            if (_table_offset(font, offset, "sbix"))
            {
                set_error("text: load_face: an sbix face (%zu bytes) - sbix is drawn by the system alone", size);
                return false;
            }
            bool outlined = (_table_offset(font, offset, "glyf") && _table_offset(font, offset, "loca")) || _table_offset(font, offset, "CFF ");
            bool bitmaps = _table_offset(font, offset, "CBDT") && _table_offset(font, offset, "CBLC");
            if (!outlined && !bitmaps)
            {
                set_error("text: load_face: not a TrueType / OpenType face (%zu bytes): no outlines and no bitmaps", size);
                return false;
            }
            stbtt_fontinfo *info = nullptr;
            if (outlined)
            {
                info = allocate_struct<stbtt_fontinfo>(state->allocator);
                if (!info)
                {
                    set_error("text: load_face: the room to read a face's outlines was refused");
                    _refused(state);
                    return false;
                }
                // stb's blocks - an outline's vertices - from the context's allocator for glyf outlines, where stb asks
                // each one; a CFF face keeps the process's, because stb's CFF path writes through its block unasked
                // (stb_truetype.h's GetGlyphShapeT2).
                info->userdata = _table_offset(font, offset, "CFF ") ? nullptr : state->allocator;
                if (!stbtt_InitFont(info, data, font_offset))
                {
                    free(state->allocator, info, sizeof(stbtt_fontinfo));
                    set_error("text: load_face: outlines stb_truetype does not read (%zu bytes)", size);
                    return false;
                }
            }
            // Everything the face is published with, before its handle is taken: a refusal publishes nothing.
            uint32_t gpos = _table_offset(font, offset, "GPOS");
            _face_t made = {};
            made.outlines = outlined ? _outlines_t::font_file : _outlines_t::none;
            made.data = data;
            made.size = size;
            made.info = info;
            made.tables = tables;
            made.glyph_count = tables.glyph_count;
            _face_arrays_t arrays = {};
            if (!_face_arrays(state, made, gpos ? gpos : NO_ENTRY, "load_face", &arrays))
            {
                free(state->allocator, info, sizeof(stbtt_fontinfo));
                return false;
            }
            handle_t handle = pool_alloc(&state->faces);
            if (!handle_is_valid(handle))
            {
                _face_arrays_free(state, &arrays, tables.glyph_count);
                free(state->allocator, info, sizeof(stbtt_fontinfo));
                set_error("text: load_face: too many faces (MAXIMUM_FACES = %u)", MAXIMUM_FACES);
                return false;
            }
            _face_t *face = pool_get(&state->faces, handle);
            face->self = {handle};
            face->index = handle_index(handle);
            face->outlines = outlined ? _outlines_t::font_file : _outlines_t::none;
            face->data = data;
            face->size = size;
            face->owned = owned;
            face->owned_size = owned_size;
            face->info = info;
            face->tables = tables;
            face->pixel_font = options.pixel_font;
            face->glyph_count = tables.glyph_count;
            face->ascent = tables.ascent;
            face->descent = tables.descent;
            face->line_gap = tables.line_gap;
            uint32_t head = _table_offset(font, offset, "head");
            face->units_per_em = head ? (int32_t)_u16_at(font, head + 18) : 1000;
            if (face->units_per_em <= 0)
            {
                face->units_per_em = 1000;
            }
            uint32_t os2 = _table_offset(font, offset, "OS/2");
            if (os2 && _u16_at(font, os2) >= 2)
            {
                face->x_height = _i16_at(font, os2 + 86);
                face->cap_height = _i16_at(font, os2 + 88);
            }
            bool fixed_pitch = false;
            uint32_t post = _table_offset(font, offset, "post");
            if (post)
            {
                face->underline_position = -_i16_at(font, post + 8); // post says how far above the baseline, negative below; the module says below, positive
                face->underline_thickness = _i16_at(font, post + 10);
                fixed_pitch = _u32_at(font, post + 12) != 0;
            }
            if (face->underline_thickness <= 0)
            {
                face->underline_thickness = face->units_per_em / 20;
            }
            if (face->underline_position <= 0)
            {
                face->underline_position = face->units_per_em / 10;
            }
            uint32_t narrow_glyph = _cmap_glyph(font, tables.cmap, tables.glyph_count, 'i');
            uint32_t wide_glyph = _cmap_glyph(font, tables.cmap, tables.glyph_count, 'M');
            int32_t narrow_advance = 0;
            int32_t wide_advance = 0;
            int32_t bearing = 0;
            if (narrow_glyph)
            {
                _glyph_metrics(font, tables, narrow_glyph, &narrow_advance, &bearing);
            }
            if (wide_glyph)
            {
                _glyph_metrics(font, tables, wide_glyph, &wide_advance, &bearing);
            }
            face->monospace = fixed_pitch || (narrow_advance > 0 && narrow_advance == wide_advance);
            face->monospace_advance = wide_advance > 0 ? wide_advance : narrow_advance;
            // A color face by its tables: COLR layers, CBDT bitmaps, SVG documents (never by its name).
            const char *const color_tables[] = {"COLR", "CBDT", "SVG "};
            for (const char *table : color_tables)
            {
                face->color = face->color || _table_offset(font, offset, table) != 0;
            }
            _publish_face(state, face, handle, &arrays, out);
            return true;
        }

        void _face_family(_face_t *face, char *out, uint32_t capacity)
        {
            out[0] = 0;
            if (face->outlines == _outlines_t::system)
            {
                return; // not a file: the system is asked by the face itself
            }
            _font_bytes_t font = {face->data, (uint32_t)face->size};
            const uint32_t names[] = {16, 1};
            for (uint32_t name_id : names)
            {
                uint32_t length = 0;
                // Windows' Unicode records (3, 1), English (US) 0x409: UTF-16 big-endian, kept here where it is ASCII
                const uint8_t *name = _font_name(font, face->tables.font_offset, 3, 1, 0x409, name_id, &length);
                uint32_t written = 0;
                for (uint32_t at = 0; name && at + 1 < length && written + 1 < capacity; at += 2)
                {
                    if (name[at] != 0 || name[at + 1] >= 0x80)
                    {
                        written = 0; // not ASCII: not a name this reads
                        break;
                    }
                    out[written++] = (char)name[at + 1];
                }
                out[written] = 0;
                if (written)
                {
                    return;
                }
            }
        }

        static char *_copied_identity(allocator_t *allocator, const char *identity)
        {
            size_t length = strlen(identity);
            char *copy = (char *)allocate(allocator, length + 1, 1);
            if (copy)
            {
                memcpy(copy, identity, length + 1);
            }
            return copy; // null when refused: the caller's load is refused with it
        }

        // Mutex held. The face the pool already holds under `identity` - a system face by its PostScript name, a cascade's
        // file by its path and face - so asking for it again, by name or through the cascade, is the same face. Roots only:
        // a derived face carries its root's identity and is never what is asked for.
        static _face_t *_face_by_identity(_text_context_t *state, const char *identity)
        {
            for (uint32_t index = 0; index < state->faces.capacity; index++)
            {
                _face_t *face = &state->faces.items[index];
                if (face->active && !handle_is_valid(face->source.handle) && face->identity && strcmp(face->identity, identity) == 0)
                {
                    return face;
                }
            }
            return nullptr;
        }

        // Mutex held. A face the system has installed, from what the platform read of it: everything a font file's tables
        // would say, as the system reads it, and its GPOS table as the bytes the kerning reader reads. On failure the
        // platform's font and table are let go here.
        static bool _publish_system_face_locked(_text_context_t *state, _system_face_t *system, const char *who, face_t *out)
        {
            // Everything it is published with - its identity, its sbix index, its arrays - before its handle is taken: a
            // refusal publishes nothing, the platform's font and table let go as on every other failure here.
            _face_t made = {};
            made.outlines = _outlines_t::system;
            made.system_font = system->font;
            made.data = system->gpos;
            made.size = system->gpos_size;
            made.glyph_count = system->glyph_count;
            char *identity = _copied_identity(state->allocator, system->postscript_name);
            _sbix_index_t sbix = {};
            bool indexed = identity && (!system->color || _sbix_index_load(state->allocator, system->font, system->glyph_count, &sbix));
            _face_arrays_t arrays = {};
            if (!indexed)
            {
                set_error("text: %s: the room for a face of %u glyph(s) was refused", who, system->glyph_count);
                _refused(state);
            }
            if (!indexed || !_face_arrays(state, made, system->gpos ? 0 : NO_ENTRY, who, &arrays))
            {
                _sbix_index_free(state->allocator, &sbix);
                free(state->allocator, identity, identity ? strlen(identity) + 1 : 0);
                _system_release(system->font);
                free(state->allocator, system->gpos, system->gpos_size);
                return false;
            }
            handle_t handle = pool_alloc(&state->faces);
            if (!handle_is_valid(handle))
            {
                _face_arrays_free(state, &arrays, system->glyph_count);
                _sbix_index_free(state->allocator, &sbix);
                free(state->allocator, identity, strlen(identity) + 1);
                _system_release(system->font);
                free(state->allocator, system->gpos, system->gpos_size);
                set_error("text: %s: too many faces (MAXIMUM_FACES = %u)", who, MAXIMUM_FACES);
                return false;
            }
            _face_t *face = pool_get(&state->faces, handle);
            face->self = {handle};
            face->index = handle_index(handle);
            face->outlines = _outlines_t::system;
            face->system_font = system->font;
            face->identity = identity;
            face->color = system->color;
            face->data = system->gpos;
            face->size = system->gpos_size;
            face->owned = system->gpos;
            face->owned_size = system->gpos_size;
            face->glyph_count = system->glyph_count;
            face->units_per_em = system->units_per_em > 0 ? system->units_per_em : 1000;
            face->ascent = system->ascent;
            face->descent = system->descent;
            face->line_gap = system->line_gap;
            face->cap_height = system->cap_height;
            face->x_height = system->x_height;
            face->underline_position = system->underline_position > 0 ? system->underline_position : face->units_per_em / 10;
            face->underline_thickness = system->underline_thickness > 0 ? system->underline_thickness : face->units_per_em / 20;
            // which glyphs have art, and at which strikes: read from the table as the face is made, under the mutex and before
            // its handle is handed out, so every color question after reads it lock-free
            face->sbix = sbix;
            _publish_face(state, face, handle, &arrays, out);
            // Monospace as a font file's is judged, from the advances just read - before the handle is handed out.
            uint32_t narrow_glyph = _system_glyph(system->font, 'i');
            uint32_t wide_glyph = _system_glyph(system->font, 'M');
            int32_t narrow_advance = narrow_glyph && narrow_glyph < face->glyph_count ? face->advances[narrow_glyph] : 0;
            int32_t wide_advance = wide_glyph && wide_glyph < face->glyph_count ? face->advances[wide_glyph] : 0;
            face->monospace = system->fixed_pitch || (narrow_advance > 0 && narrow_advance == wide_advance);
            face->monospace_advance = wide_advance > 0 ? wide_advance : narrow_advance;
            return true;
        }

        static bool _load_system_face_locked(_text_context_t *state, const char *postscript_name, face_t *out)
        {
            _face_t *held = _face_by_identity(state, postscript_name);
            if (held)
            {
                *out = held->self;
                return true;
            }
            _system_face_t system = {};
            if (!_system_open(state->allocator, postscript_name, &system))
            {
                if (system.refused)
                {
                    _refused(state);
                }
                return false;
            }
            return _publish_system_face_locked(state, &system, "system_face", out);
        }

        bool _load_cascade_face_locked(_text_context_t *state, _cascade_answer_t *answer, face_t *out)
        {
            _face_t *held = _face_by_identity(state, answer->identity);
            if (held)
            {
                *out = held->self;
                return true;
            }
            if (answer->font)
            {
                _system_face_t system = {};
                if (!_system_open_font(state->allocator, answer->font, &system))
                {
                    if (system.refused)
                    {
                        _refused(state);
                    }
                    return false;
                }
                return _publish_system_face_locked(state, &system, "the system's cascade", out);
            }
            // A file: read whole and owned by the face, loaded as a font file is, at its face of a collection.
            void *bytes = nullptr;
            size_t size = 0;
            if (!answer->path || !filesystem::read(state->allocator, answer->path, &bytes, &size))
            {
                return false;
            }
            char *identity = _copied_identity(state->allocator, answer->identity); // before the load: a face is published whole
            if (!identity)
            {
                set_error("text: the system's cascade: the room for a face's identity was refused");
                _refused(state);
                free(state->allocator, bytes, size);
                return false;
            }
            if (!_load_face_locked(state, bytes, size, {.collection_index = answer->index}, (uint8_t *)bytes, size, out))
            {
                free(state->allocator, identity, strlen(identity) + 1);
                free(state->allocator, bytes, size);
                return false;
            }
            _face(state, *out)->identity = identity;
            return true;
        }

        face_t load_face(context_t context, const void *bytes, size_t size, const face_options_t &options)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: load_face: invalid context");
                return {};
            }
            if (!bytes || size == 0)
            {
                set_error("text: load_face: no bytes");
                return {};
            }
            face_t face = {};
            lock(state->mutex);
            _load_face_locked(state, bytes, size, options, nullptr, 0, &face);
            unlock(state->mutex);
            if (handle_is_valid(face.handle))
            {
                log_debug("text: face %u loaded (%zu bytes, face %u, %u glyphs%s)", handle_index(face.handle), size, options.collection_index, _face(state, face)->glyph_count, options.pixel_font ? ", pixel font" : "");
            }
            return face;
        }

        face_t system_face(context_t context, const char *postscript_name)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: system_face: invalid context");
                return {};
            }
            if (!postscript_name || !postscript_name[0])
            {
                set_error("text: system_face: no name");
                return {};
            }
            face_t face = {};
            lock(state->mutex);
            _load_system_face_locked(state, postscript_name, &face);
            unlock(state->mutex);
            if (handle_is_valid(face.handle))
            {
                log_debug("text: system face %u loaded (%s, %u glyphs)", handle_index(face.handle), postscript_name, _face(state, face)->glyph_count);
            }
            return face;
        }

        face_t builtin_face(context_t context, font_t font)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: builtin_face: invalid context");
                return {};
            }
            if ((uint32_t)font >= BUILTIN_FONT_COUNT)
            {
                set_error("text: builtin_face: no built-in font %u", (uint32_t)font);
                return {};
            }
            lock(state->mutex);
            face_t face = state->builtin[(uint32_t)font];
            if (handle_is_valid(face.handle))
            {
                unlock(state->mutex);
                return face;
            }
            const char *name = nullptr;
            const void *compressed = nullptr;
            uint32_t compressed_size = 0;
            if (!_builtin_font_data(font, &name, &compressed, &compressed_size))
            {
                unlock(state->mutex);
                set_error("text: builtin_face: no data for font %u", (uint32_t)font);
                return {};
            }
            uint32_t raw_size = _decompressed_length((const uint8_t *)compressed);
            uint8_t *raw = (uint8_t *)allocate(state->allocator, raw_size);
            if (!raw)
            {
                unlock(state->mutex);
                set_error("text: builtin_face: the room to decompress %s (%u bytes) was refused", name, raw_size);
                _refused(state);
                return {}; // nothing kept: asked again next time
            }
            if (!_decompress((const uint8_t *)compressed, raw, raw_size))
            {
                free(state->allocator, raw, raw_size);
                unlock(state->mutex);
                set_error("text: builtin_face: %s is damaged", name);
                return {};
            }
            // No built-in is a pixel font; the flag is for a face an app loads itself.
            if (!_load_face_locked(state, raw, raw_size, {}, raw, raw_size, &face))
            {
                free(state->allocator, raw, raw_size);
                unlock(state->mutex);
                return {};
            }
            state->builtin[(uint32_t)font] = face;
            uint32_t glyph_count = _face(state, face)->glyph_count;
            unlock(state->mutex);
            log_debug("text: %s loaded (%u bytes, %u glyphs)", name, raw_size, glyph_count);
            return face;
        }

        // ---- the synthesised oblique -------------------------------------------------------
        // A face of its own that borrows the source's parse, cmap and kerning and adds a shear.
        // Everything a shear does is in `_rasterize_locked` and nowhere else; everything else
        // about it is arranged here, and the arrangement is the whole design: an oblique is not
        // a mode any other code has to know about, it is a second face whose glyphs happen to
        // lean. That is what leaves shaping, measurement, line breaking, the atlas key, the ui's
        // styles and both renderers untouched.

        constexpr float32_t MAXIMUM_SLANT = 1.0f; // 45 degrees; past it the shear is not an italic but a mistake

        face_t oblique_face(context_t context, face_t source, float32_t slant)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: oblique_face: invalid context");
                return {};
            }
            lock(state->mutex);
            _face_t *original = _face(state, source);
            if (!original)
            {
                unlock(state->mutex);
                set_error("text: oblique_face: invalid source face");
                return {};
            }
            if (original->pixel_font)
            {
                unlock(state->mutex);
                set_error("text: oblique_face: %u is a pixel font, which is drawn for the grid a shear would ruin", original->index);
                return {};
            }
            // An **emboldened** source is allowed, and is the one way to a bold italic; a face
            // that already leans is not. One canonical face per (source, weight, slant) needs a
            // fixed order for the two derivations, and this is it.
            if (original->slant != 0.0f)
            {
                unlock(state->mutex);
                set_error("text: oblique_face: %u already leans; derive from the upright face and say the slant you want", original->index);
                return {};
            }
            if (!(slant > 0.0f) && !(slant < 0.0f))
            {
                unlock(state->mutex);
                set_error("text: oblique_face: a slant of 0 is the face itself");
                return {};
            }
            if (slant > MAXIMUM_SLANT || slant < -MAXIMUM_SLANT)
            {
                unlock(state->mutex);
                set_error("text: oblique_face: a slant of %.2f is past the %.2f limit", (float64_t)slant, (float64_t)MAXIMUM_SLANT);
                return {};
            }
            // The same source and the same slant answer with the same face. That is not a cache -
            // it is what lets a caller ask every frame, which an app whose italic follows the
            // theme's font has to do, and without it MAXIMUM_FACES would be spent in a second.
            for (uint32_t index = 0; index < state->faces.capacity; index++)
            {
                const _face_t &candidate = state->faces.items[index];
                if (candidate.active && handle_equals(candidate.source.handle, source.handle) && candidate.slant == slant)
                {
                    face_t found = candidate.self;
                    unlock(state->mutex);
                    return found;
                }
            }
            handle_t handle = pool_alloc(&state->faces);
            if (!handle_is_valid(handle))
            {
                unlock(state->mutex);
                set_error("text: oblique_face: too many faces (MAXIMUM_FACES = %u)", MAXIMUM_FACES);
                return {};
            }
            _face_t *face = pool_get(&state->faces, handle);
            // Every field of the source but the fallback, which an oblique starts without exactly
            // as a freshly loaded face does: a chain is the app's to say, and pointing at the
            // source's would put upright glyphs inside a leaning word.
            *face = *original;
            face->self = {handle};
            face->index = handle_index(handle);
            face->owned = nullptr; // the bytes are the source's; only it hands them back
            face->owned_size = 0;
            face->source = source;
            face->slant = slant;
            face->fallback = {};
            // Not an alias of the source's: `_kerning_of` asks the source for both, and a copy
            // here would be a table with two owners the moment either of them freed it.
            face->kerning = {};
            face->kern_subtables = {};
            face->active = true;
            unlock(state->mutex);
            log_debug("text: face %u is a %.2f oblique of face %u", handle_index(handle), (float64_t)slant, original->index);
            return {handle};
        }

        // ---- the synthesised bold -----------------------------------------------------------
        // The oblique's twin, arranged the same way and for the same reasons, and differing in
        // the one place that matters: **a dilation changes advances.** A shear moves no point
        // along the baseline, so an oblique can borrow the source's numbers outright; every glyph
        // of a bold is wider by about the dilation, so its advances carry it and a bold run
        // measures - and breaks - differently from the regular one. That is what bold is, and it
        // is why the dilation is in `_advance_of` and in `metrics` as well as in the rasteriser.

        constexpr float32_t MAXIMUM_WEIGHT = 0.1f; // a tenth of the em; past it the dilation closes a counter rather than thickening a stem

        face_t emboldened_face(context_t context, face_t source, float32_t weight)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: emboldened_face: invalid context");
                return {};
            }
            lock(state->mutex);
            _face_t *original = _face(state, source);
            if (!original)
            {
                unlock(state->mutex);
                set_error("text: emboldened_face: invalid source face");
                return {};
            }
            if (original->pixel_font)
            {
                unlock(state->mutex);
                set_error("text: emboldened_face: %u is a pixel font, which is drawn for the grid a dilation would fill in", original->index);
                return {};
            }
            // **The ordering rule**, so that there is one canonical face per (source, weight,
            // slant): a bold italic is an oblique *of* an emboldened face, never the other way
            // round. Both orders would draw the same glyphs, which is exactly the problem - two
            // handles for one drawing, each caching its own atlas entries and its own tables.
            if (original->slant != 0.0f)
            {
                unlock(state->mutex);
                set_error("text: emboldened_face: %u leans; embolden the upright face and shear that - oblique_face(emboldened_face(f, w), s)", original->index);
                return {};
            }
            if (original->weight != 0.0f)
            {
                unlock(state->mutex);
                set_error("text: emboldened_face: %u is already emboldened; derive from the source face and say the weight you want", original->index);
                return {};
            }
            if (!(weight > 0.0f))
            {
                unlock(state->mutex);
                set_error("text: emboldened_face: a weight of %.3f is the face itself or thinner than it", (float64_t)weight);
                return {};
            }
            if (weight > MAXIMUM_WEIGHT)
            {
                unlock(state->mutex);
                set_error("text: emboldened_face: a weight of %.3f is past the %.3f limit", (float64_t)weight, (float64_t)MAXIMUM_WEIGHT);
                return {};
            }
            // The same source and the same weight answer with the same face, exactly as the
            // oblique's do and for the same reason: a caller whose bold follows the theme's font
            // asks every frame, and without this MAXIMUM_FACES would be spent in a second.
            for (uint32_t index = 0; index < state->faces.capacity; index++)
            {
                const _face_t &candidate = state->faces.items[index];
                if (candidate.active && handle_equals(candidate.source.handle, source.handle) && candidate.weight == weight &&
                    candidate.slant == 0.0f)
                {
                    face_t found = candidate.self;
                    unlock(state->mutex);
                    return found;
                }
            }
            handle_t handle = pool_alloc(&state->faces);
            if (!handle_is_valid(handle))
            {
                unlock(state->mutex);
                set_error("text: emboldened_face: too many faces (MAXIMUM_FACES = %u)", MAXIMUM_FACES);
                return {};
            }
            _face_t *face = pool_get(&state->faces, handle);
            // Every field of the source but the fallback, which a bold starts without exactly as
            // an oblique does: a chain is the app's to say, and pointing at the source's would
            // put regular glyphs inside a bold word.
            *face = *original;
            face->self = {handle};
            face->index = handle_index(handle);
            face->owned = nullptr; // the bytes are the source's; only it hands them back
            face->owned_size = 0;
            face->source = source;
            face->weight = weight;
            face->fallback = {};
            // Not an alias of the source's: `_kerning_of` asks the root of the chain for both,
            // and a copy here would be a table with two owners the moment either of them freed
            // it. The map that **grows** has exactly one owner; the fixed allocations - the
            // parse, the cmap - are shared by pointer and are safe to be.
            face->kerning = {};
            face->kern_subtables = {};
            face->active = true;
            unlock(state->mutex);
            log_debug("text: face %u is a %.3f bold of face %u", handle_index(handle), (float64_t)weight, original->index);
            return {handle};
        }

        // What a synthesised bold adds to a glyph, in pixels at one size. The weight is a
        // fraction of the em and the scale is `pixel_size / units_per_em`, so the dilation in
        // font units times the scale is just `weight * pixel_size` - resolution-independent by
        // construction, which is the whole reason the weight is stated that way.
        static float32_t _dilation(const _face_t *face, float32_t pixel_size)
        {
            return face->weight * pixel_size;
        }

        bool is_valid(context_t context, face_t face)
        {
            _text_context_t *state = _context(context);
            return state && _face(state, face) != nullptr;
        }

        bool pixel_font(context_t context, face_t face)
        {
            _text_context_t *state = _context(context);
            _face_t *record = state ? _face(state, face) : nullptr;
            return record && record->pixel_font;
        }

        void set_fallback(context_t context, face_t face, face_t fallback)
        {
            _text_context_t *state = _context(context);
            _face_t *record = state ? _face(state, face) : nullptr;
            if (!record)
            {
                set_error("text: set_fallback: invalid face");
                return;
            }
            if (handle_is_valid(fallback.handle) && !_face(state, fallback))
            {
                set_error("text: set_fallback: invalid fallback face");
                return;
            }
            // the chain must not come back around: a missing glyph would loop forever
            face_t cursor = fallback;
            for (uint32_t depth = 0; depth < MAXIMUM_FACES && handle_is_valid(cursor.handle); depth++)
            {
                if (handle_equals(cursor.handle, face.handle))
                {
                    set_error("text: set_fallback: the fallback chain would loop");
                    return;
                }
                cursor = _face(state, cursor)->fallback;
            }
            lock(state->mutex);
            record->fallback = fallback;
            unlock(state->mutex);
        }

        face_metrics_t metrics(context_t context, face_t face, float32_t pixel_size)
        {
            _text_context_t *state = _context(context);
            _face_t *record = state ? _face(state, face) : nullptr;
            if (!record)
            {
                return {};
            }
            float32_t scale = pixel_size / (float32_t)record->units_per_em;
            face_metrics_t result = {};
            result.ascent = (float32_t)record->ascent * scale;
            result.descent = -(float32_t)record->descent * scale;
            result.line_gap = (float32_t)record->line_gap * scale;
            result.cap_height = (float32_t)record->cap_height * scale;
            result.x_height = (float32_t)record->x_height * scale;
            result.underline_position = (float32_t)record->underline_position * scale;
            result.underline_thickness = (float32_t)record->underline_thickness * scale;
            result.monospace = record->monospace;
            result.advance = _cell_of(record, pixel_size);
            // **The second door onto the same two numbers, and it has to say what the first
            // says.** A synthesised bold dilates every glyph, so a monospace bold's cell is that
            // much wider (`_cell_of`, the grid's own cell) - and a code editor does its column
            // arithmetic from `advance` here, so the two disagreeing is a caret that drifts a
            // pixel per column. The underline goes with it for the plain reason that a
            // hairline under bold text reads as a mistake: the rule is the same ink dilated by
            // the same amount, and the decoration is ink.
            if (record->weight > 0.0f && result.underline_thickness > 0.0f)
            {
                result.underline_thickness += _dilation(record, pixel_size);
            }
            return result;
        }

        float32_t _cell_of(const _face_t *face, float32_t pixel_size)
        {
            if (!face->monospace)
            {
                return 0.0f;
            }
            float32_t cell = (float32_t)face->monospace_advance * (pixel_size / (float32_t)face->units_per_em);
            return face->weight > 0.0f ? cell + _dilation(face, pixel_size) : cell;
        }

        // ---- the cmap ----------------------------------------------------------------------
        // Below CMAP_DIRECT_LIMIT a table per face, filled a block of 256 at a time under the
        // mutex and published through the block's flag, so a warm block is a plain read from any
        // thread; above it the font's cmap directly, which stb reads without writing anything.

        // The face's own cmap, from its source. Both read without writing anything, so either is safe from any thread.
        static uint32_t _source_glyph(const _face_t *face, uint32_t codepoint)
        {
            if (face->outlines == _outlines_t::system)
            {
                return _system_glyph(face->system_font, codepoint);
            }
            return _cmap_glyph({face->data, (uint32_t)face->size}, face->tables.cmap, face->glyph_count, codepoint);
        }

        uint32_t _glyph_index_of(_text_context_t *state, _face_t *face, uint32_t codepoint)
        {
            if (codepoint >= CMAP_DIRECT_LIMIT)
            {
                return _source_glyph(face, codepoint);
            }
            uint32_t block = codepoint / CMAP_BLOCK;
            if (!atomic_load(&face->cmap_ready[block]))
            {
                lock(state->mutex);
                if (!atomic_load(&face->cmap_ready[block]))
                {
                    for (uint32_t index = 0; index < CMAP_BLOCK; index++)
                    {
                        uint32_t value = block * CMAP_BLOCK + index;
                        face->cmap[value] = (uint16_t)(_source_glyph(face, value) + 1);
                    }
                    atomic_store(&face->cmap_ready[block], 1);
                }
                unlock(state->mutex);
            }
            return (uint32_t)face->cmap[codepoint] - 1;
        }

        uint32_t _glyph_index(context_t context, face_t face, uint32_t codepoint)
        {
            _text_context_t *state = _context(context);
            _face_t *record = state ? _face(state, face) : nullptr;
            return record ? _glyph_index_of(state, record, codepoint) : 0;
        }

        // ---- advances ----------------------------------------------------------------------

        // A size to a quarter pixel: what a bitmap is of, and part of its key - so a zoom that walks
        // a size a hair at a time draws from one bitmap a quarter pixel, and the atlas holds a
        // quarter pixel's glyphs once. A glyph's width is never of it (the door below).
        uint32_t _quantise(float32_t pixel_size)
        {
            // through the door (reached by a color glyph's case at a size of 1e30): what it was at every
            // size a quarter-pixel key holds - 1 at and below a quarter pixel, and for a NaN - and a size past 2^32
            // quarter pixels held there
            int64_t quarters = 1;
            float_to_integer((float64_t)(pixel_size * (float32_t)SIZE_QUANTUM + 0.5f), 1, UINT32_MAX, &quarters);
            return (uint32_t)quarters;
        }

        // **The one door onto how wide a glyph is**:
        // the face's units times **the size as asked** over its units per em, and the
        // dilation where there is ink at that size too. **A glyph's width is the font's at the size
        // asked, and its bitmap the font's at the quarter pixel**: so a text's measure is
        // proportional to its size - a zoom is a scale, and a scale changes no measure in points -
        // where at the quarter pixel a line of N ems was N / 8 pixels wide of its own at a size off
        // the grid, and a node holding words was another size in points at every zoom. A bitmap is
        // drawn at most an eighth of a pixel an em off its advance, under a pixel at any em.
        // `measure` answers what `layout` answers by both reading this door; the kerning between a
        // pair is scaled at the same size where the shaper reads it; the metrics are at it too.
        // Whether a glyph has ink: a font file's flags were filled at load; a system face's block is asked of the system
        // when a bold first needs it, under the mutex (taken inside), and read lock-free from then on, as the cmap is. A
        // derived face holds its root's pointers, so a block filled through either is filled for both.
        static bool _glyph_inked(_text_context_t *state, _face_t *face, uint32_t glyph)
        {
            if (face->inked_ready)
            {
                uint32_t block = glyph / CMAP_BLOCK;
                if (!atomic_load(&face->inked_ready[block]))
                {
                    lock(state->mutex);
                    if (!atomic_load(&face->inked_ready[block]))
                    {
                        uint32_t first = block * CMAP_BLOCK;
                        _system_inked(face->system_font, first, minimum(CMAP_BLOCK, face->glyph_count - first), face->inked + first);
                        atomic_store(&face->inked_ready[block], 1);
                    }
                    unlock(state->mutex);
                }
            }
            return face->inked[glyph] != 0;
        }

        float32_t _advance_of(_text_context_t *state, _face_t *face, uint32_t glyph, float32_t pixel_size)
        {
            if (glyph >= face->glyph_count)
            {
                return 0.0f;
            }
            float32_t size = pixel_size;
            float32_t scale = size / (float32_t)face->units_per_em;
            float32_t advance = (float32_t)face->advances[glyph] * scale;
            // **A dilation changes advances, and a shear does not** - the one way a synthesised
            // bold differs from the oblique. The glyph is wider by the dilation, so the pen has to
            // move by that much more or a bold run overlaps itself. A glyph with **no outline is
            // not dilated**: there is no ink to thicken, and widening a space would put the weight
            // between the words rather than in them.
            float32_t dilation = _dilation(face, size);
            if (dilation > 0.0f && _glyph_inked(state, face, glyph))
            {
                advance += dilation;
            }
            return advance;
        }

        float32_t _glyph_advance(context_t context, face_t face, float32_t pixel_size, uint32_t glyph)
        {
            _text_context_t *state = _context(context);
            _face_t *record = state ? _face(state, face) : nullptr;
            return record ? _advance_of(state, record, glyph, pixel_size) : 0.0f;
        }

        int32_t _kerning_of(_text_context_t *state, _face_t *face, uint32_t left, uint32_t right)
        {
            // A synthesised oblique kerns exactly as its source does - a shear moves no point
            // along the baseline - and so does a synthesised bold: a dilation widens every glyph
            // by the same amount, which is in the advance already, and leaves the *correction*
            // between a pair alone. So both ask the root of the chain rather than keeping a
            // second cache of the same numbers. Which is also the rule that keeps the sharing safe: this map
            // **grows**, and a table with two owners is one rehash away from the other holding a
            // pointer that has been freed. Everything an oblique borrows and never asks the
            // source for is a fixed allocation (the parse, the cmap), where two writers under the
            // one mutex are no different from two threads.
            uint64_t key = ((uint64_t)left << 32) | right;
            lock(state->mutex);
            face = _root_face(state, face);
            const int32_t *cached = map_get(&face->kerning, key);
            int32_t value = 0;
            if (cached)
            {
                value = *cached;
            }
            else
            {
                // A face without GPOS pairs: a font file's `kern` table through stb; a system face's GPOS is all that is read
                // of its kerning (no `kern`, no AAT `kerx`), so it has none.
                if (face->kern_subtables.length)
                {
                    value = _gpos_kerning(face, left, right);
                }
                else if (face->outlines == _outlines_t::font_file)
                {
                    value = stbtt_GetGlyphKernAdvance(_info(face), (int32_t)left, (int32_t)right);
                }
                map_set(&face->kerning, key, value);
            }
            unlock(state->mutex);
            return value;
        }

        // ---- rasterising -------------------------------------------------------------------
        // Mutex held. The outline at the table's scale, shifted by the phase and sheared by the
        // face's slant, filled by shapes into a mask the size of its own bounds, placed in the
        // atlas; the entry remembers the bitmap's offset from the pen and the slot it was reached
        // through.

        // One glyph into the atlas. The **box is the outline's own bounds**, tight at every edge:
        // the path is built in pixel space about the pen and the baseline, `shapes::bounds` solves
        // the curve extrema for it, and the box is that rounded out to whole pixels. It used to be
        // `stbtt_GetGlyphBitmapBoxSubpixel`, which is the glyph's *declared* bounding box scaled -
        // the same answer for every face that declares an honest one, which is every face here,
        // and the reason nothing moved when this replaced it. A shear is why it had to: the
        // sheared image of a bounding box is a parallelogram, and the box around *that* is slack
        // wherever the extreme x and the extreme y are reached at different points - six blank
        // columns beside an `A` at 40 px, measured. The outline's own bounds have no such gap,
        // upright or leaning, and they are one answer rather than one per case.
        //
        // The shear itself is applied in **font units**, where the baseline is y = 0 by definition
        // and no origin has to be recovered, and to the control points as well as the ends, since
        // an affine map of a bezier is the bezier of the mapped points - the same reason the SVG
        // front end folds a transform into a path. At slant 0 it adds a zero and every glyph is
        // where it was.
        // A glyph's bitmap's key, exact: its quantised size in the upper 32 bits, then its glyph, its
        // phase and its face's pool index - which MAXIMUM_FACES (128) holds in seven bits and a face's index names one face
        // for the life of the context. Each field's limit is asserted: one past it would be read as the next field's.
        // Never 0, a quantised size being at least 1.
        static_assert(MAXIMUM_FACES <= 128 && PHASES <= 4, "a glyph key packs a face's index in seven bits and a phase in two");
        uint64_t _glyph_key(uint32_t face_index, uint32_t quantised, uint32_t glyph, uint32_t phase)
        {
            PYCO_ASSERT(face_index < MAXIMUM_FACES && phase < PHASES && glyph <= 0xffffu);
            return ((uint64_t)quantised << 32) | ((uint64_t)glyph << 9) | ((uint64_t)phase << 7) | (uint64_t)face_index;
        }

        // A glyph's outline as its face's source gives it, in font units, y up: stb's vertices for a font file - which
        // closes a contour only by starting the next - and the system's path for a system face. A file of bitmaps alone
        // has none.
        // False when its room was refused: stb's vertices - which stb answers as none, so a glyph with ink and
        // no vertices is told apart from a space by the ink had at load - or the elements' room. A refused outline is no
        // outline, never an empty one drawn as a space.
        static bool _outline_of(const _face_t *face, uint32_t glyph, list_t<_outline_element_t> *elements)
        {
            if (face->outlines == _outlines_t::system)
            {
                return _system_outline(face->system_font, glyph, elements);
            }
            if (face->outlines == _outlines_t::none)
            {
                return true;
            }
            stbtt_vertex *vertices = nullptr;
            int32_t vertex_count = stbtt_GetGlyphShape(_info(face), (int32_t)glyph, &vertices);
            if (vertex_count <= 0)
            {
                return !(glyph < face->glyph_count && face->inked[glyph]);
            }
            if (!list_reserve_more(elements, (uint32_t)vertex_count))
            {
                stbtt_FreeShape(_info(face), vertices);
                return false;
            }
            for (int32_t vertex_index = 0; vertex_index < vertex_count; vertex_index++)
            {
                const stbtt_vertex &vertex = vertices[vertex_index];
                // shapes' order: the controls, then the end
                _outline_element_t element = {};
                switch (vertex.type)
                {
                case STBTT_vmove:
                case STBTT_vline:
                    element.command = vertex.type == STBTT_vmove ? _outline_command_t::move : _outline_command_t::line;
                    element.x[0] = (float32_t)vertex.x;
                    element.y[0] = (float32_t)vertex.y;
                    break;
                case STBTT_vcurve:
                    element.command = _outline_command_t::quadratic;
                    element.x[0] = (float32_t)vertex.cx;
                    element.y[0] = (float32_t)vertex.cy;
                    element.x[1] = (float32_t)vertex.x;
                    element.y[1] = (float32_t)vertex.y;
                    break;
                case STBTT_vcubic:
                    element.command = _outline_command_t::cubic;
                    element.x[0] = (float32_t)vertex.cx;
                    element.y[0] = (float32_t)vertex.cy;
                    element.x[1] = (float32_t)vertex.cx1;
                    element.y[1] = (float32_t)vertex.cy1;
                    element.x[2] = (float32_t)vertex.x;
                    element.y[2] = (float32_t)vertex.y;
                    break;
                default:
                    continue;
                }
                list_push(elements, element); // within the room reserved above
            }
            stbtt_FreeShape(_info(face), vertices);
            return true;
        }

        // A glyph's outline as a path in pixels about the pen and the baseline, y down, sheared by the face's slant and
        // moved right by `shift` (a sub-pixel phase): what a coverage bitmap fills, and each layer of a COLR glyph.
        bool _glyph_path(_text_context_t *state, const _face_t *face, uint32_t glyph, float32_t scale, float32_t shift, shapes::path_t *path)
        {
            allocator_t *scratch = allocator_temporary();
            list_t<_outline_element_t> elements = {};
            list_init(&elements, scratch); // its room is the outline's own count, reserved by `_outline_of`
            if (!_outline_of(face, glyph, &elements))
            {
                set_error("text: the room for the outline of glyph %u was refused", glyph);
                _refused(state);
                list_free(&elements);
                return false;
            }
            bool open = false;
            for (uint32_t element_index = 0; element_index < elements.length; element_index++)
            {
                const _outline_element_t &element = elements.data[element_index];
                // font units, y up -> pixels about the pen and the baseline, y down, sheared by the face's slant
                vector2_t points[3] = {};
                for (uint32_t point = 0; point < 3; point++)
                {
                    float32_t x = element.x[point] + face->slant * element.y[point];
                    points[point] = {x * scale + shift, -element.y[point] * scale};
                }
                switch (element.command)
                {
                case _outline_command_t::move:
                    if (open)
                    {
                        shapes::close(path);
                    }
                    shapes::move_to(path, points[0]);
                    open = true;
                    break;
                case _outline_command_t::line:
                    shapes::line_to(path, points[0]);
                    break;
                case _outline_command_t::quadratic:
                    shapes::quadratic_to(path, points[0], points[1]);
                    break;
                case _outline_command_t::cubic:
                    shapes::cubic_to(path, points[0], points[1], points[2]);
                    break;
                }
            }
            if (open)
            {
                shapes::close(path);
            }
            list_free(&elements);
            if (path->refused)
            {
                // asked once, where the path is had: a glyph is never drawn from part of its
                // outline
                set_error("text: the room for the path of glyph %u was refused", glyph);
                _refused(state);
                return false;
            }
            return true;
        }

        static uint32_t _rasterize_locked(_text_context_t *state, _face_t *face, uint32_t quantised, uint32_t glyph, uint32_t phase)
        {
            float32_t pixel_size = (float32_t)quantised / (float32_t)SIZE_QUANTUM;
            float32_t scale = pixel_size / (float32_t)face->units_per_em;
            float32_t shift = (float32_t)phase / (float32_t)PHASES;
            allocator_t *scratch = allocator_temporary();
            shapes::path_t path = {};
            shapes::path_init(&path, scratch);
            if (!_glyph_path(state, face, glyph, scale, shift, &path))
            {
                shapes::path_free(&path);
                return NO_ENTRY; // refused, and said: not drawn this frame, nothing kept, asked again the next
            }
            shapes::bounds_t box = shapes::bounds(path);
            // **A synthesised bold is a fill and a stroke of the same outline**, composited with
            // `max()` - which is what `shapes` does for every path anyway, and why fill and stroke
            // compose that way rather than additively: an outline that doubles back on itself (every
            // stem of every glyph) would otherwise darken along its own seam.
            //
            // The stroke is centred on the outline, so a width of `dilation` grows the shape by
            // half of it in **every** direction - which the box has to be told about, or the
            // rasteriser fills a mask cut to the undilated bounds and the weight is shaved off
            // all four sides. Round cap and round join, so that the growth *is* half the width
            // everywhere: a miter join overshoots a sharp corner by an amount that depends on the
            // angle, and there is no box that could be sized for it.
            float32_t dilation = _dilation(face, pixel_size);
            float32_t reach = dilation * 0.5f;
            if (dilation > 0.0f && box.minimum.x <= box.maximum.x)
            {
                box.minimum.x -= reach;
                box.minimum.y -= reach;
                box.maximum.x += reach;
                box.maximum.y += reach;
            }
            int32_t x0 = 0;
            int32_t y0 = 0;
            uint32_t width = 0;
            uint32_t height = 0;
            if (box.minimum.x <= box.maximum.x) // a space has no outline at all, and bounds says so
            {
                x0 = (int32_t)floorf(box.minimum.x);
                y0 = (int32_t)floorf(box.minimum.y);
                int32_t x1 = (int32_t)ceilf(box.maximum.x);
                int32_t y1 = (int32_t)ceilf(box.maximum.y);
                width = x1 > x0 ? (uint32_t)(x1 - x0) : 0;
                height = y1 > y0 ? (uint32_t)(y1 - y0) : 0;
            }
            uint32_t entry = NO_ENTRY;
            if (width == 0 || height == 0)
            {
                entry = _atlas_place(state, 0, 0, nullptr);
                x0 = 0;
                y0 = 0;
            }
            else
            {
                shapes::mask_t mask = {};
                bool covered = shapes::mask_init(&mask, scratch, width, height);
                if (covered)
                {
                    // The path is about the pen; the mask's origin is the box's corner.
                    shapes::transform_t to_mask = shapes::transform_translate({-(float32_t)x0, -(float32_t)y0});
                    covered = shapes::fill(&mask, path, to_mask, shapes::fill_rule_t::nonzero, scratch);
                    if (covered && dilation > 0.0f)
                    {
                        shapes::stroke_t style = {dilation, shapes::cap_t::round, shapes::join_t::round, 0.0f};
                        covered = shapes::stroke(&mask, path, to_mask, style, scratch);
                    }
                    if (covered)
                    {
                        entry = _atlas_place(state, width, height, mask.coverage);
                    }
                    shapes::mask_free(&mask);
                }
                if (!covered)
                {
                    // a room refused - the mask's, or the fill's or the stroke's (said there): not drawn this frame,
                    // nothing kept, counted, asked again the next
                    set_error("text: the room to rasterise glyph %u was refused", glyph);
                    _refused(state);
                }
            }
            shapes::path_free(&path);
            if (entry == NO_ENTRY)
            {
                return NO_ENTRY;
            }
            _entry_t *record = &state->entries.data[entry];
            record->face = face->index;
            record->key = _glyph_key(face->index, quantised, glyph, phase);
            record->bearing_x = x0;
            record->bearing_y = y0;
            map_set(&state->glyphs, record->key, entry); // a cache: refused, the entry stays unkeyed - drawn this frame, aged out as any
            return entry;
        }

        // ---- quads -------------------------------------------------------------------------

        static void _set_uv(_text_context_t *state, const _entry_t &entry, glyph_quad_t *quad)
        {
            float32_t page_size = (float32_t)state->page_size;
            quad->page = entry.page;
            quad->color = entry.color;
            quad->uv_minimum = {(float32_t)entry.x / page_size, (float32_t)entry.y / page_size};
            quad->uv_maximum = {(float32_t)(entry.x + entry.width) / page_size, (float32_t)(entry.y + entry.height) / page_size};
        }

        struct _quad_cache_t // a run's face and quantised size, resolved once per change
        {
            handle_t face_handle;
            float32_t pixel_size; // as the glyph asked it: what says the run changed
            _face_t *face;
            uint32_t quantised;
            float32_t size; // the quantised size in pixels: what the bitmap is drawn at
        };

        // Mutex held. A color glyph's quad: drawn at its fit - the face's reference ink as tall as the style's band and
        // centred on it, narrowed to the glyph's advance where that is narrower (the grid's cells) - from a color page, at one phase on a pen rounded to the pixel, since a bitmap has no sub-pixel
        // outline to place.
        static bool _color_quad_locked(_text_context_t *state, _face_t *face, const glyph_t &glyph, vector2_t pen, _color_kind_t color, glyph_quad_t *quad)
        {
            _color_fit_t fit = _color_fit_within(state, face, glyph.glyph, glyph.style_face, glyph.pixel_size, glyph.advance, true);
            uint32_t quantised = _quantise(fit.size);
            const uint32_t *found = map_get(&state->glyphs, _glyph_key(face->index, quantised, glyph.glyph, 0));
            uint32_t entry_index = found ? *found : _rasterize_color_locked(state, face, quantised, glyph.glyph, color);
            if (entry_index == NO_ENTRY)
            {
                return false;
            }
            _atlas_touch(state, entry_index);
            const _entry_t &entry = state->entries.data[entry_index];
            float32_t snapped_x = floorf(pen.x + glyph.offset.x + 0.5f);
            float32_t baseline = floorf(pen.y + glyph.offset.y + fit.shift_y + 0.5f);
            quad->rectangle = {snapped_x + (float32_t)entry.bearing_x, baseline + (float32_t)entry.bearing_y, (float32_t)entry.width, (float32_t)entry.height};
            if (entry.page == NO_PAGE)
            {
                return false;
            }
            _set_uv(state, entry, quad);
            return true;
        }

        // Mutex held. The pen snapped: a pixel font and every size from PHASE_LIMIT up round to
        // the nearest pixel; below it the fractional x picks the phase.
        static bool _quad_locked(_text_context_t *state, const glyph_t &glyph, vector2_t pen, glyph_quad_t *quad, _quad_cache_t *cache)
        {
            *quad = {};
            quad->page = NO_PAGE;
            if (!cache->face || !handle_equals(cache->face_handle, glyph.face.handle) || cache->pixel_size != glyph.pixel_size)
            {
                cache->face = _face(state, glyph.face);
                cache->face_handle = glyph.face.handle;
                cache->pixel_size = glyph.pixel_size;
                cache->quantised = _quantise(glyph.pixel_size);
                cache->size = (float32_t)cache->quantised / (float32_t)SIZE_QUANTUM;
            }
            _face_t *face = cache->face;
            if (!face || glyph.glyph >= face->glyph_count)
            {
                return false;
            }
            _color_kind_t color = _color_glyph(state, face, glyph.glyph);
            if (_color_drawn(color))
            {
                return _color_quad_locked(state, face, glyph, pen, color, quad);
            }
            if (color == _color_kind_t::foreground && !state->said_foreground)
            {
                state->said_foreground = true;
                log_warn("text: a COLR glyph of face %u has a layer in the text's own color: drawn as its outline glyph in the text's paint (said once)", face->index);
            }
            if (face->outlines == _outlines_t::none)
            {
                // A file of bitmaps alone draws from its color table, and a glyph it has no bitmap for draws the box:
                // the style's own .notdef at the style's size. A style of bitmaps alone has no box to draw either.
                _face_t *style = _face(state, glyph.style_face);
                if (!style || style->outlines == _outlines_t::none)
                {
                    return false;
                }
                glyph_t box = glyph;
                box.glyph = 0;
                box.face = glyph.style_face;
                return _quad_locked(state, box, pen, quad, cache);
            }
            float32_t x = pen.x + glyph.offset.x;
            float32_t y = pen.y + glyph.offset.y;
            float32_t snapped_x = 0.0f;
            uint32_t phase = 0;
            if (face->pixel_font || cache->size >= PHASE_LIMIT)
            {
                snapped_x = floorf(x + 0.5f);
            }
            else
            {
                snapped_x = floorf(x);
                phase = (uint32_t)((x - snapped_x) * (float32_t)PHASES);
                if (phase >= PHASES)
                {
                    phase = PHASES - 1;
                }
            }
            float32_t baseline = floorf(y + 0.5f);
            const uint32_t *found = map_get(&state->glyphs, _glyph_key(face->index, cache->quantised, glyph.glyph, phase));
            uint32_t entry_index = found ? *found : NO_ENTRY;
            if (entry_index == NO_ENTRY)
            {
                entry_index = _rasterize_locked(state, face, cache->quantised, glyph.glyph, phase);
                if (entry_index == NO_ENTRY)
                {
                    return false;
                }
            }
            _atlas_touch(state, entry_index);
            const _entry_t &entry = state->entries.data[entry_index];
            quad->rectangle = {snapped_x + (float32_t)entry.bearing_x, baseline + (float32_t)entry.bearing_y, (float32_t)entry.width, (float32_t)entry.height};
            if (entry.page == NO_PAGE)
            {
                return false;
            }
            _set_uv(state, entry, quad);
            return true;
        }

        bool glyph_quad(context_t context, const glyph_t &glyph, vector2_t pen, glyph_quad_t *quad)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                *quad = {};
                quad->page = NO_PAGE;
                return false;
            }
            _quad_cache_t cache = {};
            lock(state->mutex);
            bool drawn = _quad_locked(state, glyph, pen, quad, &cache);
            unlock(state->mutex);
            return drawn;
        }

        uint32_t glyph_quads(context_t context, const glyph_t *glyphs, uint32_t count, vector2_t pen, glyph_quad_t *quads)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                for (uint32_t index = 0; index < count; index++)
                {
                    quads[index] = {};
                    quads[index].page = NO_PAGE;
                }
                return 0;
            }
            uint32_t drawn = 0;
            _quad_cache_t cache = {};
            lock(state->mutex);
            for (uint32_t index = 0; index < count; index++)
            {
                if (_quad_locked(state, glyphs[index], pen, &quads[index], &cache))
                {
                    drawn++;
                }
                pen.x += glyphs[index].advance;
            }
            unlock(state->mutex);
            return drawn;
        }

        uint64_t _icon_key(const shapes::figure_set_t &set, uint32_t index, uint32_t width, uint32_t height, rotation_t turn, bool mirror)
        {
            uint64_t key = hash_combine(hash_combine(hash_combine(_ICON_KEY_SALT, hash_key((uint64_t)(uintptr_t)set.data)), hash_key(index)), hash_key(width));
            if (height != width || turn != rotation_t::none || mirror)
            {
                // one word for the three, so a height and a turn can never stand for each other
                key = hash_combine(key, hash_key((uint64_t)height | ((uint64_t)((uint32_t)turn & 3u) << 32) | ((uint64_t)(mirror ? 1u : 0u) << 34)));
            }
            return key;
        }

        bool _icon_rasterize(shapes::mask_t *mask, const shapes::figure_set_t &set, uint32_t index, uint32_t width, uint32_t height, rotation_t turn, bool mirror, uint32_t window_x,
                             uint32_t window_y, uint32_t level_x, uint32_t level_y, allocator_t *scratch, bool *refused, shapes::_shape_counts_t *counts)
        {
            shapes::figure_t figure = {};
            shapes::figure_init(&figure, scratch);
            if (!shapes::decode(&figure, set, index))
            {
                shapes::figure_free(&figure);
                return false;
            }
            // the box as unturned, which the outline is fitted into before it is mirrored and turned
            uint32_t turns = (uint32_t)turn & 3u;
            uint32_t unturned_width = turns & 1u ? height : width;
            uint32_t unturned_height = turns & 1u ? width : height;
            shapes::transform_t transform = shapes::fit(figure, unturned_width, unturned_height);
            float32_t w = (float32_t)unturned_width;
            float32_t h = (float32_t)unturned_height;
            if (mirror)
            {
                transform = shapes::transform_multiply(transform, {-1.0f, 0.0f, 0.0f, 1.0f, w, 0.0f}); // x -> w - x
            }
            // clockwise with y down, into the box as drawn: (x, y) -> (h - y, x), (w - x, h - y), (y, w - x)
            if (turns == 1u)
            {
                transform = shapes::transform_multiply(transform, {0.0f, 1.0f, -1.0f, 0.0f, h, 0.0f});
            }
            else if (turns == 2u)
            {
                transform = shapes::transform_multiply(transform, {-1.0f, 0.0f, 0.0f, -1.0f, w, h});
            }
            else if (turns == 3u)
            {
                transform = shapes::transform_multiply(transform, {0.0f, -1.0f, 1.0f, 0.0f, 0.0f, w});
            }
            if (level_x || level_y)
            {
                transform = shapes::transform_multiply(transform, shapes::transform_scale({ldexpf(1.0f, -(int32_t)level_x), ldexpf(1.0f, -(int32_t)level_y)}));
            }
            if (window_x || window_y)
            {
                transform = shapes::transform_multiply(transform, shapes::transform_translate({-(float32_t)window_x, -(float32_t)window_y}));
            }
            bool rasterized = shapes::_rasterize_window(mask, figure, transform, scratch, counts, true);
            shapes::figure_free(&figure);
            if (refused)
            {
                *refused = !rasterized; // the figure decoded whole: a rasterise that fails was refused its room
            }
            return rasterized;
        }

        bool icon_quad(context_t context, const shapes::figure_set_t &set, uint32_t index, float32_t pixel_size, vector2_t position, glyph_quad_t *quad)
        {
            *quad = {};
            quad->page = NO_PAGE;
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: icon_quad: invalid context");
                return false;
            }
            if (index >= set.count)
            {
                set_error("text: icon_quad: icon %u is not in the set (%u icons)", index, set.count);
                return false;
            }
            uint32_t pixels = (uint32_t)ceilf(pixel_size - 0.001f);
            if (pixels == 0)
            {
                return false;
            }
            uint64_t key = _icon_key(set, index, pixels, pixels, rotation_t::none, false);
            lock(state->mutex);
            const uint32_t *existing = map_get(&state->keys, key);
            uint32_t entry_index = existing ? *existing : NO_ENTRY;
            if (entry_index == NO_ENTRY)
            {
                allocator_t *scratch = allocator_temporary();
                shapes::mask_t mask = {};
                bool rasterized = shapes::mask_init(&mask, scratch, pixels, pixels) && _icon_rasterize(&mask, set, index, pixels, pixels, rotation_t::none, false, 0, 0, 0, 0, scratch);
                if (rasterized)
                {
                    entry_index = _atlas_place(state, pixels, pixels, mask.coverage);
                    if (entry_index != NO_ENTRY)
                    {
                        state->entries.data[entry_index].key = key;
                        map_set(&state->keys, key, entry_index); // a cache: refused, the entry stays unkeyed
                    }
                }
                shapes::mask_free(&mask);
                if (entry_index == NO_ENTRY)
                {
                    unlock(state->mutex);
                    return false;
                }
            }
            _atlas_touch(state, entry_index);
            const _entry_t &entry = state->entries.data[entry_index];
            quad->rectangle = {floorf(position.x + 0.5f), floorf(position.y + 0.5f), (float32_t)pixels, (float32_t)pixels};
            bool drawn = entry.page != NO_PAGE;
            if (drawn)
            {
                _set_uv(state, entry, quad);
            }
            unlock(state->mutex);
            return drawn;
        }
    } // namespace text
} // namespace pyco
