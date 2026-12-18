// tests/core/stb_reference.cpp - what stb_truetype itself answers about a font file, for the font tables' case
// to hold pyco base's own readers to: stb is the oracle for the cmap, the advances, the glyph count and the
// vertical metrics of every vendored font. The library compiles stb static inside text/face.cpp, so the suites have a
// copy of their own here, and run_tests.cpp asks through the plain declarations at its top. Built with both
// pyco-base-tests and pyco-base-case.

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <stb_truetype.h>
#include <stdint.h>
#include <string.h>

// The caller's storage for one opened font: run_tests.cpp declares the same struct.
struct _stb_font_t
{
    alignas(8) uint8_t storage[256];
};
static_assert(sizeof(stbtt_fontinfo) <= sizeof(_stb_font_t::storage), "an stbtt_fontinfo fits the caller's storage");

static const stbtt_fontinfo *_stb_info(const _stb_font_t *font) { return (const stbtt_fontinfo *)font->storage; }

// The face `collection_index` of the file, opened by stb; false where stb refuses it.
bool _stb_open(_stb_font_t *font, const uint8_t *data, uint32_t collection_index)
{
    memset(font, 0, sizeof(*font));
    int32_t offset = stbtt_GetFontOffsetForIndex(data, (int32_t)collection_index);
    return offset >= 0 && stbtt_InitFont((stbtt_fontinfo *)font->storage, data, offset) != 0;
}

uint32_t _stb_glyph(const _stb_font_t *font, uint32_t codepoint) { return (uint32_t)stbtt_FindGlyphIndex(_stb_info(font), (int32_t)codepoint); }

uint32_t _stb_glyph_count(const _stb_font_t *font) { return (uint32_t)_stb_info(font)->numGlyphs; }

void _stb_glyph_metrics(const _stb_font_t *font, uint32_t glyph, int32_t *advance, int32_t *bearing)
{
    int advance_value = 0;
    int bearing_value = 0;
    stbtt_GetGlyphHMetrics(_stb_info(font), (int32_t)glyph, &advance_value, &bearing_value);
    *advance = advance_value;
    *bearing = bearing_value;
}

void _stb_vertical_metrics(const _stb_font_t *font, int32_t *ascent, int32_t *descent, int32_t *line_gap)
{
    int ascent_value = 0;
    int descent_value = 0;
    int gap_value = 0;
    stbtt_GetFontVMetrics(_stb_info(font), &ascent_value, &descent_value, &gap_value);
    *ascent = ascent_value;
    *descent = descent_value;
    *line_gap = gap_value;
}
