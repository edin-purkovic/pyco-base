// sequences.cpp - emoji sequences: a cluster of several codepoints - a ZWJ family, a skin tone, a flag
// of two regional indicators, a keycap, a tag flag, a base and its VS16 - drawn as the one glyph its face makes of it.
// The shaper keeps one glyph per codepoint (its promise): the sequence's glyph on the first, a glyph that draws nothing
// at no advance on every other. A cluster no face makes one glyph of draws as its parts.
//
// **A font file's ligatures are read here**: GSUB lookup type 4 (and type 7 wrapping it) under the features ccmp, liga
// and rlig - Noto puts its sequences under ccmp - each lookup a pass over the cluster's glyphs, in lookup order, and a
// ligature set's ligatures tried in their order. Lock-free over the font's bytes, every count clamped (`_count_within`).
// Contextual lookups (types 5 and 6) and the single and multiple ones are not applied; Noto's deletions of the
// joiners are replaced by removing, before matching, a joiner or selector the face does not map.
//
// **A system face's sequences are the system's**: Apple's are in AAT `morx`, not GSUB, so CoreText shapes the cluster;
// its answers are kept per face and sequence, a bounded table cleared whole when full or when the languages change.

#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace text
    {
        constexpr uint32_t LIGATURE_GLYPHS_MAXIMUM = SEQUENCE_CODEPOINTS_MAXIMUM;
        constexpr uint32_t LIGATURE_LOOKUPS_MAXIMUM = 64; // ccmp, liga and rlig's lookups read; a font with more is read as far as this

        // One more record read; false once the budget is spent (and from then on).
        static bool _spend(_ligature_work_t *work)
        {
            if (work->examined >= LIGATURE_RECORDS_BUDGET)
            {
                work->exhausted = true;
                return false;
            }
            work->examined++;
            return true;
        }

        // Where a coverage table puts a glyph: its index, or NO_ENTRY where it does not cover it - both formats by binary
        // search, each step spent from the budget.
        static uint32_t _coverage_index(const _font_bytes_t &font, uint32_t coverage, uint32_t glyph, _ligature_work_t *work)
        {
            uint32_t format = _u16_at(font, coverage);
            if (format == 1)
            {
                uint32_t count = _count_within(font, coverage + 4, 2, _u16_at(font, coverage + 2));
                uint32_t low = 0;
                uint32_t high = count;
                while (low < high && _spend(work))
                {
                    uint32_t middle = low + (high - low) / 2;
                    uint32_t found = _u16_at(font, coverage + 4 + 2 * middle);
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
                        return middle;
                    }
                }
                return NO_ENTRY;
            }
            if (format == 2)
            {
                uint32_t count = _count_within(font, coverage + 4, 6, _u16_at(font, coverage + 2));
                uint32_t low = 0;
                uint32_t high = count;
                while (low < high && _spend(work)) // the ranges are sorted by their first glyph
                {
                    uint32_t middle = low + (high - low) / 2;
                    uint32_t at = coverage + 4 + 6 * middle;
                    uint32_t first = _u16_at(font, at);
                    uint32_t last = _u16_at(font, at + 2);
                    if (glyph < first)
                    {
                        high = middle;
                    }
                    else if (glyph > last)
                    {
                        low = middle + 1;
                    }
                    else
                    {
                        return _u16_at(font, at + 4) + (glyph - first);
                    }
                }
            }
            return NO_ENTRY;
        }

        // The lookups of the features ccmp, liga and rlig under the default script's default language (DFLT, else the
        // first script), sorted and without repeats: the order a shaper applies them in. -> how many.
        static uint32_t _ligature_lookups(const _font_bytes_t &font, uint32_t gsub, uint32_t *lookups)
        {
            uint32_t scripts = gsub + _u16_at(font, gsub + 4);
            uint32_t features = gsub + _u16_at(font, gsub + 6);
            uint32_t script_count = _count_within(font, scripts + 2, 6, _u16_at(font, scripts));
            uint32_t script = 0;
            for (uint32_t index = 0; index < script_count; index++)
            {
                uint32_t record = scripts + 2 + 6 * index;
                if (index == 0 || memcmp(font.data + record, "DFLT", 4) == 0)
                {
                    script = scripts + _u16_at(font, record + 4);
                }
                if (memcmp(font.data + record, "DFLT", 4) == 0)
                {
                    break;
                }
            }
            uint32_t language = script ? _u16_at(font, script) : 0;
            if (!script || !language)
            {
                return 0;
            }
            language += script;
            uint32_t feature_count = _u16_at(font, features);
            uint32_t index_count = _count_within(font, language + 6, 2, _u16_at(font, language + 4));
            uint32_t count = 0;
            for (uint32_t index = 0; index < index_count; index++)
            {
                uint32_t feature_index = _u16_at(font, language + 6 + 2 * index);
                uint32_t record = features + 2 + 6 * feature_index;
                if (feature_index >= feature_count || record > font.size || font.size - record < 6)
                {
                    continue;
                }
                if (memcmp(font.data + record, "ccmp", 4) != 0 && memcmp(font.data + record, "liga", 4) != 0 && memcmp(font.data + record, "rlig", 4) != 0)
                {
                    continue;
                }
                uint32_t feature = features + _u16_at(font, record + 4);
                uint32_t lookup_count = _count_within(font, feature + 4, 2, _u16_at(font, feature + 2));
                for (uint32_t lookup = 0; lookup < lookup_count && count < LIGATURE_LOOKUPS_MAXIMUM; lookup++)
                {
                    uint32_t value = _u16_at(font, feature + 4 + 2 * lookup);
                    uint32_t position = 0;
                    while (position < count && lookups[position] < value)
                    {
                        position++;
                    }
                    if (position < count && lookups[position] == value)
                    {
                        continue;
                    }
                    memmove(lookups + position + 1, lookups + position, sizeof(uint32_t) * (count - position));
                    lookups[position] = value;
                    count++;
                }
            }
            return count;
        }

        // One ligature subtable (format 1) at `glyphs[at]`: true and the glyphs replaced where one of its ligatures matches.
        static bool _ligature_at(const _font_bytes_t &font, uint32_t subtable, uint32_t *glyphs, uint32_t *count, uint32_t at, _ligature_work_t *work)
        {
            if (_u16_at(font, subtable) != 1)
            {
                return false;
            }
            uint32_t covered = _coverage_index(font, subtable + _u16_at(font, subtable + 2), glyphs[at], work);
            uint32_t set_count = _count_within(font, subtable + 6, 2, _u16_at(font, subtable + 4));
            if (covered == NO_ENTRY || covered >= set_count)
            {
                return false;
            }
            uint32_t set = subtable + _u16_at(font, subtable + 6 + 2 * covered);
            uint32_t ligature_count = _count_within(font, set + 2, 2, _u16_at(font, set));
            for (uint32_t index = 0; index < ligature_count && _spend(work); index++)
            {
                uint32_t ligature = set + _u16_at(font, set + 2 + 2 * index);
                uint32_t components = _u16_at(font, ligature + 2);
                if (components == 0 || at + components > *count || _count_within(font, ligature + 4, 2, components - 1) < components - 1)
                {
                    continue;
                }
                bool matches = true;
                for (uint32_t component = 1; component < components && matches; component++)
                {
                    matches = _u16_at(font, ligature + 4 + 2 * (component - 1)) == glyphs[at + component];
                }
                if (!matches)
                {
                    continue;
                }
                glyphs[at] = _u16_at(font, ligature);
                memmove(glyphs + at + 1, glyphs + at + components, sizeof(uint32_t) * (*count - at - components));
                *count -= components - 1;
                return true;
            }
            return false;
        }

        uint32_t _gsub_ligature(const _font_bytes_t &font, uint32_t gsub, const uint32_t *source, uint32_t source_count, _ligature_work_t *work)
        {
            *work = {};
            if (!gsub || source_count == 0 || source_count > LIGATURE_GLYPHS_MAXIMUM)
            {
                return 0;
            }
            uint32_t glyphs[LIGATURE_GLYPHS_MAXIMUM];
            memcpy(glyphs, source, sizeof(uint32_t) * source_count);
            uint32_t count = source_count;
            uint32_t lookups[LIGATURE_LOOKUPS_MAXIMUM];
            uint32_t lookup_count = _ligature_lookups(font, gsub, lookups);
            uint32_t list = gsub + _u16_at(font, gsub + 8);
            uint32_t list_count = _count_within(font, list + 2, 2, _u16_at(font, list));
            for (uint32_t index = 0; index < lookup_count && count > 1; index++)
            {
                if (lookups[index] >= list_count)
                {
                    continue;
                }
                uint32_t lookup = list + _u16_at(font, list + 2 + 2 * lookups[index]);
                uint32_t type = _u16_at(font, lookup);
                uint32_t subtable_count = _count_within(font, lookup + 6, 2, _u16_at(font, lookup + 4));
                for (uint32_t at = 0; at < count && !work->exhausted; at++)
                {
                    for (uint32_t subtable_index = 0; subtable_index < subtable_count && _spend(work); subtable_index++)
                    {
                        uint32_t subtable = lookup + _u16_at(font, lookup + 6 + 2 * subtable_index);
                        if (type == 7) // an extension: the subtable it wraps, at a 32-bit offset from it
                        {
                            if (_u16_at(font, subtable + 2) != 4)
                            {
                                continue;
                            }
                            subtable += _u32_at(font, subtable + 4);
                        }
                        else if (type != 4)
                        {
                            continue;
                        }
                        if (_ligature_at(font, subtable, glyphs, &count, at, work))
                        {
                            break;
                        }
                    }
                }
            }
            return count == 1 && !work->exhausted ? glyphs[0] : 0;
        }

        static uint64_t _sequence_hash(uint32_t face, const uint32_t *codepoints, uint32_t count)
        {
            uint64_t hash = 14695981039346656037ull ^ face; // FNV-1a over the face and the codepoints
            for (uint32_t index = 0; index < count; index++)
            {
                hash = (hash ^ codepoints[index]) * 1099511628211ull;
            }
            return hash ? hash : 1;
        }

        void _sequences_clear(_text_context_t *state)
        {
            list_clear(&state->sequences);
            map_clear(&state->sequence_index);
        }

        // A system face's answer, kept: looked up by the hash and checked against the codepoints, so a collision is asked
        // again rather than answered with another sequence's glyph; a full table is cleared whole before the next answer.
        // **Every touch of the table is under the context's mutex** - the lookup, the insert, the whole clear (here at
        // capacity, and in set_languages) - and a found glyph is copied out before the mutex goes, so no pointer into the
        // table outlives it: a clear by another thread between the ask and the insert only means the answer is kept in
        // the new table. CoreText is asked with the mutex let go: a CTLine is this thread's alone.
        static uint32_t _system_sequence_kept(_text_context_t *state, _face_t *root, const uint32_t *codepoints, uint32_t count)
        {
            uint64_t key = _sequence_hash(root->index, codepoints, count);
            lock(state->mutex);
            const uint32_t *found = map_get(&state->sequence_index, key);
            bool collided = found != nullptr; // read now: no pointer into the table is kept past the mutex
            if (found)
            {
                const _sequence_entry_t &entry = state->sequences.data[*found];
                if (entry.face == root->index && entry.count == count && memcmp(entry.codepoints, codepoints, sizeof(uint32_t) * count) == 0)
                {
                    uint32_t glyph = entry.glyph;
                    unlock(state->mutex);
                    return glyph;
                }
            }
            unlock(state->mutex);
            uint32_t glyph = _system_sequence_glyph(root->system_font, codepoints, count); // asked outside the mutex: a CTLine is this thread's
            lock(state->mutex);
            if (!collided && !map_get(&state->sequence_index, key)) // nobody answered it meanwhile; a collision is never kept
            {
                if (state->sequences.length >= SEQUENCE_CACHE_CAPACITY)
                {
                    _sequences_clear(state);
                }
                // A cache: refused room keeps nothing, and the glyph is answered all the same.
                _sequence_entry_t *entry = list_push_zeroed(&state->sequences);
                if (entry)
                {
                    entry->face = root->index;
                    entry->count = count;
                    memcpy(entry->codepoints, codepoints, sizeof(uint32_t) * count);
                    entry->glyph = glyph;
                    if (!map_set(&state->sequence_index, key, state->sequences.length - 1))
                    {
                        state->sequences.length--; // the entry no key finds goes with it
                    }
                }
            }
            unlock(state->mutex);
            return glyph;
        }

        uint32_t _sequence_glyph(_text_context_t *state, _face_t *face, const uint32_t *codepoints, uint32_t count)
        {
            if (count < 2 || count > SEQUENCE_CODEPOINTS_MAXIMUM)
            {
                return 0;
            }
            _face_t *root = _root_face(state, face);
            if (root->outlines == _outlines_t::system)
            {
                return _system_sequence_kept(state, root, codepoints, count);
            }
            // the face's glyphs for the cluster: a joiner, selector or tag it does not map removed, any other it lacks
            // and the cluster is not its to draw whole
            uint32_t glyphs[SEQUENCE_CODEPOINTS_MAXIMUM];
            uint32_t glyph_count = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t glyph = _glyph_index_of(state, face, codepoints[index]);
                if (glyph)
                {
                    glyphs[glyph_count++] = glyph;
                }
                else if (!_sequence_ignorable(codepoints[index]))
                {
                    return 0;
                }
            }
            if (glyph_count == 1)
            {
                return glyphs[0]; // a base and the selectors it does not map: the base's own glyph (☺ and its VS16)
            }
            _ligature_work_t work = {};
            uint32_t ligature = _gsub_ligature({root->data, (uint32_t)root->size}, root->tables.gsub, glyphs, glyph_count, &work);
            if (work.exhausted)
            {
                lock(state->mutex); // the flag is written under it, so it is read under it: two threads may run out at once
                if (!root->said_ligature_budget)
                {
                    root->said_ligature_budget = true;
                    log_warn("text: face %u: a sequence's ligature match read past LIGATURE_RECORDS_BUDGET (%u records): drawn as its parts (said once a face)", root->index, LIGATURE_RECORDS_BUDGET);
                }
                unlock(state->mutex);
            }
            return ligature;
        }
    } // namespace text
} // namespace pyco
