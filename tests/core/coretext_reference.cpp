// tests/core/coretext_reference.cpp - what CoreText itself answers about a face, for the system face's case
// to hold pyco base's answers to. A file of its own because <CoreText/CoreText.h> brings mach's global
// `thread_t` and `semaphore_t` in beside pyco base's: run_tests.cpp includes none of it and asks through the plain
// declarations at its top. macOS only; built with both pyco-base-tests and pyco-base-case.

#include <CoreText/CoreText.h>
#include <stdint.h>

// The glyph `name` maps `codepoint` to, 0 for none, and its advance at 16 px.
uint32_t _coretext_glyph(const char *name, uint32_t codepoint, float *advance)
{
    CFStringRef font_name = CFStringCreateWithCString(kCFAllocatorDefault, name, kCFStringEncodingUTF8);
    CTFontRef font = CTFontCreateWithName(font_name, 16.0, nullptr);
    UniChar characters[2] = {};
    CFIndex length = 1;
    if (codepoint >= 0x10000)
    {
        characters[0] = (UniChar)(0xD800 + ((codepoint - 0x10000) >> 10));
        characters[1] = (UniChar)(0xDC00 + ((codepoint - 0x10000) & 0x3FF));
        length = 2;
    }
    else
    {
        characters[0] = (UniChar)codepoint;
    }
    CGGlyph glyphs[2] = {};
    uint32_t glyph = CTFontGetGlyphsForCharacters(font, characters, glyphs, length) ? (uint32_t)glyphs[0] : 0;
    CGSize size = {};
    if (glyph)
    {
        CTFontGetAdvancesForGlyphs(font, kCTFontOrientationHorizontal, glyphs, &size, 1);
    }
    *advance = (float)size.width;
    CFRelease(font);
    CFRelease(font_name);
    return glyph;
}

// `name`'s vertical metrics at 16 px: ascent, descent (positive, below), leading, cap height, x height.
void _coretext_metrics(const char *name, float metrics[5])
{
    CFStringRef font_name = CFStringCreateWithCString(kCFAllocatorDefault, name, kCFStringEncodingUTF8);
    CTFontRef font = CTFontCreateWithName(font_name, 16.0, nullptr);
    metrics[0] = (float)CTFontGetAscent(font);
    metrics[1] = (float)CTFontGetDescent(font);
    metrics[2] = (float)CTFontGetLeading(font);
    metrics[3] = (float)CTFontGetCapHeight(font);
    metrics[4] = (float)CTFontGetXHeight(font);
    CFRelease(font);
    CFRelease(font_name);
}

// The PostScript name of the face CoreText falls back to for `codepoint` (in the BMP) after `name`, into `out`.
bool _coretext_fallback(const char *name, uint32_t codepoint, char *out, uint32_t capacity)
{
    CFStringRef font_name = CFStringCreateWithCString(kCFAllocatorDefault, name, kCFStringEncodingUTF8);
    CTFontRef font = CTFontCreateWithName(font_name, 16.0, nullptr);
    UniChar character = (UniChar)codepoint;
    CFStringRef text = CFStringCreateWithCharacters(kCFAllocatorDefault, &character, 1);
    CTFontRef cascade = CTFontCreateForString(font, text, CFRangeMake(0, 1));
    CFStringRef cascade_name = CTFontCopyPostScriptName(cascade);
    bool written = CFStringGetCString(cascade_name, out, capacity, kCFStringEncodingUTF8);
    CFRelease(cascade_name);
    CFRelease(cascade);
    CFRelease(text);
    CFRelease(font);
    CFRelease(font_name);
    return written;
}
