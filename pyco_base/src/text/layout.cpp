// layout.cpp - the text module's shaping, measurement, line breaking and hit testing.
// UTF-8 in, one glyph per codepoint out (a control character is a zero-advance
// glyph that draws nothing, a tab advances to the next stop, so clusters and glyphs stay one to
// one); lines broken greedily at the UAX #14 subset boundaries.cpp classifies, truncated with
// an ellipsis when unwrapped and constrained; carets placed from the same lines. Shaping reads
// the faces' published tables and runs on any thread; nothing here takes the mutex except a
// cold cmap block or a kerning miss.

#include "internal.h"
#include <math.h>

namespace pyco
{
    namespace text
    {
        constexpr float32_t FIT_EPSILON = 0.001f; // fits / does not fit, in pixels
        constexpr uint32_t ELLIPSIS = 0x2026;

        // ---- codepoints ------------------------------------------------------------------

        uint32_t decode(string_t text, uint32_t offset, uint32_t *codepoint)
        {
            if (offset >= text.length)
            {
                *codepoint = 0;
                return offset;
            }
            const uint8_t *bytes = (const uint8_t *)text.data;
            uint8_t lead = bytes[offset];
            if (lead < 0x80)
            {
                *codepoint = lead;
                return offset + 1;
            }
            uint32_t length = 0;
            uint32_t minimum = 0;
            uint32_t value = 0;
            if (lead >= 0xc2 && lead <= 0xdf)
            {
                length = 2;
                minimum = 0x80;
                value = lead & 0x1f;
            }
            else if (lead >= 0xe0 && lead <= 0xef)
            {
                length = 3;
                minimum = 0x800;
                value = lead & 0x0f;
            }
            else if (lead >= 0xf0 && lead <= 0xf4)
            {
                length = 4;
                minimum = 0x10000;
                value = lead & 0x07;
            }
            else
            {
                *codepoint = REPLACEMENT_CHARACTER; // a stray continuation byte, an overlong lead (C0, C1), F5 and up
                return offset + 1;
            }
            if (text.length - offset < length)
            {
                *codepoint = REPLACEMENT_CHARACTER;
                return offset + 1;
            }
            for (uint32_t index = 1; index < length; index++)
            {
                uint8_t byte = bytes[offset + index];
                if ((byte & 0xc0) != 0x80)
                {
                    *codepoint = REPLACEMENT_CHARACTER;
                    return offset + 1;
                }
                value = (value << 6) | (byte & 0x3f);
            }
            if (value < minimum || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
            {
                *codepoint = REPLACEMENT_CHARACTER;
                return offset + 1;
            }
            *codepoint = value;
            return offset + length;
        }

        // Table 3-7 of the Unicode Standard, by lead: the bytes that may follow it, the second's range
        // narrowed where the lead alone would admit an overlong form (E0, F0), a surrogate (ED) or a
        // value past U+10FFFF (F4). No code point is built: a well-formed sequence is its ranges.
        uint32_t utf8_valid_end(string_t text, uint32_t offset)
        {
            constexpr uint64_t HIGHS = 0x8080808080808080ull;
            const uint8_t *bytes = (const uint8_t *)text.data;
            uint32_t length = text.length;
            while (offset < length)
            {
                while (length - offset >= 8) // eight ASCII bytes at once
                {
                    uint64_t word;
                    memcpy(&word, bytes + offset, 8);
                    if (word & HIGHS)
                    {
                        break;
                    }
                    offset += 8;
                }
                if (offset >= length)
                {
                    break;
                }
                uint8_t lead = bytes[offset];
                if (lead < 0x80)
                {
                    offset++;
                    continue;
                }
                uint32_t sequence = 0;
                uint8_t second_lowest = 0x80;
                uint8_t second_highest = 0xbf;
                if (lead >= 0xc2 && lead <= 0xdf)
                {
                    sequence = 2;
                }
                else if (lead >= 0xe0 && lead <= 0xef)
                {
                    sequence = 3;
                    second_lowest = lead == 0xe0 ? 0xa0 : 0x80;  // below: overlong
                    second_highest = lead == 0xed ? 0x9f : 0xbf; // above: a surrogate
                }
                else if (lead >= 0xf0 && lead <= 0xf4)
                {
                    sequence = 4;
                    second_lowest = lead == 0xf0 ? 0x90 : 0x80;  // below: overlong
                    second_highest = lead == 0xf4 ? 0x8f : 0xbf; // above: past U+10FFFF
                }
                else
                {
                    return offset; // a stray continuation byte, C0, C1, F5 and up
                }
                if (length - offset < sequence || bytes[offset + 1] < second_lowest || bytes[offset + 1] > second_highest)
                {
                    return offset;
                }
                for (uint32_t index = 2; index < sequence; index++)
                {
                    if ((bytes[offset + index] & 0xc0) != 0x80)
                    {
                        return offset;
                    }
                }
                offset += sequence;
            }
            return length;
        }

        uint32_t encode(uint32_t codepoint, char buffer[4])
        {
            uint8_t *bytes = (uint8_t *)buffer;
            if (codepoint < 0x80)
            {
                bytes[0] = (uint8_t)codepoint;
                return 1;
            }
            if (codepoint < 0x800)
            {
                bytes[0] = (uint8_t)(0xc0 | (codepoint >> 6));
                bytes[1] = (uint8_t)(0x80 | (codepoint & 0x3f));
                return 2;
            }
            if (codepoint >= 0xd800 && codepoint <= 0xdfff)
            {
                return 0;
            }
            if (codepoint < 0x10000)
            {
                bytes[0] = (uint8_t)(0xe0 | (codepoint >> 12));
                bytes[1] = (uint8_t)(0x80 | ((codepoint >> 6) & 0x3f));
                bytes[2] = (uint8_t)(0x80 | (codepoint & 0x3f));
                return 3;
            }
            if (codepoint <= 0x10ffff)
            {
                bytes[0] = (uint8_t)(0xf0 | (codepoint >> 18));
                bytes[1] = (uint8_t)(0x80 | ((codepoint >> 12) & 0x3f));
                bytes[2] = (uint8_t)(0x80 | ((codepoint >> 6) & 0x3f));
                bytes[3] = (uint8_t)(0x80 | (codepoint & 0x3f));
                return 4;
            }
            return 0;
        }

        // The codepoint that ends at `offset`: back over the continuation bytes to a lead, and
        // forward again; a sequence that does not decode to exactly `offset` is one byte, as
        // decode reads it forward.
        uint32_t _decode_previous(string_t text, uint32_t offset, uint32_t *codepoint)
        {
            if (offset == 0 || offset > text.length)
            {
                *codepoint = 0;
                return 0;
            }
            const uint8_t *bytes = (const uint8_t *)text.data;
            uint32_t start = offset - 1;
            uint32_t back = 0;
            while (start > 0 && back < 3 && (bytes[start] & 0xc0) == 0x80)
            {
                start--;
                back++;
            }
            uint32_t value = 0;
            uint32_t end = decode(text, start, &value);
            if (end != offset)
            {
                start = offset - 1;
                decode(text, start, &value);
            }
            *codepoint = value;
            return start;
        }

        uint32_t _codepoint_count(string_t text)
        {
            uint32_t count = 0;
            uint32_t offset = 0;
            uint32_t codepoint = 0;
            while (offset < text.length)
            {
                offset = decode(text, offset, &codepoint);
                count++;
            }
            return count;
        }

        // ---- shaping ---------------------------------------------------------------------

        struct _shaper_t // one face resolved for one style: what every glyph of a run reads
        {
            _text_context_t *state;
            _face_t *face;
            float32_t pixel_size;
            uint32_t space_glyph;
            float32_t space_advance;
            float32_t cell; // the grid's: the face's cell at the size, its spacing not included; 0 off the grid
        };

        static bool _shaper_init(_shaper_t *shaper, _text_context_t *state, const text_style_t &style, const char *function)
        {
            shaper->state = state;
            shaper->face = _face(state, style.face);
            if (!shaper->face)
            {
                set_error("text: %s: the style has no valid face", function);
                return false;
            }
            if (!(style.pixel_size > 0.0f))
            {
                set_error("text: %s: the style has no pixel size", function);
                return false;
            }
            shaper->pixel_size = style.pixel_size;
            shaper->space_glyph = _glyph_index_of(state, shaper->face, ' ');
            shaper->space_advance = shaper->space_glyph ? _advance_of(state, shaper->face, shaper->space_glyph, style.pixel_size) : style.pixel_size * 0.25f;
            shaper->cell = style.grid ? _cell_of(shaper->face, style.pixel_size) : 0.0f;
            if (style.grid && !(shaper->cell > 0.0f))
            {
                lock(state->mutex);
                bool say = !state->said_grid;
                state->said_grid = true;
                unlock(state->mutex);
                if (say)
                {
                    set_error("text: %s: the style asks for the grid, but face %u is not monospace and has no cell: laid out without one (said once)", function, shaper->face->index);
                }
            }
            return true;
        }

        // **What a hard break is, said once**: a character of the mandatory class, and a carriage
        // return with the line feed after it one break and not two. The breaker's lines, the
        // shaper's pen - a tab stop is a column of its own line - and the widths and heights a
        // text is measured by all ask these two, so the three cannot come to disagree about
        // where a line begins: the pen once restarted at a line feed alone, and a tab after a
        // lone carriage return or a U+2028 was a column counted from the line before.
        static bool _is_hard_break(_break_class_t value) { return value == _break_class_t::mandatory; }
        static bool _is_break_pair(uint32_t codepoint, uint32_t following) { return codepoint == '\r' && following == '\n'; }

        // The glyph for a codepoint: the style's face, else the first face of its fallback chain
        // that has it, else the face the system shows it in (cascade.cpp) - asked
        // of the style's face, at its weight and slant; the face it came from. `base` is the style's face: the shaper's,
        // or the one `face_draws` is asked of, so the two answer by one rule.
        //
        // **Under a presentation** the chain is walked first for a face of that kind - a color one for
        // an emoji, any other for text - then the system is asked under it, and only then is any face taken: text
        // presentation is a preference, so where no text face has the codepoint its color glyph draws, not the box.
        static uint32_t _resolve_glyph(_text_context_t *state, _face_t *base, uint32_t codepoint, _presentation_t presentation, _face_t **out_face)
        {
            if (presentation != _presentation_t::unspecified)
            {
                bool color = presentation == _presentation_t::emoji;
                _face_t *face = base;
                for (uint32_t depth = 0; face && depth <= MAXIMUM_FACES; depth++)
                {
                    uint32_t glyph = face->color == color ? _glyph_index_of(state, face, codepoint) : 0;
                    if (glyph)
                    {
                        *out_face = face;
                        return glyph;
                    }
                    face = handle_is_valid(face->fallback.handle) ? _face(state, face->fallback) : nullptr;
                }
                uint32_t glyph = _cascade_glyph(state, base, codepoint, presentation, out_face);
                if (glyph)
                {
                    return glyph;
                }
            }
            *out_face = base;
            uint32_t glyph = _glyph_index_of(state, base, codepoint);
            face_t fallback = base->fallback;
            for (uint32_t depth = 0; glyph == 0 && depth < MAXIMUM_FACES && handle_is_valid(fallback.handle); depth++)
            {
                _face_t *face = _face(state, fallback);
                if (!face)
                {
                    break;
                }
                glyph = _glyph_index_of(state, face, codepoint);
                if (glyph)
                {
                    *out_face = face;
                }
                fallback = face->fallback;
            }
            if (glyph == 0)
            {
                glyph = _cascade_glyph(state, base, codepoint, _presentation_t::unspecified, out_face);
            }
            return glyph;
        }

        // The shaper's own two steps for a code point alone: what draws nothing, then its presentation and
        // the glyph `_resolve_glyph` finds - so a run of this one code point draws exactly where this says true.
        bool face_draws(context_t context, face_t face, uint32_t codepoint)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: face_draws: invalid context");
                return false;
            }
            _face_t *base = _face(state, face);
            if (!base)
            {
                set_error("text: face_draws: invalid face");
                return false;
            }
            char bytes[4];
            uint32_t length = encode(codepoint, bytes); // 0 for a surrogate or a value past U+10FFFF: nothing to draw
            if (length == 0 || _draws_nothing(codepoint))
            {
                return false;
            }
            uint32_t end = length;
            _presentation_t presentation = _cluster_presentation({bytes, length}, 0, codepoint, length, &end);
            _face_t *found = nullptr;
            return _resolve_glyph(state, base, codepoint, presentation, &found) != 0;
        }

        // A cluster's codepoints, decoded from [start, end): -> how many, 0 past SEQUENCE_CODEPOINTS_MAXIMUM.
        static uint32_t _cluster_codepoints(string_t text, uint32_t start, uint32_t end, uint32_t *codepoints)
        {
            uint32_t count = 0;
            for (uint32_t at = start; at < end;)
            {
                if (count == SEQUENCE_CODEPOINTS_MAXIMUM)
                {
                    return 0;
                }
                at = decode(text, at, &codepoints[count++]);
            }
            return count;
        }

        // Shapes `text` into glyphs[first..]: one per codepoint, clusters offset by `base`, the
        // pen carried in for tab stops. Returns the count written. Every glyph says the face of
        // the shaper's style beside the face that supplied it, so a line's height and its
        // decoration are asked of the style, never of a fallback.
        //
        // **On the grid** every grapheme takes whole cells - `_grid_cells` of its first codepoint, and
        // none for the rest - and a glyph is centred in them. Where its face did not draw a sequence whole, each of its
        // pictographs is a piece of its own with its own cells, so no ink covers the next character; any other codepoint
        // after the first is a mark, drawn back over what it follows by its own advance. A tab's stop is in cells, a
        // cell's spacing is the style's letter spacing, and nothing is kerned.
        static uint32_t _shape_run(_shaper_t *shaper, const text_style_t &style, string_t text, uint32_t base, glyph_t *glyphs, uint32_t capacity, float32_t *pen)
        {
            bool grid = shaper->cell > 0.0f;
            float32_t pitch = shaper->cell + style.letter_spacing; // a cell with its spacing: what the grid steps by
            float32_t tab_advance = (grid ? pitch : shaper->space_advance) * (style.tab_width > 0.0f ? style.tab_width : 4.0f);
            uint32_t count = 0;
            uint32_t offset = 0;
            uint32_t previous_glyph = 0;
            _face_t *previous_face = nullptr;
            uint32_t sequence_end = 0; // a sequence drawn as one glyph runs to here: the codepoints after its first draw nothing
            uint32_t grapheme_end = 0; // on the grid, the end of the grapheme the walk is in: a codepoint before it is not the grapheme's first
            while (offset < text.length && count < capacity)
            {
                uint32_t codepoint = 0;
                uint32_t cluster = offset;
                offset = decode(text, offset, &codepoint);
                _face_t *face = shaper->face;
                uint32_t glyph = 0;
                float32_t advance = 0.0f;
                vector2_t displaced = {0.0f, 0.0f};
                bool hard = false;
                bool first = cluster >= grapheme_end;
                if (grid && first)
                {
                    grapheme_end = next_grapheme(text, cluster);
                }
                if (cluster < sequence_end)
                {
                    // inside a sequence its first codepoint draws: a glyph that draws nothing, at no advance, so the
                    // glyphs stay one to one with the codepoints
                    glyph = shaper->space_glyph;
                    previous_face = nullptr;
                }
                else if (codepoint == '\t')
                {
                    glyph = shaper->space_glyph;
                    float32_t stop = tab_advance > 0.0f ? (floorf(*pen / tab_advance + FIT_EPSILON) + 1.0f) * tab_advance : *pen;
                    advance = stop - *pen;
                    previous_face = nullptr;
                }
                else if (_draws_nothing(codepoint))
                {
                    glyph = shaper->space_glyph;
                    previous_face = nullptr;
                    hard = _is_hard_break(_break_class(codepoint)); // every one of them draws nothing, so this branch is where it is asked
                }
                else
                {
                    uint32_t cluster_end = offset;
                    _presentation_t presentation = _cluster_presentation(text, cluster, codepoint, offset, &cluster_end);
                    glyph = _resolve_glyph(shaper->state, shaper->face, codepoint, presentation, &face);
                    if (cluster_end > offset && glyph && (presentation == _presentation_t::emoji || face->color))
                    {
                        // a cluster of several codepoints its face may draw whole: an emoji sequence (sequences.cpp)
                        uint32_t codepoints[SEQUENCE_CODEPOINTS_MAXIMUM];
                        uint32_t codepoint_count = _cluster_codepoints(text, cluster, cluster_end, codepoints);
                        uint32_t sequence = codepoint_count ? _sequence_glyph(shaper->state, face, codepoints, codepoint_count) : 0;
                        if (sequence)
                        {
                            glyph = sequence;
                            sequence_end = cluster_end;
                        }
                    }
                    float32_t natural = _advance_under(shaper->state, face, glyph, shaper->face->self, shaper->pixel_size); // a color glyph's at its fit, as its quad is drawn
                    if (grid)
                    {
                        bool piece = !first && (_is_extended_pictographic(codepoint) || _is_emoji_presentation(codepoint));
                        uint32_t cells = first || piece ? _grid_cells(codepoint, presentation) : 0;
                        advance = (float32_t)cells * pitch;
                        if (cells)
                        {
                            // centred in its cells, a color glyph no wider than them: the width its quad is narrowed to
                            bool colored = glyph < face->glyph_count && _color_drawn(_color_glyph(shaper->state, face, glyph));
                            float32_t drawn = colored ? minimum(natural, advance) : natural;
                            displaced.x = 0.5f * (advance - drawn);
                        }
                        else
                        {
                            displaced.x = -natural; // a mark: over what it follows, as a face whose marks have no advance draws them
                        }
                    }
                    else
                    {
                        advance = natural + style.letter_spacing;
                    }
                    if (style.kerning && !grid && previous_face == face && count > 0)
                    {
                        int32_t units = _kerning_of(shaper->state, face, previous_glyph, glyph);
                        if (units)
                        {
                            float32_t kern = (float32_t)units * (shaper->pixel_size / (float32_t)face->units_per_em); // at the size the advance is, by its own expression: the size asked
                            glyphs[count - 1].advance += kern;
                            *pen += kern;
                        }
                    }
                    previous_face = face;
                    previous_glyph = glyph;
                }
                glyph_t *record = &glyphs[count++];
                record->glyph = glyph;
                record->cluster = base + cluster;
                record->advance = advance;
                record->offset = displaced;
                record->face = face->self;
                record->pixel_size = shaper->pixel_size;
                record->style_face = shaper->face->self;
                *pen += advance;
                if (hard)
                {
                    *pen = 0.0f; // a tab stop is a column: it is measured from the start of its line, never of the text - and a line starts after every hard break, as the breaker has them
                }
            }
            return count;
        }

        // ---- classes and opportunities ------------------------------------------------------

        struct _classified_t // the codepoints and classes of a glyph array, in scratch storage
        {
            uint32_t *codepoints;
            uint8_t *classes;   // _break_class_t
            uint8_t *boundary;  // 1 where a grapheme cluster begins (character wrapping)
            uint8_t *can_break; // 1 where a soft break may happen before the glyph
            uint32_t count;
        };

        static bool _may_break_before(_break_class_t before, _break_class_t after)
        {
            if (_is_hard_break(after) || after == _break_class_t::space || after == _break_class_t::combining || after == _break_class_t::closing || after == _break_class_t::separator)
            {
                return false; // a newline, a space and closing punctuation stay with what precedes them; a mark with its base
            }
            if (before == _break_class_t::glue || after == _break_class_t::glue)
            {
                return false;
            }
            if (before == _break_class_t::space || before == _break_class_t::zero_width)
            {
                return true;
            }
            if (before == _break_class_t::opening)
            {
                return false;
            }
            if (after == _break_class_t::hyphen || after == _break_class_t::break_after)
            {
                return false;
            }
            if (before == _break_class_t::hyphen)
            {
                return after != _break_class_t::numeric; // well-known splits, -5 does not
            }
            if (before == _break_class_t::break_after)
            {
                return true;
            }
            if (before == _break_class_t::separator)
            {
                return false; // 3.14 and e.g.,x
            }
            if (before == _break_class_t::closing)
            {
                return after == _break_class_t::ideographic;
            }
            if (before == _break_class_t::ideographic || after == _break_class_t::ideographic)
            {
                return true;
            }
            return false; // letters and digits run on
        }

        // False, said, when its tables are refused: the one place a refused classify is said, every door
        // that classifies passing the false on.
        static bool _classify(_text_context_t *state, string_t text, const glyph_t *glyphs, uint32_t count, _classified_t *out)
        {
            allocator_t *scratch = allocator_temporary();
            uint32_t capacity = count ? count : 1;
            *out = {};
            out->codepoints = allocate_array<uint32_t>(scratch, capacity);
            out->classes = allocate_array<uint8_t>(scratch, capacity);
            out->boundary = allocate_array<uint8_t>(scratch, capacity);
            out->can_break = allocate_array<uint8_t>(scratch, capacity);
            if (!out->codepoints || !out->classes || !out->boundary || !out->can_break)
            {
                set_error("text: the room to classify %u glyph(s) was refused", count);
                _refused(state);
                return false; // a scratch arena's blocks: the host's rewind takes what was had
            }
            out->count = count;
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t codepoint = 0;
                decode(text, glyphs[index].cluster, &codepoint);
                out->codepoints[index] = codepoint;
                out->classes[index] = (uint8_t)_break_class(codepoint);
            }
            // grapheme boundaries: every glyph of an ASCII text; otherwise walked over the text and mapped onto the glyphs by cluster
            bool ascii = true;
            for (uint32_t index = 0; index < count && ascii; index++)
            {
                ascii = out->codepoints[index] < 0x80 && out->codepoints[index] != '\r';
            }
            if (ascii)
            {
                memset(out->boundary, 1, count);
            }
            uint32_t glyph_index = 0;
            uint32_t offset = count && !ascii ? glyphs[0].cluster : 0;
            uint32_t end = count && !ascii ? text.length : 0;
            while (offset < end && glyph_index < count)
            {
                while (glyph_index < count && glyphs[glyph_index].cluster < offset)
                {
                    glyph_index++;
                }
                if (glyph_index < count && glyphs[glyph_index].cluster == offset)
                {
                    out->boundary[glyph_index] = 1;
                }
                uint32_t next = next_grapheme(text, offset);
                offset = next > offset ? next : offset + 1;
            }
            if (count)
            {
                out->boundary[0] = 1;
            }
            for (uint32_t index = 1; index < count; index++)
            {
                _break_class_t before = (_break_class_t)out->classes[index - 1];
                _break_class_t after = (_break_class_t)out->classes[index];
                out->can_break[index] = !_is_hard_break(before) && out->boundary[index] && _may_break_before(before, after) ? 1 : 0;
            }
            return true;
        }

        static bool _hangs(_break_class_t value) { return value == _break_class_t::space || _is_hard_break(value) || value == _break_class_t::zero_width; }

        // The widest piece between opportunities, trailing spaces excluded, and the opportunity
        // count (soft and hard) - and, where asked, the widest grapheme, spaces excluded: what a
        // text broken per grapheme (`character`, `word_then_character`) can be no narrower than,
        // where a piece is what one broken at opportunities alone can be.
        static void _measure_pieces(const _classified_t &classes, const glyph_t *glyphs, float32_t *minimum_width, uint32_t *opportunities, float32_t *grapheme_width = nullptr)
        {
            float32_t widest = 0.0f;
            float32_t piece = 0.0f;
            float32_t hanging = 0.0f;
            float32_t widest_grapheme = 0.0f;
            float32_t grapheme = 0.0f;
            uint32_t count = 0;
            for (uint32_t index = 0; index < classes.count; index++)
            {
                _break_class_t value = (_break_class_t)classes.classes[index];
                bool hard = index > 0 && _is_hard_break((_break_class_t)classes.classes[index - 1]);
                if (index > 0 && (classes.can_break[index] || hard))
                {
                    widest = maximum(widest, piece);
                    piece = 0.0f;
                    hanging = 0.0f;
                    count++;
                }
                if (index > 0 && classes.boundary[index])
                {
                    widest_grapheme = maximum(widest_grapheme, grapheme);
                    grapheme = 0.0f;
                }
                if (_hangs(value))
                {
                    hanging += glyphs[index].advance;
                }
                else
                {
                    piece += hanging + glyphs[index].advance;
                    hanging = 0.0f;
                    grapheme += glyphs[index].advance;
                }
            }
            *minimum_width = maximum(widest, piece);
            *opportunities = count;
            if (grapheme_width)
            {
                *grapheme_width = maximum(widest_grapheme, grapheme);
            }
        }

        // The codepoint a glyph stands for: read from the classified glyphs where there are any,
        // decoded from the text at its cluster where there are not.
        static uint32_t _measured_codepoint(string_t text, const _classified_t *classes, const glyph_t *glyphs, uint32_t index)
        {
            if (classes)
            {
                return classes->codepoints[index];
            }
            uint32_t codepoint = 0;
            decode(text, glyphs[index].cluster, &codepoint);
            return codepoint;
        }

        static void _style_metrics(_text_context_t *state, face_t face, float32_t pixel_size, float32_t *ascent, float32_t *descent, float32_t *line_gap)
        {
            face_metrics_t values = metrics(state->self, face, pixel_size);
            *ascent = values.ascent;
            *descent = values.descent;
            *line_gap = values.line_gap;
        }

        // **A line is as tall as the styles on it**: the tallest ascent and the
        // tallest descent of the styles its glyphs were shaped under - each glyph's `style_face` at
        // its size, never the face that supplied it, so a glyph a fallback or the system brought
        // onto the line neither grows it nor moves its baseline - and an empty line the base
        // style's own. A span of another size is a style on the line, so a heading grows it. The
        // metrics are asked once per change of style along the line, so a line of one style asks
        // once. One function: `measure`, `layout` and the breaker all ask it. `*size`: the largest pixel size on the line,
        // the base style's on an empty one - what a line height is a multiple of.
        static void _line_metrics(_text_context_t *state, const glyph_t *glyphs, uint32_t begin, uint32_t end, float32_t base_ascent, float32_t base_descent, float32_t base_size, float32_t *ascent, float32_t *descent, float32_t *size)
        {
            if (begin == end)
            {
                *ascent = base_ascent;
                *descent = base_descent;
                *size = base_size;
                return;
            }
            *ascent = 0.0f;
            *descent = 0.0f;
            *size = 0.0f;
            face_t asked = {};
            float32_t asked_size = 0.0f;
            for (uint32_t index = begin; index < end; index++)
            {
                const glyph_t &glyph = glyphs[index];
                if (handle_equals(asked.handle, glyph.style_face.handle) && asked_size == glyph.pixel_size)
                {
                    continue;
                }
                float32_t style_ascent = 0.0f;
                float32_t style_descent = 0.0f;
                float32_t gap = 0.0f;
                _style_metrics(state, glyph.style_face, glyph.pixel_size, &style_ascent, &style_descent, &gap);
                *ascent = maximum(*ascent, style_ascent);
                *descent = maximum(*descent, style_descent);
                *size = maximum(*size, glyph.pixel_size);
                asked = glyph.style_face;
                asked_size = glyph.pixel_size;
            }
        }

        // **The line height a paragraph is laid with** (layout_options_t::line_height): 0 for none, and for one that is no
        // number, negative or past LINE_HEIGHT_MAXIMUM, said once a context - a value read from a settings file every
        // frame says it once, not once a frame. Any thread: the flag is the context's, behind its mutex.
        static float32_t _line_height(_text_context_t *state, float32_t asked, const char *function)
        {
            if (asked == 0.0f || (asked > 0.0f && asked <= LINE_HEIGHT_MAXIMUM))
            {
                return asked;
            }
            lock(state->mutex);
            bool say = !state->said_line_height;
            state->said_line_height = true;
            unlock(state->mutex);
            if (say)
            {
                set_error("text: %s: a line height of %g is no number, negative or past %g: laid as the face's own (said once)", function, (double)asked, (double)LINE_HEIGHT_MAXIMUM);
            }
            return 0.0f;
        }

        // **A line's box and how far the next line stands below it**, the one rule `measure` and the breaker share. With
        // no line height the box is the glyph box and the style's gap follows it: the advance every paragraph has always
        // had. With one, the box is that multiple of the line's largest size, never less than its glyph box, the glyph box
        // centred in it (`*above`: the half of the leading over it), and the next box follows with no gap.
        static void _line_box(float32_t line_height, float32_t ascent, float32_t descent, float32_t size, float32_t gap, float32_t *box_height, float32_t *above, float32_t *advance)
        {
            float32_t glyph_box = ascent + descent;
            if (line_height > 0.0f)
            {
                *box_height = maximum(line_height * size, glyph_box);
                *above = (*box_height - glyph_box) * 0.5f;
                *advance = *box_height;
                return;
            }
            *box_height = glyph_box;
            *above = 0.0f;
            *advance = glyph_box + gap;
        }

        // **A text's width is its widest line's.** The lines its hard breaks make of it, measured
        // as the breaker measures an unwrapped line: the widest of them with its trailing spaces
        // hanging, the widest with them, and how many there are - a carriage return and the line
        // feed after it one break, and a break at the very end leaving an empty last line, as the
        // breaker has it. The pen is no answer to this: it restarts at every break, a tab stop
        // being a column of its own line, so at the end of the string it is the *last* line's -
        // and a label of two lines was as wide as its second and one line tall. Each line is
        // summed from its own start in the breaker's order (`_glyphs_width`), for a text of one
        // line as for one of several, so what this says and what `layout` then reports are one
        // number, to the bit. `classes` where the caller has classified the glyphs already.
        //
        // **And its height is its lines'**, in the same walk: each line as tall as the breaker
        // makes it - its styles', by `_line_metrics`, and its box by `_line_box` - with what follows each. One
        // decode of each glyph, as the width needs anyway: a second walk for the height cost a
        // single-style paragraph a third of its measure.
        static void _measure_hard_lines(_text_context_t *state, string_t text, const _classified_t *classes, const glyph_t *glyphs, uint32_t count, float32_t base_ascent, float32_t base_descent, float32_t base_size, float32_t gap, float32_t line_height, float32_t *width, float32_t *advance_width, uint32_t *hard_lines, float32_t *height)
        {
            float32_t widest = 0.0f;
            float32_t widest_advance = 0.0f;
            float32_t advance = 0.0f; // this line so far, every advance
            float32_t drawn = 0.0f;   // ... and up to its last glyph that does not hang
            uint32_t breaks = 0;
            uint32_t line_begin = 0;
            uint32_t line_end = count; // where a carriage return paired with a line feed ended the line, as the breaker ends it
            float32_t y = 0.0f;
            float32_t ascent = 0.0f;
            float32_t descent = 0.0f;
            float32_t size = 0.0f;
            float32_t box_height = 0.0f;
            float32_t above = 0.0f;
            float32_t line_advance = 0.0f;
            uint32_t following = 0; // the codepoint of the glyph after this one, read a glyph ahead: what says a carriage return is half of a pair
            if (count)
            {
                following = _measured_codepoint(text, classes, glyphs, 0);
            }
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t codepoint = following;
                following = index + 1 < count ? _measured_codepoint(text, classes, glyphs, index + 1) : 0;
                _break_class_t value = classes ? (_break_class_t)classes->classes[index] : _break_class(codepoint);
                if (_is_hard_break(value))
                {
                    if (_is_break_pair(codepoint, following))
                    {
                        line_end = index;
                        continue; // one break, counted at the line feed
                    }
                    _line_metrics(state, glyphs, line_begin, line_end < index ? line_end : index, base_ascent, base_descent, base_size, &ascent, &descent, &size);
                    _line_box(line_height, ascent, descent, size, gap, &box_height, &above, &line_advance);
                    y += line_advance;
                    line_begin = index + 1;
                    line_end = count;
                    widest = maximum(widest, drawn);
                    widest_advance = maximum(widest_advance, advance);
                    advance = 0.0f;
                    drawn = 0.0f;
                    breaks++;
                    continue;
                }
                advance += glyphs[index].advance;
                if (!_hangs(value))
                {
                    drawn = advance;
                }
            }
            _line_metrics(state, glyphs, line_begin, count, base_ascent, base_descent, base_size, &ascent, &descent, &size);
            _line_box(line_height, ascent, descent, size, gap, &box_height, &above, &line_advance);
            y += line_advance;
            *width = maximum(widest, drawn);
            *advance_width = maximum(widest_advance, advance);
            *hard_lines = breaks + 1;
            *height = y;
        }

        // `line_height` a valid one (`_line_height`'s answer): what the measured height is laid with.
        static bool _shape_measured(_text_context_t *state, const text_style_t &style, string_t text, glyph_t *glyphs, uint32_t capacity, bool pieces, float32_t line_height, _shaped_t *out)
        {
            *out = {};
            _shaper_t shaper = {};
            if (!_shaper_init(&shaper, state, style, "shape"))
            {
                return false;
            }
            float32_t pen = 0.0f;
            out->count = _shape_run(&shaper, style, text, 0, glyphs, capacity, &pen);
            float32_t gap = 0.0f;
            _style_metrics(state, style.face, style.pixel_size, &out->ascent, &out->descent, &gap);
            if (pieces)
            {
                _classified_t classes = {};
                if (!_classify(state, text, glyphs, out->count, &classes))
                {
                    *out = {};
                    return false;
                }
                _measure_pieces(classes, glyphs, &out->minimum_width, &out->break_opportunities, &out->minimum_grapheme_width);
                _measure_hard_lines(state, text, &classes, glyphs, out->count, out->ascent, out->descent, style.pixel_size, gap, line_height, &out->width, &out->advance_width, &out->hard_lines, &out->height);
            }
            else
            {
                _measure_hard_lines(state, text, nullptr, glyphs, out->count, out->ascent, out->descent, style.pixel_size, gap, line_height, &out->width, &out->advance_width, &out->hard_lines, &out->height);
                out->minimum_width = out->width;
                out->minimum_grapheme_width = out->width;
            }
            return true;
        }

        bool _shape_into(_text_context_t *state, const text_style_t &style, string_t text, glyph_t *glyphs, uint32_t capacity, _shaped_t *out)
        {
            return _shape_measured(state, style, text, glyphs, capacity, true, 0.0f, out);
        }

        run_t shape(context_t context, const text_style_t &style, string_t text, allocator_t *allocator)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: shape: invalid context");
                return {};
            }
            uint32_t capacity = _codepoint_count(text);
            glyph_t *glyphs = allocate_array<glyph_t>(allocator, capacity ? capacity : 1);
            if (!glyphs)
            {
                set_error("text: shape: the room for %u glyph(s) was refused", capacity);
                _refused(state);
                return {};
            }
            _shaped_t shaped = {};
            if (!_shape_into(state, style, text, glyphs, capacity, &shaped))
            {
                free(allocator, glyphs, sizeof(glyph_t) * (capacity ? capacity : 1));
                return {};
            }
            run_t run = {};
            run.glyphs = glyphs;
            run.count = shaped.count;
            run.capacity = capacity ? capacity : 1;
            run.width = shaped.width;
            return run;
        }

        void free_run(run_t *run, allocator_t *allocator)
        {
            free(allocator, (void *)run->glyphs, sizeof(glyph_t) * run->capacity);
            *run = {};
        }

        // ---- lines -------------------------------------------------------------------------

        static float32_t _glyphs_width(const _classified_t &classes, const glyph_t *glyphs, uint32_t begin, uint32_t end)
        {
            uint32_t last = end;
            while (last > begin && _hangs((_break_class_t)classes.classes[last - 1]))
            {
                last--;
            }
            float32_t width = 0.0f;
            for (uint32_t index = begin; index < last; index++)
            {
                width += glyphs[index].advance;
            }
            return width;
        }

        // Rewrites the glyphs of one line to fit `available`: the head (and for `middle` the
        // tail) that fits beside the ellipsis. `ellipsis` holds ellipsis_count glyphs. Returns
        // the line's new glyph count; the array is compacted by the caller.
        // **A truncating line never draws outside the width it was given.** What fits beside the
        // mark is kept; where the mark itself does not fit, nothing is - no glyph and no mark. It
        // used to write the mark whatever the room, so a line narrower than its ellipsis drew the
        // ellipsis two or three pixels out of its box, over whatever stood next.
        static uint32_t _truncate_line(const glyph_t *source, uint32_t count, float32_t available, truncate_t mode, const glyph_t *ellipsis, uint32_t ellipsis_count, float32_t ellipsis_width, uint32_t cut_cluster, glyph_t *destination)
        {
            if (ellipsis_width > available + FIT_EPSILON)
            {
                return 0;
            }
            uint32_t head = 0;
            uint32_t tail = 0;
            float32_t used = ellipsis_width;
            if (mode == truncate_t::middle)
            {
                bool grow_head = true;
                while (head + tail < count)
                {
                    uint32_t candidate = grow_head ? head : count - 1 - tail;
                    float32_t advance = source[candidate].advance;
                    if (used + advance > available + FIT_EPSILON)
                    {
                        // the other side may still fit a narrower glyph
                        uint32_t other = grow_head ? count - 1 - tail : head;
                        if (head + tail + 1 < count && used + source[other].advance <= available + FIT_EPSILON)
                        {
                            grow_head = !grow_head;
                            continue;
                        }
                        break;
                    }
                    used += advance;
                    if (grow_head)
                    {
                        head++;
                    }
                    else
                    {
                        tail++;
                    }
                    grow_head = !grow_head;
                }
            }
            else
            {
                while (head < count && used + source[head].advance <= available + FIT_EPSILON)
                {
                    used += source[head].advance;
                    head++;
                }
            }
            uint32_t written = 0;
            for (uint32_t index = 0; index < head; index++)
            {
                destination[written++] = source[index];
            }
            uint32_t cluster = head < count ? source[head].cluster : cut_cluster;
            for (uint32_t index = 0; index < ellipsis_count; index++)
            {
                destination[written] = ellipsis[index];
                destination[written].cluster = cluster;
                written++;
            }
            for (uint32_t index = count - tail; index < count; index++)
            {
                destination[written++] = source[index];
            }
            return written;
        }

        // False, said, when the truncation's scratch is refused. What it wrote by then - the lines, a cut glyph
        // count - is its caller's own arrays, which a caller handed false lets go: layout() frees them, the solver's leaf
        // draws no line.
        static bool _break_classified(_text_context_t *state, const text_style_t &style, string_t text, glyph_t *glyphs, uint32_t *glyph_count, uint32_t glyph_capacity, const layout_options_t &options, line_t *lines, uint32_t line_capacity, vector2_t *size, float32_t *minimum_width, const _classified_t &classes, uint32_t *laid)
        {
            *laid = 0;
            uint32_t count = *glyph_count;
            uint32_t opportunities = 0;
            // The floor is the mode's (`_breaks_per_grapheme`).
            float32_t grapheme_width = 0.0f;
            _measure_pieces(classes, glyphs, minimum_width, &opportunities, &grapheme_width);
            if (_breaks_per_grapheme(options.wrap))
            {
                *minimum_width = grapheme_width;
            }
            float32_t base_ascent = 0.0f;
            float32_t base_descent = 0.0f;
            float32_t base_gap = 0.0f;
            _style_metrics(state, style.face, style.pixel_size, &base_ascent, &base_descent, &base_gap);
            float32_t line_height = _line_height(state, options.line_height, "layout");
            // **A width of 0 is two things, and the writer says which.** Said to be a bound
            // (`constrained`), it is one: the limit of small widths, where a paragraph wraps as
            // it does at one pixel and a line that is cut keeps nothing. With nothing said it is
            // "no width at all", as it has always been - which a caller that *computed* its width
            // could not mean, and read as that, a label squeezed to exactly no room was laid out
            // whole across its neighbours.
            bool constrained = options.constrained || options.width > 0.0f;
            float32_t bound = maximum(options.width, 0.0f);
            bool wrapping = options.wrap != wrap_t::none && constrained;
            bool by_character = options.wrap == wrap_t::character;
            bool character_fallback = options.wrap == wrap_t::word_then_character;

            uint32_t line_count = 0;
            uint32_t start = 0;
            float32_t y = 0.0f;
            float32_t widest = 0.0f;
            bool more = true;
            // `maximum_lines`: the paragraph keeps at most that many, and what follows the last
            // of them is not laid out at all. `truncate` is "at most one line" said for unwrapped
            // text, and this is the same rule with a number: where there is a truncation to cut
            // it by, **the line at the limit is laid unwrapped** - it takes the rest of its own
            // hard line, whether or not anything follows it - and is cut exactly as an unwrapped
            // line is. With no truncation it is wrapped as any other line and simply ends where
            // one would. A line above the limit is wrapped as it always was.
            //
            // **And the line at the limit carries the mark whenever text follows it**, fitting or
            // not: an ellipsis says there is more, and a paragraph cut at a hard break with
            // nothing to say so reads as whole. Text is any character but a line break, so a
            // trailing newline alone - an empty line dropped - leaves none.
            bool clamped = false; // the line at the limit of a wrapping paragraph was laid unwrapped: the one line the truncation then looks at
            bool follows = false; // text follows the line at the limit
            // **An empty text is a line too, and this loop is what lays it**: `more` begins true,
            // so with no glyph at all one line is made - nothing on it, the style's ascent and
            // descent, the style's gap under it. Handed no room for a line it lays none, and the
            // paragraph is nothing: no line, no size, the glyphs as they were.
            while (more && line_count < line_capacity)
            {
                bool last_kept = options.maximum_lines > 0 && line_count + 1 >= options.maximum_lines;
                bool wrap_line = wrapping && !(last_kept && options.truncate != truncate_t::none);
                // the line's end: a hard break, the width running out, or the text's end
                uint32_t end = count;
                uint32_t next = count;
                bool hard = false;
                float32_t width = 0.0f;
                uint32_t opportunity = 0; // the last soft opportunity seen, 0 = none
                uint32_t boundary = 0;    // the last grapheme boundary seen
                for (uint32_t index = start; index < count; index++)
                {
                    _break_class_t value = (_break_class_t)classes.classes[index];
                    if (_is_hard_break(value))
                    {
                        end = index;
                        next = index + 1;
                        if (next < count && _is_break_pair(classes.codepoints[index], classes.codepoints[next]))
                        {
                            next++;
                        }
                        hard = true;
                        break;
                    }
                    if (wrap_line && index > start)
                    {
                        if (classes.can_break[index])
                        {
                            opportunity = index;
                        }
                        if (classes.boundary[index])
                        {
                            boundary = index;
                        }
                        if (!_hangs(value) && width + glyphs[index].advance > bound + FIT_EPSILON)
                        {
                            if (by_character && boundary)
                            {
                                end = boundary;
                                next = boundary;
                                break;
                            }
                            if (opportunity)
                            {
                                end = opportunity;
                                next = opportunity;
                                break;
                            }
                            if (character_fallback && boundary)
                            {
                                end = boundary;
                                next = boundary;
                                break;
                            }
                            // word: the token overflows; it ends at the next opportunity
                        }
                    }
                    width += glyphs[index].advance;
                }
                more = hard || next < count; // a hard break at the very end leaves an empty last line
                if (!hard && next >= count)
                {
                    end = count;
                    next = count;
                }
                line_t *line = &lines[line_count++];
                *line = {};
                line->glyph_begin = start;
                line->glyph_end = next;
                line->byte_begin = start < count ? glyphs[start].cluster : text.length;
                line->byte_end = end < count ? glyphs[end].cluster : text.length;
                line->hard_break = hard;
                line->width = _glyphs_width(classes, glyphs, start, end);
                float32_t largest = 0.0f;
                float32_t above = 0.0f;
                float32_t line_advance = 0.0f;
                _line_metrics(state, glyphs, start, end, base_ascent, base_descent, style.pixel_size, &line->ascent, &line->descent, &largest);
                _line_box(line_height, line->ascent, line->descent, largest, base_gap, &line->box_height, &above, &line_advance);
                line->box_top = y;
                line->top = y + above;
                y += line_advance;
                widest = maximum(widest, line->width);
                start = next;
                if (next >= count && !hard)
                {
                    more = false;
                }
                if (last_kept)
                {
                    clamped = wrapping && !wrap_line;
                    if (more)
                    {
                        for (uint32_t index = next; index < count && !follows; index++)
                        {
                            follows = !_is_hard_break((_break_class_t)classes.classes[index]);
                        }
                        count = next; // text is left over: its glyphs belong to no line, and are no part of the paragraph
                        *glyph_count = count;
                        more = false;
                    }
                }
            }
            // truncation: unwrapped and constrained lines that do not fit get an ellipsis - every
            // line of an unwrapped paragraph, and of a wrapping one the line `maximum_lines` laid
            // unwrapped and no other (a wrapped line may overflow by a token too long to break,
            // which is `word`'s rule and not a line to cut). And the line at the limit gets one
            // where text follows it, whether it fits or not and whether there is a width at all:
            // a cut of its own is that mark already; where it fits, the mark goes at its end,
            // the line cut back from there where the two do not fit together.
            bool cut_every = constrained && !wrapping && widest > bound + FIT_EPSILON;
            bool cut_last = constrained && clamped && line_count > 0 && lines[line_count - 1].width > bound + FIT_EPSILON;
            bool mark_last = follows && line_count > 0;
            if (options.truncate != truncate_t::none && (cut_every || cut_last || mark_last))
            {
                char ellipsis_text[4] = {};
                uint32_t ellipsis_length = encode(ELLIPSIS, ellipsis_text);
                _face_t *base_face = _face(state, style.face);
                if (!base_face || _glyph_index_of(state, base_face, ELLIPSIS) == 0)
                {
                    ellipsis_text[0] = '.';
                    ellipsis_text[1] = '.';
                    ellipsis_text[2] = '.';
                    ellipsis_length = 3;
                }
                glyph_t ellipsis[ELLIPSIS_GLYPHS] = {};
                _shaper_t shaper = {};
                float32_t ellipsis_width = 0.0f;
                uint32_t ellipsis_count = 0;
                if (_shaper_init(&shaper, state, style, "layout"))
                {
                    ellipsis_count = _shape_run(&shaper, style, {ellipsis_text, ellipsis_length}, 0, ellipsis, ELLIPSIS_GLYPHS, &ellipsis_width);
                }
                glyph_t *rebuilt = allocate_array<glyph_t>(allocator_temporary(), glyph_capacity ? glyph_capacity : 1);
                if (!rebuilt)
                {
                    set_error("text: the room to truncate %u glyph(s) was refused", glyph_capacity);
                    _refused(state);
                    return false;
                }
                uint32_t written = 0;
                for (uint32_t line_index = 0; line_index < line_count; line_index++)
                {
                    line_t *line = &lines[line_index];
                    uint32_t line_glyphs = line->glyph_end - line->glyph_begin;
                    uint32_t visible = line->glyph_end;
                    while (visible > line->glyph_begin && _hangs((_break_class_t)classes.classes[visible - 1]))
                    {
                        visible--; // the newline and trailing spaces stay after the ellipsis
                    }
                    uint32_t hanging = line->glyph_end - visible;
                    uint32_t new_begin = written;
                    bool last = line_index + 1 == line_count;
                    bool cut = (cut_every || (cut_last && last)) && line->width > bound + FIT_EPSILON;
                    bool mark = mark_last && last && !cut; // it fits, and text follows it
                    if ((cut || mark) && ellipsis_count && written + (visible - line->glyph_begin) + ellipsis_count + hanging <= glyph_capacity)
                    {
                        // a line that fits keeps every glyph the mark leaves room for, which with no width is all of them
                        truncate_t how = cut ? options.truncate : truncate_t::end;
                        float32_t room = constrained ? bound : 3.0e38f;
                        written += _truncate_line(glyphs + line->glyph_begin, visible - line->glyph_begin, room, how, ellipsis, ellipsis_count, ellipsis_width, line->byte_end, rebuilt + written);
                        for (uint32_t index = visible; index < line->glyph_end; index++)
                        {
                            rebuilt[written++] = glyphs[index];
                        }
                        line->glyph_begin = new_begin;
                        line->glyph_end = written;
                        float32_t rebuilt_width = 0.0f; // the hanging glyphs are still at the end; everything before them draws
                        for (uint32_t index = new_begin; index < written - hanging; index++)
                        {
                            rebuilt_width += rebuilt[index].advance;
                        }
                        line->width = rebuilt_width;
                    }
                    else
                    {
                        if (written + line_glyphs > glyph_capacity)
                        {
                            break;
                        }
                        memcpy(rebuilt + written, glyphs + line->glyph_begin, sizeof(glyph_t) * line_glyphs);
                        written += line_glyphs;
                        line->glyph_begin = new_begin;
                        line->glyph_end = written;
                    }
                }
                memcpy(glyphs, rebuilt, sizeof(glyph_t) * written);
                *glyph_count = written;
                widest = 0.0f;
                for (uint32_t line_index = 0; line_index < line_count; line_index++)
                {
                    widest = maximum(widest, lines[line_index].width);
                }
            }
            *size = {widest, y};
            *laid = line_count;
            return true;
        }

        bool _break_into(_text_context_t *state, const text_style_t &style, string_t text, glyph_t *glyphs, uint32_t *glyph_count, uint32_t glyph_capacity, const layout_options_t &options, line_t *lines, uint32_t line_capacity, vector2_t *size, float32_t *minimum_width, uint32_t *laid)
        {
            *laid = 0;
            _classified_t classes = {};
            return _classify(state, text, glyphs, *glyph_count, &classes) && _break_classified(state, style, text, glyphs, glyph_count, glyph_capacity, options, lines, line_capacity, size, minimum_width, classes, laid);
        }

        // ---- the solver's seam ---------------------------------------------------------------

        bool _shape_text(context_t context, const text_style_t &style, string_t text, glyph_t *glyphs, uint32_t capacity, _shaped_t *out)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                *out = {};
                set_error("text: shape: invalid context");
                return false;
            }
            return _shape_into(state, style, text, glyphs, capacity, out);
        }

        bool _break_lines(context_t context, const text_style_t &style, string_t text, glyph_t *glyphs, uint32_t *glyph_count, uint32_t glyph_capacity, const layout_options_t &options, line_t *lines, uint32_t line_capacity, vector2_t *size, float32_t *minimum_width, uint32_t *laid)
        {
            *laid = 0;
            _text_context_t *state = _context(context);
            if (!state || line_capacity == 0)
            {
                *size = {};
                *minimum_width = 0.0f;
                return false;
            }
            return _break_into(state, style, text, glyphs, glyph_count, glyph_capacity, options, lines, line_capacity, size, minimum_width, laid);
        }

        bool _limited_width(context_t context, const text_style_t &style, string_t text, const glyph_t *glyphs, uint32_t glyph_count, truncate_t truncate, uint32_t maximum_lines, float32_t *width)
        {
            _text_context_t *state = _context(context);
            if (!state || maximum_lines == 0)
            {
                return false;
            }
            // The breaker rewrites what it is handed - the dropped lines go, the mark comes -
            // and the leaf's own glyphs are broken again against the width the solve gives it,
            // so this works on a copy in the thread's scratch.
            uint32_t capacity = glyph_count + ELLIPSIS_GLYPHS;
            glyph_t *copy = allocate_array<glyph_t>(allocator_temporary(), capacity);
            line_t *lines = allocate_array<line_t>(allocator_temporary(), maximum_lines);
            if (!copy || !lines)
            {
                set_error("text: the room to fit %u glyph(s) to %u line(s) was refused", glyph_count, maximum_lines);
                _refused(state);
                return false; // the caller's leaf is refused, never measured at the width of every line
            }
            memcpy(copy, glyphs, sizeof(glyph_t) * glyph_count);
            layout_options_t options = {};
            options.truncate = truncate;
            options.maximum_lines = maximum_lines;
            uint32_t count = glyph_count;
            vector2_t size = {};
            float32_t minimum_width = 0.0f;
            uint32_t laid = 0;
            if (!_break_into(state, style, text, copy, &count, capacity, options, lines, maximum_lines, &size, &minimum_width, &laid))
            {
                return false;
            }
            *width = size.x;
            return true;
        }

        // ---- the public layout ---------------------------------------------------------------

        static uint32_t _newline_count(string_t text)
        {
            uint32_t count = 0;
            for (uint32_t index = 0; index < text.length; index++)
            {
                if (text.data[index] == '\n')
                {
                    count++;
                }
            }
            return count;
        }

        // **A span's room** (span_t::inset_*): the room before it added to its first glyph's advance and drawn that
        // far in, the room after to its last's - the first and last glyphs that stand on a line, a line break taking none -
        // so the breaker, `measure` and the hit test, which read advances, see it. Where the span opened on a glyph that
        // stands (`opened`), the pen took the room before as it began, so a tab in it stops past the room; one that opened
        // on a line break gives its room to the first glyph after it, whose tabs it does not move. The pen takes the room
        // after here, where no break followed the glyph that took it. A span with no glyph on a line has none.
        static void _span_inset(string_t text, glyph_t *glyphs, uint32_t count, float32_t before, float32_t after, bool opened, float32_t *pen)
        {
            uint32_t first = 0;
            while (first < count && (text.data[glyphs[first].cluster] == '\n' || text.data[glyphs[first].cluster] == '\r'))
            {
                first++;
            }
            if (first == count)
            {
                *pen -= opened ? before : 0.0f;
                return;
            }
            uint32_t last = count - 1;
            while (last > first && (text.data[glyphs[last].cluster] == '\n' || text.data[glyphs[last].cluster] == '\r'))
            {
                last--;
            }
            glyphs[first].advance += before;
            glyphs[first].offset.x += before;
            glyphs[last].advance += after;
            *pen += last == count - 1 ? after : 0.0f; // a break after it began the next line's pen at 0
        }

        paragraph_t layout(context_t context, const text_style_t &style, string_t text, const layout_options_t &options, allocator_t *allocator)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: layout: invalid context");
                return {};
            }
            _shaper_t base = {};
            if (!_shaper_init(&base, state, style, "layout"))
            {
                return {};
            }
            uint32_t codepoints = _codepoint_count(text);
            uint32_t glyph_capacity = codepoints + ELLIPSIS_GLYPHS * (1 + _newline_count(text)); // never 0: the ellipsis room
            glyph_t *glyphs = allocate_array<glyph_t>(allocator, glyph_capacity);
            if (!glyphs)
            {
                set_error("text: layout: the room for %u glyph(s) was refused", glyph_capacity);
                _refused(state);
                return {};
            }
            uint32_t count = 0;
            float32_t pen = 0.0f;
            if (options.span_count && options.spans)
            {
                // spans in order, the base style between them
                uint32_t offset = 0;
                for (uint32_t span_index = 0; span_index <= options.span_count; span_index++)
                {
                    uint32_t span_begin = span_index < options.span_count ? minimum(options.spans[span_index].byte_begin, text.length) : text.length;
                    uint32_t span_end = span_index < options.span_count ? minimum(options.spans[span_index].byte_end, text.length) : text.length;
                    if (span_begin > offset)
                    {
                        count += _shape_run(&base, style, {text.data + offset, span_begin - offset}, offset, glyphs + count, glyph_capacity - count, &pen);
                        offset = span_begin;
                    }
                    if (span_end > offset)
                    {
                        const span_t &span = options.spans[span_index];
                        float32_t before = maximum(span.inset_before, 0.0f);
                        float32_t after = maximum(span.inset_after, 0.0f);
                        bool opens = text.data[offset] != '\n' && text.data[offset] != '\r';
                        pen += opens ? before : 0.0f; // a tab inside the span stops past the room before it
                        uint32_t first = count;
                        _shaper_t shaper = {};
                        if (_shaper_init(&shaper, state, span.style, "layout"))
                        {
                            count += _shape_run(&shaper, span.style, {text.data + offset, span_end - offset}, offset, glyphs + count, glyph_capacity - count, &pen);
                        }
                        else
                        {
                            count += _shape_run(&base, style, {text.data + offset, span_end - offset}, offset, glyphs + count, glyph_capacity - count, &pen);
                        }
                        _span_inset(text, glyphs + first, count - first, before, after, opens, &pen);
                        offset = span_end;
                    }
                }
            }
            else
            {
                count = _shape_run(&base, style, text, 0, glyphs, glyph_capacity, &pen);
            }
            // **Not laid out is `{}`, its lines null**: a refusal of the glyphs, the classify, the lines or the
            // truncation frees what was had, and the refusal is said where it was made. Nothing outside these arrays was
            // written, so nothing else has to be put back.
            _classified_t classes = {};
            if (!_classify(state, text, glyphs, count, &classes))
            {
                free(allocator, glyphs, sizeof(glyph_t) * glyph_capacity);
                return {};
            }
            float32_t minimum = 0.0f;
            uint32_t opportunities = 0;
            _measure_pieces(classes, glyphs, &minimum, &opportunities);
            uint32_t line_capacity = (_breaks_per_grapheme(options.wrap) ? count : opportunities) + 2; // a token broken per grapheme can make a line of every glyph
            line_t *lines = allocate_array<line_t>(allocator, line_capacity);
            if (!lines)
            {
                set_error("text: layout: the room for %u line(s) was refused", line_capacity);
                _refused(state);
                free(allocator, glyphs, sizeof(glyph_t) * glyph_capacity);
                return {};
            }
            paragraph_t paragraph = {};
            uint32_t laid = 0;
            if (!_break_classified(state, style, text, glyphs, &count, glyph_capacity, options, lines, line_capacity, &paragraph.size, &paragraph.minimum_width, classes, &laid))
            {
                free(allocator, lines, sizeof(line_t) * line_capacity);
                free(allocator, glyphs, sizeof(glyph_t) * glyph_capacity);
                return {};
            }
            paragraph.glyphs = glyphs;
            paragraph.lines = lines;
            paragraph.line_count = laid;
            paragraph.glyph_count = count;
            paragraph.width = options.constrained || options.width > 0.0f ? maximum(options.width, 0.0f) : paragraph.size.x;
            paragraph.align = options.align;
            paragraph.face = style.face;
            paragraph.pixel_size = style.pixel_size;
            paragraph.glyph_capacity = glyph_capacity;
            paragraph.line_capacity = line_capacity;
            return paragraph;
        }

        void free_paragraph(paragraph_t *paragraph, allocator_t *allocator)
        {
            free(allocator, (void *)paragraph->glyphs, sizeof(glyph_t) * paragraph->glyph_capacity);
            free(allocator, (void *)paragraph->lines, sizeof(line_t) * paragraph->line_capacity);
            *paragraph = {};
        }

        vector2_t measure(context_t context, const text_style_t &style, string_t text, float32_t line_height)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: measure: invalid context");
                return {};
            }
            _face_t *face = _face(state, style.face);
            if (!face || !(style.pixel_size > 0.0f))
            {
                set_error("text: measure: the style has no valid face or size");
                return {};
            }
            // **What `layout` with no options answers, by being the same code**: the text shaped,
            // its widest line and its lines' heights - without the lines or the glyphs kept. There
            // was a second path here for a monospace face, columns times the face's advance and
            // one line tall, and it was a second definition of how wide text is: it counted the
            // spaces a line ends in, ran its columns and its tab stops across a line break, gave a
            // glyph from a fallback face the cell's width, a combining mark of the face's own a
            // whole cell, and an emboldened face's space - which has no ink and is not dilated -
            // the dilated one. Two doors onto one number may not disagree; there is one.
            // **A short text is shaped on the stack**, by the same shaper into a buffer the caller holds: a
            // label, a digit or a tick cannot be refused. A longer one takes its glyphs from the scratch arena, and a
            // refusal there is `{0, 0}` - which no text measures to, an empty one being one line tall - and said.
            uint32_t capacity = _codepoint_count(text);
            glyph_t stack[MEASURE_STACK_GLYPHS];
            glyph_t *glyphs = capacity <= MEASURE_STACK_GLYPHS ? stack : allocate_array<glyph_t>(allocator_temporary(), capacity);
            if (!glyphs)
            {
                set_error("text: measure: the room for %u glyph(s) was refused", capacity);
                _refused(state);
                return {};
            }
            _shaped_t shaped = {};
            if (!_shape_measured(state, style, text, glyphs, capacity, false, _line_height(state, line_height, "measure"), &shaped))
            {
                return {};
            }
            return {shaped.width, shaped.height};
        }

        float32_t minimum_width(context_t context, const text_style_t &style, string_t text)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: minimum_width: invalid context");
                return 0.0f;
            }
            uint32_t capacity = _codepoint_count(text);
            glyph_t *glyphs = allocate_array<glyph_t>(allocator_temporary(), capacity ? capacity : 1);
            if (!glyphs)
            {
                set_error("text: minimum_width: the room for %u glyph(s) was refused", capacity);
                _refused(state);
                return 0.0f;
            }
            _shaped_t shaped = {};
            if (!_shape_into(state, style, text, glyphs, capacity, &shaped))
            {
                return 0.0f; // a style with no face, or a refused classify: said where it was found
            }
            return shaped.minimum_width;
        }

        vector2_t line_position(const paragraph_t &paragraph, uint32_t line_index)
        {
            if (line_index >= paragraph.line_count)
            {
                return {};
            }
            const line_t &line = paragraph.lines[line_index];
            float32_t free = paragraph.width - line.width;
            float32_t x = 0.0f;
            if (paragraph.align == align_t::center)
            {
                x = floorf(free * 0.5f + 0.5f);
            }
            else if (paragraph.align == align_t::right)
            {
                x = free;
            }
            return {x, line.top};
        }

        // ---- hit testing -------------------------------------------------------------------

        uint32_t line_of(const paragraph_t &paragraph, uint32_t offset)
        {
            uint32_t found = 0;
            for (uint32_t line_index = 0; line_index < paragraph.line_count; line_index++)
            {
                if (paragraph.lines[line_index].byte_begin <= offset)
                {
                    found = line_index;
                }
                else
                {
                    break;
                }
            }
            return found;
        }

        rectangle_t caret_rectangle(const paragraph_t &paragraph, uint32_t offset)
        {
            if (paragraph.line_count == 0)
            {
                return {};
            }
            uint32_t line_index = line_of(paragraph, offset);
            const line_t &line = paragraph.lines[line_index];
            vector2_t origin = line_position(paragraph, line_index);
            float32_t x = origin.x;
            for (uint32_t glyph_index = line.glyph_begin; glyph_index < line.glyph_end; glyph_index++)
            {
                if (paragraph.glyphs[glyph_index].cluster >= offset)
                {
                    break;
                }
                x += paragraph.glyphs[glyph_index].advance;
            }
            return {x, line.top, 1.0f, line.ascent + line.descent};
        }

        // The line a height falls on: the first whose box's bottom is below it, and the last for
        // anything under them all - so with a line height a point in a line's leading is that line's. The one line choice of both hit tests - the nearest clamps to
        // the answer, the exact one then asks whether the point is inside it.
        static uint32_t _line_at_y(const paragraph_t &paragraph, float32_t y)
        {
            for (uint32_t candidate = 0; candidate < paragraph.line_count; candidate++)
            {
                const line_t &line = paragraph.lines[candidate];
                if (y < line.box_top + line.box_height)
                {
                    return candidate;
                }
            }
            return paragraph.line_count ? paragraph.line_count - 1 : 0;
        }

        // The text a paragraph was laid out from reaches past its last line: what the hit tests are told to trust.
        static void _hit_text_checked(const paragraph_t &paragraph, string_t text)
        {
            PYCO_ASSERT(paragraph.line_count == 0 || text.length >= paragraph.lines[paragraph.line_count - 1].byte_end);
            PYCO_UNUSED(paragraph); // read by the assert alone, which a release build compiles out
            PYCO_UNUSED(text);
        }

        // Whether a grapheme begins at `offset` of the text (its ends included): boundaries.cpp's one rule, asked both ways.
        static bool _grapheme_boundary(string_t text, uint32_t offset) { return offset == 0 || offset >= text.length || next_grapheme(text, previous_grapheme(text, offset)) == offset; }

        // The byte after a line's glyph `glyph_index` where a caret may stand: the next glyph's cluster that begins a grapheme,
        // else the line's end - so a sequence's or an accent's glyphs of no advance end no stop, a truncated line's mark
        // ends at the line's end, and a zero-width space, a grapheme of its own, keeps its stop.
        static uint32_t _stop_after(const paragraph_t &paragraph, string_t text, const line_t &line, uint32_t glyph_index)
        {
            for (uint32_t next = glyph_index + 1; next < line.glyph_end; next++)
            {
                uint32_t cluster = paragraph.glyphs[next].cluster;
                if (cluster >= line.byte_end)
                {
                    break;
                }
                if (_grapheme_boundary(text, cluster))
                {
                    return cluster;
                }
            }
            return line.byte_end;
        }

        // **The caret stops are the text's grapheme boundaries**, each at the pen after the glyphs
        // before it: a sequence drawn as one glyph is one stop wide whatever zero-advance glyphs its other codepoints keep,
        // a letter and its accent are one, and a zero-width space keeps its own two. The line's end is after all its
        // glyphs, a truncated line's mark included.
        uint32_t offset_at(const paragraph_t &paragraph, string_t text, vector2_t point)
        {
            if (paragraph.line_count == 0)
            {
                return 0;
            }
            _hit_text_checked(paragraph, text);
            uint32_t line_index = _line_at_y(paragraph, point.y);
            const line_t &line = paragraph.lines[line_index];
            float32_t pen = line_position(paragraph, line_index).x;
            uint32_t best = line.byte_begin;
            float32_t best_distance = fabsf(point.x - pen);
            for (uint32_t glyph_index = line.glyph_begin; glyph_index < line.glyph_end; glyph_index++)
            {
                pen += paragraph.glyphs[glyph_index].advance;
                uint32_t following = glyph_index + 1 < line.glyph_end ? paragraph.glyphs[glyph_index + 1].cluster : line.byte_end;
                if (following < line.byte_end && !_grapheme_boundary(text, following))
                {
                    continue; // inside a grapheme: no caret stands here
                }
                float32_t distance = fabsf(point.x - pen);
                if (distance < best_distance)
                {
                    best_distance = distance;
                    best = following;
                }
            }
            return best;
        }

        bool cluster_at(const paragraph_t &paragraph, string_t text, vector2_t point, uint32_t *begin, uint32_t *end)
        {
            if (paragraph.line_count == 0)
            {
                return false;
            }
            _hit_text_checked(paragraph, text);
            uint32_t line_index = _line_at_y(paragraph, point.y);
            const line_t &line = paragraph.lines[line_index];
            if (point.y < line.box_top || point.y >= line.box_top + line.box_height)
            {
                return false; // above the first line, or below the last
            }
            // Each glyph's box is half-open, [pen, pen + advance): a point on the edge between two
            // glyphs is the second's, the right edge of a line's last glyph is nobody's, and a
            // glyph with no advance is never under anything. What is under it runs from the
            // grapheme its bytes begin in to the next caret stop.
            float32_t pen = line_position(paragraph, line_index).x;
            for (uint32_t glyph_index = line.glyph_begin; glyph_index < line.glyph_end; glyph_index++)
            {
                float32_t advance = paragraph.glyphs[glyph_index].advance;
                if (point.x >= pen && point.x < pen + advance)
                {
                    uint32_t cluster = paragraph.glyphs[glyph_index].cluster;
                    *begin = _grapheme_boundary(text, cluster) ? cluster : previous_grapheme(text, cluster);
                    *end = _stop_after(paragraph, text, line, glyph_index);
                    return true;
                }
                pen += advance;
            }
            return false;
        }

        uint32_t range_rectangles(const paragraph_t &paragraph, string_t text, uint32_t begin, uint32_t end, rectangle_t *out, uint32_t capacity)
        {
            if (paragraph.line_count == 0)
            {
                return 0;
            }
            _hit_text_checked(paragraph, text);
            end = end > text.length ? text.length : end;
            if (begin >= end)
            {
                return 0;
            }
            // out to the grapheme stops around them, as a caret stands: a range inside a letter and its accent is the two
            begin = _grapheme_boundary(text, begin) ? begin : previous_grapheme(text, begin);
            end = _grapheme_boundary(text, end) ? end : next_grapheme(text, previous_grapheme(text, end));
            uint32_t count = 0;
            for (uint32_t line_index = 0; line_index < paragraph.line_count; line_index++)
            {
                const line_t &line = paragraph.lines[line_index];
                float32_t pen = line_position(paragraph, line_index).x;
                bool covered = false;
                float32_t left = 0.0f;
                float32_t right = 0.0f;
                for (uint32_t glyph_index = line.glyph_begin; glyph_index < line.glyph_end; glyph_index++)
                {
                    uint32_t cluster = paragraph.glyphs[glyph_index].cluster;
                    float32_t advance = paragraph.glyphs[glyph_index].advance;
                    if (cluster >= begin && cluster < end)
                    {
                        left = covered ? left : pen;
                        right = pen + advance;
                        covered = true;
                    }
                    pen += advance;
                }
                // a hard break's newline is a glyph of its line, of no advance: a range holding it alone - an empty line
                // inside a selection - covers the line at its end with no width, by the same walk
                if (!covered)
                {
                    continue;
                }
                if (out && count < capacity)
                {
                    out[count] = {left, line.box_top, right - left, line.box_height};
                }
                count++;
            }
            return count;
        }
    } // namespace text
} // namespace pyco
