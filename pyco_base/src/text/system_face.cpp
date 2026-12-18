// system_face.cpp - the system's faces and its cascade, read through the platform's text
// system. On macOS that is CoreText, which reads what a font file parser here cannot: PingFang's `hvgl` outlines, and
// the AAT tables. A face is made once at its units per em, so every length CoreText answers is in font units, as a font
// file's tables are; face.cpp scales it, fills its outlines with `shapes` and keeps its cmap and advances as it does a
// loaded face's. CoreText's font objects are immutable and its functions safe from any thread so long as nothing shared
// is mutated (Apple's Core Text Programming Guide), which every call here keeps: a face is read, never changed.
//
// **The cascade** - the face the system shows a codepoint in - is the platform's own: CoreText's cascade list for a base
// font and the languages on macOS; fontconfig's sorted list for a family and the languages on Linux, Chromium's shape
// (`ui/gfx/font_fallback_linux.cc`); DirectWrite's system fallback on Windows. The Linux and Windows halves are written
// and read, not compiled: no build here compiles them, and the pick over fontconfig's list is cascade.cpp's, compiled
// and cased everywhere. Their answers are files, loaded as font files are; a system face by its name is macOS's alone.

#include "internal.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <CoreText/CoreText.h>
#elif defined(__linux__)
#include <fontconfig/fontconfig.h>
#elif defined(_WIN32)
#include <stddef.h>
#include <windows.h>
#include <dwrite_2.h>
#endif

namespace pyco
{
    namespace text
    {
#if defined(__APPLE__)
        // CoreText's metric in a face's units, rounded as `lround` rounds - half away from zero - through the pixel boundary:
        // `round`, then `float_to_integer` into int32; every metric CoreText answers is the integer it was, a NaN 0
        static int32_t _units(CGFloat value)
        {
            int64_t units = 0;
            float_to_integer(round((float64_t)value), INT32_MIN, INT32_MAX, &units);
            return (int32_t)units;
        }

        // A codepoint as CoreText takes it: UTF-16, two halves past the BMP. 0 for what is not a character.
        static CFIndex _utf16(uint32_t codepoint, UniChar characters[2])
        {
            if (codepoint > 0x10ffffu || (codepoint >= 0xd800u && codepoint <= 0xdfffu))
            {
                return 0;
            }
            if (codepoint >= 0x10000u)
            {
                characters[0] = (UniChar)(0xd800u + ((codepoint - 0x10000u) >> 10));
                characters[1] = (UniChar)(0xdc00u + ((codepoint - 0x10000u) & 0x3ffu));
                return 2;
            }
            characters[0] = (UniChar)codepoint;
            return 1;
        }

        static void _name_of(CTFontRef font, char *out, uint32_t capacity)
        {
            out[0] = 0;
            CFStringRef name = CTFontCopyPostScriptName(font);
            if (name)
            {
                CFStringGetCString(name, out, capacity, kCFStringEncodingUTF8);
                CFRelease(name);
            }
        }

        bool _system_open(allocator_t *allocator, const char *postscript_name, _system_face_t *out)
        {
            *out = {};
            CFStringRef name = CFStringCreateWithCString(kCFAllocatorDefault, postscript_name, kCFStringEncodingUTF8);
            if (!name)
            {
                set_error("text: system_face: the name is not UTF-8");
                return false;
            }
            // **Asked for a name it has no face of, CoreText answers with a face of its own choosing** - so the answer's
            // name is compared with the one asked, and a stand-in is refused rather than handed back as what was asked.
            CTFontRef asked = CTFontCreateWithName(name, 12.0, nullptr);
            CFStringRef answered = asked ? CTFontCopyPostScriptName(asked) : nullptr;
            bool found = answered && CFStringCompare(name, answered, 0) == kCFCompareEqualTo;
            if (answered)
            {
                CFRelease(answered);
            }
            CFRelease(name);
            if (!found)
            {
                if (asked)
                {
                    CFRelease(asked);
                }
                set_error("text: system_face: the system has no face named \"%s\"", postscript_name);
                return false;
            }
            bool opened = _system_open_font(allocator, (void *)asked, out);
            CFRelease(asked);
            return opened;
        }

        bool _system_open_font(allocator_t *allocator, void *platform_font, _system_face_t *out)
        {
            *out = {};
            CTFontRef source = (CTFontRef)platform_font;
            uint32_t units_per_em = CTFontGetUnitsPerEm(source);
            if (units_per_em == 0)
            {
                units_per_em = 1000;
            }
            // Made again at its em, **its variation pinned**: a variable face's instance (PingFang's Semibold, the UI
            // font's optical size) is the one the cascade answered with, and a font made at another size would otherwise
            // take the instance that size names.
            CFDictionaryRef variation = CTFontCopyVariation(source);
            CTFontDescriptorRef pinned = nullptr;
            if (variation)
            {
                CFDictionaryRef attributes = CFDictionaryCreate(kCFAllocatorDefault, (const void **)&kCTFontVariationAttribute, (const void **)&variation, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                pinned = CTFontDescriptorCreateWithAttributes(attributes);
                CFRelease(attributes);
                CFRelease(variation);
            }
            CTFontRef font = CTFontCreateCopyWithAttributes(source, (CGFloat)units_per_em, nullptr, pinned);
            if (pinned)
            {
                CFRelease(pinned);
            }
            if (!font)
            {
                set_error("text: a system face could not be opened at its em");
                return false;
            }
            out->font = (void *)font;
            out->glyph_count = (uint32_t)CTFontGetGlyphCount(font);
            out->units_per_em = (int32_t)units_per_em;
            out->ascent = _units(CTFontGetAscent(font));
            out->descent = -_units(CTFontGetDescent(font)); // CoreText says how far below, positive; a font's tables say it negative
            out->line_gap = _units(CTFontGetLeading(font));
            out->cap_height = _units(CTFontGetCapHeight(font));
            out->x_height = _units(CTFontGetXHeight(font));
            out->underline_position = -_units(CTFontGetUnderlinePosition(font)); // CoreText says it above the baseline, negative below
            out->underline_thickness = _units(CTFontGetUnderlineThickness(font));
            CTFontSymbolicTraits traits = CTFontGetSymbolicTraits(font);
            out->fixed_pitch = (traits & kCTFontTraitMonoSpace) != 0;
            out->color = (traits & kCTFontTraitColorGlyphs) != 0;
            _name_of(font, out->postscript_name, sizeof(out->postscript_name));
            CFDataRef gpos = CTFontCopyTable(font, kCTFontTableGPOS, kCTFontTableOptionNoOptions);
            if (gpos)
            {
                CFIndex length = CFDataGetLength(gpos);
                if (length > 0 && (uint64_t)length < UINT32_MAX)
                {
                    out->gpos = (uint8_t *)allocate(allocator, (size_t)length, 1);
                    if (!out->gpos)
                    {
                        CFRelease(gpos);
                        CFRelease(font);
                        *out = {};
                        out->refused = true;
                        set_error("text: the room for a system face's GPOS table (%ld bytes) was refused", (long)length);
                        return false; // the face's load is refused with it, its font let go
                    }
                    memcpy(out->gpos, CFDataGetBytePtr(gpos), (size_t)length);
                    out->gpos_size = (uint32_t)length;
                }
                CFRelease(gpos);
            }
            return true;
        }

        void _system_release(void *font) { CFRelease((CTFontRef)font); }

        uint32_t _system_glyph(void *font, uint32_t codepoint)
        {
            UniChar characters[2] = {};
            CFIndex length = _utf16(codepoint, characters);
            CGGlyph glyphs[2] = {};
            return length && CTFontGetGlyphsForCharacters((CTFontRef)font, characters, glyphs, length) ? (uint32_t)glyphs[0] : 0; // not a character: no face maps it
        }

        bool _system_advances(void *font, uint32_t glyph_count, int32_t *advances)
        {
            if (glyph_count == 0)
            {
                return true;
            }
            allocator_t *scratch = allocator_temporary();
            CGGlyph *glyphs = (CGGlyph *)allocate(scratch, sizeof(CGGlyph) * glyph_count, alignof(CGGlyph)); // written whole below
            CGSize *sizes = (CGSize *)allocate(scratch, sizeof(CGSize) * glyph_count, alignof(CGSize));      // CoreText's to write
            if (!glyphs || !sizes)
            {
                return false; // refused: the face's load is refused with it
            }
            for (uint32_t glyph = 0; glyph < glyph_count; glyph++)
            {
                glyphs[glyph] = (CGGlyph)glyph;
            }
            CTFontGetAdvancesForGlyphs((CTFontRef)font, kCTFontOrientationHorizontal, glyphs, sizes, (CFIndex)glyph_count);
            for (uint32_t glyph = 0; glyph < glyph_count; glyph++)
            {
                advances[glyph] = _units(sizes[glyph].width);
            }
            return true;
        }

        // A glyph's bounds are its outline decoded - about 15 us a glyph of PingFang's - so they are asked a block at a
        // time, never for the whole face.
        void _system_inked(void *font, uint32_t first, uint32_t count, uint8_t *inked)
        {
            CGGlyph glyphs[CMAP_BLOCK];
            CGRect bounds[CMAP_BLOCK];
            PYCO_ASSERT(count <= CMAP_BLOCK);
            for (uint32_t index = 0; index < count; index++)
            {
                glyphs[index] = (CGGlyph)(first + index);
            }
            CTFontGetBoundingRectsForGlyphs((CTFontRef)font, kCTFontOrientationHorizontal, glyphs, bounds, (CFIndex)count);
            for (uint32_t index = 0; index < count; index++)
            {
                inked[index] = bounds[index].size.width > 0.0 && bounds[index].size.height > 0.0 ? 1 : 0;
            }
        }

        // CoreText's path, element by element, in shapes' order: a quadratic's control then its end, a cubic's two
        // controls then its end. Its close element is not carried: face.cpp closes every subpath at the next move and
        // at the end, as it must for stb's, which never says close - so a close here would be a second copy of that rule.
        struct _path_reading_t
        {
            list_t<_outline_element_t> *elements;
            bool refused; // a push refused: the outline is no outline, never one missing an element
        };

        static void _path_element(void *user_data, const CGPathElement *element)
        {
            _path_reading_t *reading = (_path_reading_t *)user_data;
            _outline_element_t out = {};
            uint32_t points = 0;
            switch (element->type)
            {
            case kCGPathElementMoveToPoint:
                out.command = _outline_command_t::move;
                points = 1;
                break;
            case kCGPathElementAddLineToPoint:
                out.command = _outline_command_t::line;
                points = 1;
                break;
            case kCGPathElementAddQuadCurveToPoint:
                out.command = _outline_command_t::quadratic;
                points = 2;
                break;
            case kCGPathElementAddCurveToPoint:
                out.command = _outline_command_t::cubic;
                points = 3;
                break;
            case kCGPathElementCloseSubpath:
                return; // closed by the next move, or the end
            }
            for (uint32_t point = 0; point < points; point++)
            {
                out.x[point] = (float32_t)element->points[point].x;
                out.y[point] = (float32_t)element->points[point].y;
            }
            reading->refused = reading->refused || !list_push(reading->elements, out);
        }

        bool _system_outline(void *font, uint32_t glyph, list_t<_outline_element_t> *elements)
        {
            CGPathRef path = CTFontCreatePathForGlyph((CTFontRef)font, (CGGlyph)glyph, nullptr);
            if (!path)
            {
                return true; // a glyph without an outline: a space, or a color glyph's image
            }
            _path_reading_t reading = {elements, false};
            CGPathApply(path, &reading, _path_element);
            CGPathRelease(path);
            return !reading.refused;
        }

        // **A sequence shaped by CoreText**: Apple's emoji sequences are in AAT `morx`, which pyco base
        // does not read, so a CTLine of the cluster in this face says what it makes of it - one run in this same face
        // holding one glyph (morx's deletions, glyph 0xFFFF, not counted) is the sequence's glyph; anything else, none.
        // Made and used by this thread alone.
        uint32_t _system_sequence_glyph(void *font, const uint32_t *codepoints, uint32_t count)
        {
            UniChar characters[2 * SEQUENCE_CODEPOINTS_MAXIMUM];
            CFIndex length = 0;
            for (uint32_t index = 0; index < count && index < SEQUENCE_CODEPOINTS_MAXIMUM; index++)
            {
                length += _utf16(codepoints[index], characters + length);
            }
            CFStringRef string = length ? CFStringCreateWithCharacters(kCFAllocatorDefault, characters, length) : nullptr;
            if (!string)
            {
                return 0;
            }
            CFDictionaryRef attributes = CFDictionaryCreate(kCFAllocatorDefault, (const void **)&kCTFontAttributeName, (const void **)&font, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFAttributedStringRef attributed = CFAttributedStringCreate(kCFAllocatorDefault, string, attributes);
            CTLineRef line = attributed ? CTLineCreateWithAttributedString(attributed) : nullptr;
            uint32_t glyph = 0;
            CFArrayRef runs = line ? CTLineGetGlyphRuns(line) : nullptr;
            if (runs && CFArrayGetCount(runs) == 1)
            {
                CTRunRef run = (CTRunRef)CFArrayGetValueAtIndex(runs, 0);
                CTFontRef run_font = (CTFontRef)CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
                char run_name[128] = {};
                char face_name[128] = {};
                if (run_font)
                {
                    _name_of(run_font, run_name, sizeof(run_name));
                }
                _name_of((CTFontRef)font, face_name, sizeof(face_name));
                CFIndex glyph_count = CTRunGetGlyphCount(run);
                CGGlyph glyphs[2 * SEQUENCE_CODEPOINTS_MAXIMUM] = {};
                if (run_font && strcmp(run_name, face_name) == 0 && glyph_count > 0 && glyph_count <= (CFIndex)PYCO_COUNT_OF(glyphs))
                {
                    CTRunGetGlyphs(run, CFRangeMake(0, glyph_count), glyphs);
                    uint32_t kept = 0;
                    for (CFIndex index = 0; index < glyph_count; index++)
                    {
                        if (glyphs[index] != 0xffff)
                        {
                            glyph = glyphs[index];
                            kept++;
                        }
                    }
                    glyph = kept == 1 ? glyph : 0;
                }
            }
            if (line)
            {
                CFRelease(line);
            }
            if (attributed)
            {
                CFRelease(attributed);
            }
            CFRelease(attributes);
            CFRelease(string);
            return glyph;
        }

        bool _system_table_read(void *font, uint32_t tag, void (*reader)(void *user_data, const _font_bytes_t &table), void *user_data)
        {
            CFDataRef data = CTFontCopyTable((CTFontRef)font, (CTFontTableTag)tag, kCTFontTableOptionNoOptions);
            if (!data)
            {
                return false;
            }
            CFIndex length = CFDataGetLength(data);
            bool lent = length > 0 && (uint64_t)length <= UINT32_MAX;
            if (lent)
            {
                reader(user_data, {CFDataGetBytePtr(data), (uint32_t)length}); // CoreText's own bytes, released below
            }
            CFRelease(data);
            return lent;
        }

        // CoreText's own drawing of a glyph - a color one's art, which no path holds - at a size, into a canvas the caller
        // owns: a bitmap context made, drawn and released here, so one thread's from start to end.
        // Premultiplied, as the atlas's color pages are. CoreGraphics counts rows up from the bottom; the
        // pen is given as the rest of pyco base gives it, from the top-left.
        void _system_draw_glyph(void *font, uint32_t glyph, float32_t pixel_size, uint8_t *rgba, uint32_t width, uint32_t height, float32_t pen_x, float32_t baseline_y)
        {
            CTFontRef sized = CTFontCreateCopyWithAttributes((CTFontRef)font, (CGFloat)pixel_size, nullptr, nullptr);
            CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
            CGContextRef context = space ? CGBitmapContextCreate(rgba, width, height, 8, (size_t)width * 4, space, kCGImageAlphaPremultipliedLast) : nullptr;
            if (sized && context)
            {
                CGGlyph glyphs[1] = {(CGGlyph)glyph};
                CGPoint position = {(CGFloat)pen_x, (CGFloat)height - (CGFloat)baseline_y};
                CTFontDrawGlyphs(sized, glyphs, &position, 1, context);
            }
            if (context)
            {
                CGContextRelease(context);
            }
            if (space)
            {
                CGColorSpaceRelease(space);
            }
            if (sized)
            {
                CFRelease(sized);
            }
        }

        // ---- the cascade (macOS) -------------------------------------------------------------------------------------

        // The base at the traits asked - an app's file face stands in as the system's UI font, or its fixed-pitch font
        // when the file is monospaced, since CoreText holds no face it did not open, and the base changes the answer
        // (.SFHebrew under the UI font, Courier New under Menlo) - carrying the cascade list CoreText keeps for it under
        // the languages, which picks the Han form (`ja` Hiragino, `zh-Hans` PingFang SC).
        void *_system_cascade_create(allocator_t *allocator, void *base_font, bool monospace, bool bold, bool italic, const char *family, const char *languages)
        {
            PYCO_UNUSED(allocator); // the cascade is CoreText's object: nothing of it is ours to allocate
            PYCO_UNUSED(family);    // fontconfig's and DirectWrite's question; CoreText is asked by the base font itself
            CTFontRef base = base_font ? (CTFontRef)CFRetain((CTFontRef)base_font) : CTFontCreateUIFontForLanguage(monospace ? kCTFontUIFontUserFixedPitch : kCTFontUIFontSystem, 0.0, nullptr);
            if (!base)
            {
                return nullptr;
            }
            CTFontSymbolicTraits wanted = (bold ? kCTFontTraitBold : 0) | (italic ? kCTFontTraitItalic : 0);
            if (wanted)
            {
                CTFontRef styled = CTFontCreateCopyWithSymbolicTraits(base, 0.0, nullptr, wanted, wanted);
                if (styled) // a base with no such style asks at its own, and what falls short is synthesised
                {
                    CFRelease(base);
                    base = styled;
                }
            }
            CFMutableArrayRef list = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
            const char *at = languages ? languages : "";
            while (*at)
            {
                const char *end = strchr(at, ',');
                size_t length = end ? (size_t)(end - at) : strlen(at);
                while (length && *at == ' ')
                {
                    at++;
                    length--;
                }
                while (length && at[length - 1] == ' ')
                {
                    length--;
                }
                if (length)
                {
                    CFStringRef language = CFStringCreateWithBytes(kCFAllocatorDefault, (const UInt8 *)at, (CFIndex)length, kCFStringEncodingUTF8, false);
                    if (language)
                    {
                        CFArrayAppendValue(list, language);
                        CFRelease(language);
                    }
                }
                at = end ? end + 1 : at + strlen(at);
            }
            CFArrayRef cascade = CTFontCopyDefaultCascadeListForLanguages(base, list);
            CFRelease(list);
            if (!cascade)
            {
                return (void *)base;
            }
            CFDictionaryRef attributes = CFDictionaryCreate(kCFAllocatorDefault, (const void **)&kCTFontCascadeListAttribute, (const void **)&cascade, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CTFontDescriptorRef descriptor = CTFontDescriptorCreateWithAttributes(attributes);
            CTFontRef carrying = CTFontCreateCopyWithAttributes(base, 0.0, nullptr, descriptor);
            CFRelease(descriptor);
            CFRelease(attributes);
            CFRelease(cascade);
            if (!carrying)
            {
                return (void *)base;
            }
            CFRelease(base);
            return (void *)carrying;
        }

        void _system_cascade_release(allocator_t *allocator, void *cascade)
        {
            PYCO_UNUSED(allocator); // CoreText's object, as made above
            CFRelease((CTFontRef)cascade);
        }

        // The face CoreText falls back to for the codepoint under the cascade. LastResort - the face that draws a box for
        // anything, and maps every codepoint to do it - is no answer; every other face it answers with maps the codepoint
        // (and one that did not would draw the box all the same: cascade.cpp asks the answer's cmap). A presentation is asked as
        // its selector after the codepoint; CoreText ignores VS15 where it has no text glyph, which is answered by
        // walking the cascade list itself.
        bool _system_cascade_answer(allocator_t *allocator, void *cascade, uint32_t codepoint, _presentation_t presentation, _cascade_answer_t *answer)
        {
            PYCO_UNUSED(allocator); // the answer is a CoreText font, released by _system_answer_release
            *answer = {};
            UniChar characters[3] = {};
            CFIndex length = _utf16(codepoint, characters);
            if (!length)
            {
                return false;
            }
            if (presentation != _presentation_t::unspecified)
            {
                characters[length++] = presentation == _presentation_t::text ? 0xfe0e : 0xfe0f;
            }
            CFStringRef text = CFStringCreateWithCharacters(kCFAllocatorDefault, characters, length);
            CTFontRef found = CTFontCreateForString((CTFontRef)cascade, text, CFRangeMake(0, length));
            CFRelease(text);
            if (!found)
            {
                return false;
            }
            _name_of(found, answer->identity, sizeof(answer->identity));
            if (strcmp(answer->identity, "LastResort") == 0)
            {
                CFRelease(found);
                answer->identity[0] = 0;
                return false;
            }
            CTFontSymbolicTraits traits = CTFontGetSymbolicTraits(found);
            if (presentation == _presentation_t::text && (traits & kCTFontTraitColorGlyphs) != 0)
            {
                // **Text presentation, walked ourselves**: CoreText answers a VS15 with its color face
                // where it has no text glyph, so the cascade list is read in its order for the first face that is not
                // color and maps the codepoint itself (Blink does the same and takes Apple Symbols). None: no answer,
                // and the caller draws the color glyph rather than the box.
                CFRelease(found);
                found = nullptr;
                answer->identity[0] = 0;
                CFIndex plain = _utf16(codepoint, characters);
                CFArrayRef list = (CFArrayRef)CTFontCopyAttribute((CTFontRef)cascade, kCTFontCascadeListAttribute);
                for (CFIndex index = 0; list && index < CFArrayGetCount(list) && !found; index++)
                {
                    CTFontRef candidate = CTFontCreateWithFontDescriptor((CTFontDescriptorRef)CFArrayGetValueAtIndex(list, index), 0.0, nullptr);
                    CGGlyph glyphs[2] = {};
                    if (candidate && (CTFontGetSymbolicTraits(candidate) & kCTFontTraitColorGlyphs) == 0 && CTFontGetGlyphsForCharacters(candidate, characters, glyphs, plain) && glyphs[0])
                    {
                        found = candidate;
                    }
                    else if (candidate)
                    {
                        CFRelease(candidate);
                    }
                }
                if (list)
                {
                    CFRelease(list);
                }
                if (!found)
                {
                    return false;
                }
                _name_of(found, answer->identity, sizeof(answer->identity));
                traits = CTFontGetSymbolicTraits(found);
            }
            answer->font = (void *)found;
            answer->bold = (traits & kCTFontTraitBold) != 0;
            answer->italic = (traits & kCTFontTraitItalic) != 0;
            return true;
        }

        void _system_answer_release(allocator_t *allocator, _cascade_answer_t *answer)
        {
            PYCO_UNUSED(allocator); // a CoreText font, never a path, on macOS
            if (answer->font)
            {
                CFRelease((CTFontRef)answer->font);
                answer->font = nullptr;
            }
        }

        // macOS's preferred languages, in the person's order, as BCP 47 tags ("en-US", "ja-JP").
        uint32_t _system_languages(char *out, uint32_t capacity)
        {
            out[0] = 0;
            uint32_t length = 0;
            CFArrayRef preferred = CFLocaleCopyPreferredLanguages();
            if (!preferred)
            {
                return 0;
            }
            for (CFIndex index = 0; index < CFArrayGetCount(preferred); index++)
            {
                char tag[64] = {};
                if (!CFStringGetCString((CFStringRef)CFArrayGetValueAtIndex(preferred, index), tag, sizeof(tag), kCFStringEncodingUTF8))
                {
                    continue;
                }
                uint32_t tag_length = (uint32_t)strlen(tag);
                if (length + tag_length + 2 > capacity)
                {
                    break;
                }
                if (length)
                {
                    out[length++] = ',';
                }
                memcpy(out + length, tag, tag_length + 1);
                length += tag_length;
            }
            CFRelease(preferred);
            return length;
        }
#else
        // **A system face by its name is macOS's alone**: elsewhere the cascade's answers are files, which face.cpp loads
        // as font files are, and none of these is ever reached.
        bool _system_open(allocator_t *allocator, const char *postscript_name, _system_face_t *out)
        {
            PYCO_UNUSED(allocator);
            *out = {};
            set_error("text: system_face: \"%s\": a system face by its name is read on macOS alone; the system's cascade loads faces here as files", postscript_name);
            return false;
        }

        bool _system_open_font(allocator_t *allocator, void *platform_font, _system_face_t *out)
        {
            PYCO_UNUSED(allocator);
            PYCO_UNUSED(platform_font);
            *out = {};
            return false;
        }

        void _system_release(void *font) { PYCO_UNUSED(font); }

        uint32_t _system_glyph(void *font, uint32_t codepoint)
        {
            PYCO_UNUSED(font);
            PYCO_UNUSED(codepoint);
            return 0;
        }

        bool _system_advances(void *font, uint32_t glyph_count, int32_t *advances)
        {
            PYCO_UNUSED(font);
            PYCO_UNUSED(glyph_count);
            PYCO_UNUSED(advances);
            return true;
        }

        void _system_inked(void *font, uint32_t first, uint32_t count, uint8_t *inked)
        {
            PYCO_UNUSED(font);
            PYCO_UNUSED(first);
            PYCO_UNUSED(count);
            PYCO_UNUSED(inked);
        }

        bool _system_outline(void *font, uint32_t glyph, list_t<_outline_element_t> *elements)
        {
            PYCO_UNUSED(font);
            PYCO_UNUSED(glyph);
            PYCO_UNUSED(elements);
            return true;
        }

        uint32_t _system_sequence_glyph(void *font, const uint32_t *codepoints, uint32_t count)
        {
            PYCO_UNUSED(font);
            PYCO_UNUSED(codepoints);
            PYCO_UNUSED(count);
            return 0;
        }

        bool _system_table_read(void *font, uint32_t tag, void (*reader)(void *user_data, const _font_bytes_t &table), void *user_data)
        {
            PYCO_UNUSED(font);
            PYCO_UNUSED(tag);
            PYCO_UNUSED(reader);
            PYCO_UNUSED(user_data);
            return false;
        }

        void _system_draw_glyph(void *font, uint32_t glyph, float32_t pixel_size, uint8_t *rgba, uint32_t width, uint32_t height, float32_t pen_x, float32_t baseline_y)
        {
            PYCO_UNUSED(font);
            PYCO_UNUSED(glyph);
            PYCO_UNUSED(pixel_size);
            PYCO_UNUSED(rgba);
            PYCO_UNUSED(width);
            PYCO_UNUSED(height);
            PYCO_UNUSED(pen_x);
            PYCO_UNUSED(baseline_y);
        }

        void _system_answer_release(allocator_t *allocator, _cascade_answer_t *answer)
        {
            if (answer->path)
            {
                free(allocator, answer->path, strlen(answer->path) + 1);
                answer->path = nullptr;
            }
        }

        static char *_copied_path(allocator_t *allocator, const char *path)
        {
            size_t length = strlen(path);
            char *copy = (char *)allocate(allocator, length + 1, 1); // written whole below
            memcpy(copy, path, length + 1);
            return copy;
        }
#if defined(__linux__)
        // ---- the cascade (Linux: fontconfig) - written and read, not compiled ------------------------------------------
        // Chromium's shape: one FcFontSort per family, languages and traits, after both substitutions (fontconfig's own
        // rule: "should be called only after FcConfigSubstitute and FcDefaultSubstitute"), its list cached - file, face,
        // charset, color, weight, slant - and a codepoint answered by the first whose charset holds it (cascade.cpp's
        // pick). Emoji presentation sorts again under `und-zsye`, which fontconfig's own configuration maps to color
        // faces (60-generic.conf); FC_COLOR is never set by hand.

        struct _fontconfig_entry_t
        {
            char *path;
            uint32_t index;
            FcCharSet *charset; // a copy of the font's, ours to destroy
        };
        struct _fontconfig_list_t
        {
            list_t<_fontconfig_entry_t> entries;
            list_t<_cascade_candidate_t> candidates;
        };
        struct _fontconfig_cascade_t
        {
            _fontconfig_list_t lists[2]; // [0] the languages; [1] emoji, under und-zsye
        };

        static void _fontconfig_sort(allocator_t *allocator, const char *family, bool monospace, bool bold, bool italic, const char *languages, bool emoji, _fontconfig_list_t *list)
        {
            list_init(&list->entries, allocator, 32);
            list_init(&list->candidates, allocator, 32);
            FcPattern *pattern = FcPatternCreate();
            FcPatternAddString(pattern, FC_FAMILY, (const FcChar8 *)(family && family[0] ? family : (monospace ? "monospace" : "sans-serif")));
            FcPatternAddBool(pattern, FC_SCALABLE, FcTrue);
            if (emoji)
            {
                FcPatternAddString(pattern, FC_LANG, (const FcChar8 *)"und-zsye");
            }
            const char *at = languages ? languages : "";
            while (*at)
            {
                const char *end = strchr(at, ',');
                size_t length = end ? (size_t)(end - at) : strlen(at);
                char language[64] = {};
                if (length && length < sizeof(language))
                {
                    memcpy(language, at, length);
                    FcPatternAddString(pattern, FC_LANG, (const FcChar8 *)language);
                }
                at = end ? end + 1 : at + strlen(at);
            }
            if (bold)
            {
                FcPatternAddInteger(pattern, FC_WEIGHT, FC_WEIGHT_BOLD);
            }
            if (italic)
            {
                FcPatternAddInteger(pattern, FC_SLANT, FC_SLANT_ITALIC);
            }
            FcConfigSubstitute(nullptr, pattern, FcMatchPattern);
            FcDefaultSubstitute(pattern);
            FcResult result = FcResultMatch;
            FcFontSet *fonts = FcFontSort(nullptr, pattern, FcTrue, nullptr, &result);
            for (int font_index = 0; fonts && font_index < fonts->nfont; font_index++)
            {
                FcPattern *font = fonts->fonts[font_index];
                FcChar8 *file = nullptr;
                FcCharSet *charset = nullptr;
                if (FcPatternGetString(font, FC_FILE, 0, &file) != FcResultMatch || FcPatternGetCharSet(font, FC_CHARSET, 0, &charset) != FcResultMatch)
                {
                    continue;
                }
                int face_index = 0;
                FcPatternGetInteger(font, FC_INDEX, 0, &face_index);
                FcBool color = FcFalse;
                FcPatternGetBool(font, FC_COLOR, 0, &color);
                int weight = FC_WEIGHT_REGULAR;
                FcPatternGetInteger(font, FC_WEIGHT, 0, &weight);
                int slant = FC_SLANT_ROMAN;
                FcPatternGetInteger(font, FC_SLANT, 0, &slant);
                list_push(&list->entries, {_copied_path(allocator, (const char *)file), (uint32_t)(face_index & 0xffff), FcCharSetCopy(charset)});
                list_push(&list->candidates, {color == FcTrue, weight >= FC_WEIGHT_BOLD, slant != FC_SLANT_ROMAN});
            }
            if (fonts)
            {
                FcFontSetDestroy(fonts);
            }
            FcPatternDestroy(pattern);
        }

        void *_system_cascade_create(allocator_t *allocator, void *base_font, bool monospace, bool bold, bool italic, const char *family, const char *languages)
        {
            PYCO_UNUSED(base_font); // a system face is macOS's alone: here the base is always a file face, asked by its family
            _fontconfig_cascade_t *cascade = allocate_struct<_fontconfig_cascade_t>(allocator);
            _fontconfig_sort(allocator, family, monospace, bold, italic, languages, false, &cascade->lists[0]);
            _fontconfig_sort(allocator, family, monospace, bold, italic, languages, true, &cascade->lists[1]);
            return cascade;
        }

        void _system_cascade_release(allocator_t *allocator, void *platform)
        {
            _fontconfig_cascade_t *cascade = (_fontconfig_cascade_t *)platform;
            for (_fontconfig_list_t &list : cascade->lists)
            {
                for (uint32_t index = 0; index < list.entries.length; index++)
                {
                    free(allocator, list.entries.data[index].path, strlen(list.entries.data[index].path) + 1);
                    FcCharSetDestroy(list.entries.data[index].charset);
                }
                list_free(&list.entries);
                list_free(&list.candidates);
            }
            free(allocator, cascade, sizeof(_fontconfig_cascade_t));
        }

        static bool _fontconfig_holds(void *user_data, uint32_t candidate, uint32_t codepoint)
        {
            const _fontconfig_list_t *list = (const _fontconfig_list_t *)user_data;
            return FcCharSetHasChar(list->entries.data[candidate].charset, codepoint) == FcTrue;
        }

        bool _system_cascade_answer(allocator_t *allocator, void *platform, uint32_t codepoint, _presentation_t presentation, _cascade_answer_t *answer)
        {
            *answer = {};
            _fontconfig_cascade_t *cascade = (_fontconfig_cascade_t *)platform;
            _fontconfig_list_t *list = &cascade->lists[presentation == _presentation_t::emoji ? 1 : 0];
            uint32_t found = _cascade_pick(list->candidates.data, list->candidates.length, codepoint, presentation, _fontconfig_holds, list);
            if (found == NO_ENTRY)
            {
                return false;
            }
            const _fontconfig_entry_t &entry = list->entries.data[found];
            answer->path = _copied_path(allocator, entry.path);
            answer->index = entry.index;
            answer->bold = list->candidates.data[found].bold;
            answer->italic = list->candidates.data[found].italic;
            snprintf(answer->identity, sizeof(answer->identity), "%s#%u", entry.path, entry.index);
            return true;
        }

        // LANGUAGE (a colon list), else LC_ALL, LC_MESSAGES, LANG: "ja_JP.UTF-8" is "ja-JP"; C and POSIX say nothing.
        uint32_t _system_languages(char *out, uint32_t capacity)
        {
            out[0] = 0;
            const char *names[] = {"LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG"};
            const char *value = nullptr;
            for (const char *name : names)
            {
                value = getenv(name);
                if (value && value[0])
                {
                    break;
                }
            }
            uint32_t length = 0;
            const char *at = value ? value : "";
            while (*at)
            {
                const char *end = strchr(at, ':');
                size_t token = end ? (size_t)(end - at) : strlen(at);
                size_t kept = strcspn(at, ".@:");
                kept = kept < token ? kept : token;
                bool says_nothing = (kept == 1 && at[0] == 'C') || (kept == 5 && strncmp(at, "POSIX", 5) == 0);
                if (kept && !says_nothing && length + kept + 2 <= capacity)
                {
                    if (length)
                    {
                        out[length++] = ',';
                    }
                    for (size_t index = 0; index < kept; index++)
                    {
                        out[length++] = at[index] == '_' ? '-' : at[index];
                    }
                    out[length] = 0;
                }
                at = end ? end + 1 : at + strlen(at);
            }
            return length;
        }
#elif defined(_WIN32)
        // ---- the cascade (Windows: DirectWrite) - written and read, not compiled ---------------------------------------
        // IDWriteFactory2::GetSystemFontFallback once, then IDWriteFontFallback::MapCharacters per codepoint, its text and
        // locale handed over through an IDWriteTextAnalysisSource. The mapped font's file through the local loader's
        // GetFilePathFromKey, its face by GetIndex; a null font is no answer. MapCharacters takes one locale: the first
        // of the languages.
        //
        // **The source is COM's binary layout, written by hand - never a class.** A COM interface pointer is a pointer to a
        // struct whose first member points to a table of function pointers in the interface's declared order, each
        // taking the interface pointer first under STDMETHODCALLTYPE: the `lpVtbl` shape every C binding of COM has. So
        // `_fallback_source_t` is a struct with that table at offset 0 (asserted), the table is one static array of
        // functions in IDWriteTextAnalysisSource's order - IUnknown's three, then the interface's five - and a pointer to
        // the struct is the interface pointer MapCharacters takes. No virtual function is declared anywhere in pyco base
        // for it. The source lives on its caller's stack for the one call, so AddRef and Release count nothing.

        struct _fallback_source_t;
        struct _fallback_source_table_t
        {
            HRESULT(STDMETHODCALLTYPE *query_interface)(IDWriteTextAnalysisSource *self, REFIID id, void **object);
            ULONG(STDMETHODCALLTYPE *add_reference)(IDWriteTextAnalysisSource *self);
            ULONG(STDMETHODCALLTYPE *release)(IDWriteTextAnalysisSource *self);
            HRESULT(STDMETHODCALLTYPE *get_text_at_position)(IDWriteTextAnalysisSource *self, UINT32 position, const WCHAR **text, UINT32 *length);
            HRESULT(STDMETHODCALLTYPE *get_text_before_position)(IDWriteTextAnalysisSource *self, UINT32 position, const WCHAR **text, UINT32 *length);
            DWRITE_READING_DIRECTION(STDMETHODCALLTYPE *get_paragraph_reading_direction)(IDWriteTextAnalysisSource *self);
            HRESULT(STDMETHODCALLTYPE *get_locale_name)(IDWriteTextAnalysisSource *self, UINT32 position, UINT32 *length, const WCHAR **locale);
            HRESULT(STDMETHODCALLTYPE *get_number_substitution)(IDWriteTextAnalysisSource *self, UINT32 position, UINT32 *length, IDWriteNumberSubstitution **numbers);
        };

        struct _fallback_source_t
        {
            const _fallback_source_table_t *table; // at offset 0: what makes a pointer to this an interface pointer
            const wchar_t *text;
            UINT32 length;
            const wchar_t *locale;
        };
        static_assert(offsetof(_fallback_source_t, table) == 0, "COM's layout: the function table is the first member");

        static _fallback_source_t *_source_of(IDWriteTextAnalysisSource *self) { return (_fallback_source_t *)self; }

        static HRESULT STDMETHODCALLTYPE _source_query_interface(IDWriteTextAnalysisSource *self, REFIID id, void **object)
        {
            if (id == __uuidof(IDWriteTextAnalysisSource) || id == __uuidof(IUnknown))
            {
                *object = self;
                return S_OK;
            }
            *object = nullptr;
            return E_NOINTERFACE;
        }

        // On the caller's stack for the one call: nothing to count.
        static ULONG STDMETHODCALLTYPE _source_add_reference(IDWriteTextAnalysisSource *self)
        {
            PYCO_UNUSED(self);
            return 1;
        }

        static ULONG STDMETHODCALLTYPE _source_release(IDWriteTextAnalysisSource *self)
        {
            PYCO_UNUSED(self);
            return 1;
        }

        static HRESULT STDMETHODCALLTYPE _source_text_at(IDWriteTextAnalysisSource *self, UINT32 position, const WCHAR **text, UINT32 *length)
        {
            _fallback_source_t *source = _source_of(self);
            *text = position < source->length ? source->text + position : nullptr;
            *length = position < source->length ? source->length - position : 0;
            return S_OK;
        }

        static HRESULT STDMETHODCALLTYPE _source_text_before(IDWriteTextAnalysisSource *self, UINT32 position, const WCHAR **text, UINT32 *length)
        {
            _fallback_source_t *source = _source_of(self);
            *text = position > 0 && position <= source->length ? source->text : nullptr;
            *length = position > 0 && position <= source->length ? position : 0;
            return S_OK;
        }

        static DWRITE_READING_DIRECTION STDMETHODCALLTYPE _source_direction(IDWriteTextAnalysisSource *self)
        {
            PYCO_UNUSED(self);
            return DWRITE_READING_DIRECTION_LEFT_TO_RIGHT;
        }

        static HRESULT STDMETHODCALLTYPE _source_locale(IDWriteTextAnalysisSource *self, UINT32 position, UINT32 *length, const WCHAR **locale)
        {
            _fallback_source_t *source = _source_of(self);
            *length = position < source->length ? source->length - position : 0;
            *locale = source->locale;
            return S_OK;
        }

        static HRESULT STDMETHODCALLTYPE _source_numbers(IDWriteTextAnalysisSource *self, UINT32 position, UINT32 *length, IDWriteNumberSubstitution **numbers)
        {
            _fallback_source_t *source = _source_of(self);
            *length = position < source->length ? source->length - position : 0;
            *numbers = nullptr; // none: a codepoint's face does not depend on how digits are substituted
            return S_OK;
        }

        static const _fallback_source_table_t _FALLBACK_SOURCE_TABLE = {_source_query_interface, _source_add_reference, _source_release, _source_text_at, _source_text_before, _source_direction, _source_locale, _source_numbers};

        struct _directwrite_cascade_t
        {
            IDWriteFactory2 *factory;
            IDWriteFontFallback *fallback;
            wchar_t family[128];
            wchar_t locale[LOCALE_NAME_MAX_LENGTH];
            DWRITE_FONT_WEIGHT weight;
            DWRITE_FONT_STYLE style;
        };

        void *_system_cascade_create(allocator_t *allocator, void *base_font, bool monospace, bool bold, bool italic, const char *family, const char *languages)
        {
            PYCO_UNUSED(base_font); // a system face is macOS's alone: here the base is always a file face, asked by its family
            _directwrite_cascade_t *cascade = allocate_struct<_directwrite_cascade_t>(allocator);
            if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory2), (IUnknown **)&cascade->factory)) || FAILED(cascade->factory->GetSystemFontFallback(&cascade->fallback)))
            {
                if (cascade->factory)
                {
                    cascade->factory->Release();
                }
                free(allocator, cascade, sizeof(_directwrite_cascade_t));
                return nullptr;
            }
            const char *named = family && family[0] ? family : (monospace ? "Consolas" : "Segoe UI");
            MultiByteToWideChar(CP_UTF8, 0, named, -1, cascade->family, (int)(sizeof(cascade->family) / sizeof(wchar_t)));
            char first[LOCALE_NAME_MAX_LENGTH] = {};
            size_t first_length = languages ? strcspn(languages, ",") : 0;
            if (first_length && first_length < sizeof(first))
            {
                memcpy(first, languages, first_length);
            }
            MultiByteToWideChar(CP_UTF8, 0, first[0] ? first : "en-US", -1, cascade->locale, LOCALE_NAME_MAX_LENGTH);
            cascade->weight = bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
            cascade->style = italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
            return cascade;
        }

        void _system_cascade_release(allocator_t *allocator, void *platform)
        {
            _directwrite_cascade_t *cascade = (_directwrite_cascade_t *)platform;
            cascade->fallback->Release();
            cascade->factory->Release();
            free(allocator, cascade, sizeof(_directwrite_cascade_t));
        }

        bool _system_cascade_answer(allocator_t *allocator, void *platform, uint32_t codepoint, _presentation_t presentation, _cascade_answer_t *answer)
        {
            *answer = {};
            _directwrite_cascade_t *cascade = (_directwrite_cascade_t *)platform;
            wchar_t text[3] = {};
            UINT32 length = 1;
            if (codepoint > 0x10ffffu || (codepoint >= 0xd800u && codepoint <= 0xdfffu))
            {
                return false;
            }
            if (codepoint >= 0x10000u)
            {
                text[0] = (wchar_t)(0xd800u + ((codepoint - 0x10000u) >> 10));
                text[1] = (wchar_t)(0xdc00u + ((codepoint - 0x10000u) & 0x3ffu));
                length = 2;
            }
            else
            {
                text[0] = (wchar_t)codepoint;
            }
            if (presentation != _presentation_t::unspecified)
            {
                text[length++] = presentation == _presentation_t::text ? 0xfe0e : 0xfe0f;
            }
            _fallback_source_t source = {&_FALLBACK_SOURCE_TABLE, text, length, cascade->locale};
            UINT32 mapped_length = 0;
            IDWriteFont *font = nullptr;
            FLOAT scale = 1.0f; // a size adjustment DirectWrite may suggest: recorded by the call, not applied
            if (FAILED(cascade->fallback->MapCharacters((IDWriteTextAnalysisSource *)&source, 0, length, nullptr, cascade->family, cascade->weight, cascade->style, DWRITE_FONT_STRETCH_NORMAL, &mapped_length, &font, &scale)) || !font)
            {
                return false; // no font can render it: the box
            }
            DWRITE_FONT_SIMULATIONS simulations = font->GetSimulations();
            answer->bold = font->GetWeight() >= DWRITE_FONT_WEIGHT_SEMI_BOLD && !(simulations & DWRITE_FONT_SIMULATIONS_BOLD);
            answer->italic = font->GetStyle() != DWRITE_FONT_STYLE_NORMAL && !(simulations & DWRITE_FONT_SIMULATIONS_OBLIQUE);
            IDWriteFontFace *face = nullptr;
            bool found = false;
            if (SUCCEEDED(font->CreateFontFace(&face)))
            {
                UINT32 file_count = 0;
                face->GetFiles(&file_count, nullptr); // asked twice, the count first, as the documentation says
                IDWriteFontFile *file = nullptr;
                if (file_count == 1 && SUCCEEDED(face->GetFiles(&file_count, &file)))
                {
                    const void *key = nullptr;
                    UINT32 key_size = 0;
                    IDWriteFontFileLoader *loader = nullptr;
                    IDWriteLocalFontFileLoader *local = nullptr;
                    UINT32 path_length = 0;
                    if (SUCCEEDED(file->GetReferenceKey(&key, &key_size)) && SUCCEEDED(file->GetLoader(&loader)) && SUCCEEDED(loader->QueryInterface(__uuidof(IDWriteLocalFontFileLoader), (void **)&local)) && SUCCEEDED(local->GetFilePathLengthFromKey(key, key_size, &path_length)))
                    {
                        wchar_t *wide = (wchar_t *)allocate(allocator_temporary(), sizeof(wchar_t) * (path_length + 1), alignof(wchar_t)); // DirectWrite's to write
                        if (SUCCEEDED(local->GetFilePathFromKey(key, key_size, wide, path_length + 1)))
                        {
                            int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
                            answer->path = (char *)allocate(allocator, (size_t)bytes, 1); // WideCharToMultiByte's to write, its zero included
                            WideCharToMultiByte(CP_UTF8, 0, wide, -1, answer->path, bytes, nullptr, nullptr);
                            answer->index = face->GetIndex();
                            snprintf(answer->identity, sizeof(answer->identity), "%s#%u", answer->path, answer->index);
                            found = true;
                        }
                    }
                    if (local)
                    {
                        local->Release();
                    }
                    if (loader)
                    {
                        loader->Release();
                    }
                    file->Release();
                }
                face->Release();
            }
            font->Release();
            return found;
        }

        // The person's preferred UI languages, from GetUserPreferredUILanguages' list of names.
        uint32_t _system_languages(char *out, uint32_t capacity)
        {
            out[0] = 0;
            ULONG count = 0;
            ULONG size = 0;
            if (!GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, nullptr, &size) || size == 0)
            {
                return 0;
            }
            wchar_t *names = (wchar_t *)allocate(allocator_temporary(), sizeof(wchar_t) * size, alignof(wchar_t)); // Windows' to write
            if (!GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, names, &size))
            {
                return 0;
            }
            uint32_t length = 0;
            for (const wchar_t *name = names; *name; name += wcslen(name) + 1)
            {
                char tag[LOCALE_NAME_MAX_LENGTH * 4] = {};
                int bytes = WideCharToMultiByte(CP_UTF8, 0, name, -1, tag, (int)sizeof(tag), nullptr, nullptr);
                if (bytes <= 1 || length + (uint32_t)bytes + 1 > capacity)
                {
                    continue;
                }
                if (length)
                {
                    out[length++] = ',';
                }
                memcpy(out + length, tag, (size_t)bytes);
                length += (uint32_t)bytes - 1;
            }
            return length;
        }
#else
        // A platform with no system text system pyco base reads: the cascade answers nothing, and the box draws.
        void *_system_cascade_create(allocator_t *allocator, void *base_font, bool monospace, bool bold, bool italic, const char *family, const char *languages)
        {
            PYCO_UNUSED(allocator);
            PYCO_UNUSED(base_font);
            PYCO_UNUSED(monospace);
            PYCO_UNUSED(bold);
            PYCO_UNUSED(italic);
            PYCO_UNUSED(family);
            PYCO_UNUSED(languages);
            return nullptr;
        }

        void _system_cascade_release(allocator_t *allocator, void *cascade)
        {
            PYCO_UNUSED(allocator);
            PYCO_UNUSED(cascade);
        }

        bool _system_cascade_answer(allocator_t *allocator, void *cascade, uint32_t codepoint, _presentation_t presentation, _cascade_answer_t *answer)
        {
            PYCO_UNUSED(allocator);
            PYCO_UNUSED(cascade);
            PYCO_UNUSED(codepoint);
            PYCO_UNUSED(presentation);
            *answer = {};
            return false;
        }

        uint32_t _system_languages(char *out, uint32_t capacity)
        {
            PYCO_UNUSED(capacity);
            out[0] = 0;
            return 0;
        }
#endif
#endif
    } // namespace text
} // namespace pyco
