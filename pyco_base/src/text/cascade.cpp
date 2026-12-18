// cascade.cpp - the system's cascade: the face the system shows a codepoint in when none of the
// app's faces has it, asked after the app's own chain misses (layout.cpp's `_resolve_glyph`). Asked per base face - the
// style's face itself, derived or not, of its root's source at its own weight and slant - and under the context's
// languages, of the platform's text system (system_face.cpp); the answer's face opened once and found again by its
// identity.
//
// **Real weights before synthetic ones.** A bold or an oblique base asks at its own weight and slant, so a bold line's
// 直 is a real bold where the system has one (PingFang is variable from 100 to 600); `emboldened_face` or `oblique_face`
// is applied to the answer only where its own traits fall short of what was asked.
//
// **Keyed by the base face itself**, never by its root and a bold-or-not: a synthesised answer carries the base's own
// weight and slant, so two bolds of one face at two weights hold two tables, and neither decides the other's glyphs.
// Derived faces are canonical per (source, weight, slant), so a base face is one weight and one slant.
//
// **The answers are read lock-free**, as a face's cmap is: a table per base face - by presentation, plane, block
// and entry - each level allocated on its first miss, under the mutex, and published by its flag; an entry is written
// with a release and read with an acquire. A base that misses only in the BMP holds one plane. A miss asks the platform
// under the mutex; past MAXIMUM_FACES an answer is none, the box draws, and the log says so once. No face is ever evicted.

#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace text
    {
        uint32_t _cascade_pick(const _cascade_candidate_t *candidates, uint32_t count, uint32_t codepoint, _presentation_t presentation, _candidate_holds_t holds, void *user_data)
        {
            for (uint32_t candidate = 0; candidate < count; candidate++)
            {
                if (presentation == _presentation_t::text && candidates[candidate].color)
                {
                    continue; // text presentation is never a color face
                }
                if (holds(user_data, candidate, codepoint))
                {
                    return candidate;
                }
            }
            return NO_ENTRY;
        }

        // The entry for a codepoint, lock-free: 0 when any level is not published yet, or the codepoint not asked.
        static int32_t _entry_of(const _text_context_t *state, uint32_t base, _presentation_t presentation, uint32_t codepoint)
        {
            if (!atomic_load(&state->cascade_ready[base]))
            {
                return 0;
            }
            const _cascade_t *cascade = state->cascades[base];
            uint32_t plane = codepoint >> 16;
            uint32_t block = (codepoint & 0xffffu) / CMAP_BLOCK;
            if (!atomic_load(&cascade->ready[(uint32_t)presentation][plane]))
            {
                return 0;
            }
            const _cascade_plane_t *planes = cascade->planes[(uint32_t)presentation][plane];
            if (!atomic_load(&planes->ready[block]))
            {
                return 0;
            }
            return atomic_load(&planes->blocks[block]->entries[codepoint % CMAP_BLOCK]);
        }

        // Mutex held. Where the entry is written: every level made and published on the way. Null when a level's room was
        // refused: nothing published, and asked again on the next miss.
        static atomic_int32_t *_entry_slot(_text_context_t *state, _cascade_t *cascade, _presentation_t presentation, uint32_t codepoint)
        {
            uint32_t plane = codepoint >> 16;
            uint32_t block = (codepoint & 0xffffu) / CMAP_BLOCK;
            if (!atomic_load(&cascade->ready[(uint32_t)presentation][plane]))
            {
                _cascade_plane_t *made = allocate_struct<_cascade_plane_t>(state->allocator);
                if (!made)
                {
                    return nullptr;
                }
                cascade->planes[(uint32_t)presentation][plane] = made;
                atomic_store(&cascade->ready[(uint32_t)presentation][plane], 1);
            }
            _cascade_plane_t *planes = cascade->planes[(uint32_t)presentation][plane];
            if (!atomic_load(&planes->ready[block]))
            {
                _cascade_block_t *made = allocate_struct<_cascade_block_t>(state->allocator);
                if (!made)
                {
                    return nullptr;
                }
                planes->blocks[block] = made;
                atomic_store(&planes->ready[block], 1);
            }
            return &planes->blocks[block]->entries[codepoint % CMAP_BLOCK];
        }

        // Mutex held. The answer's face at the base's weight and slant: the face itself where its traits are what was
        // asked, else a synthesised bold, an oblique, or both, of it - canonical per source, weight and slant, so the same
        // face each time. NO_ENTRY past MAXIMUM_FACES.
        static uint32_t _answer_face_locked(_text_context_t *state, _cascade_answer_t *answer, const _face_t *base)
        {
            face_t face = {};
            if (!_load_cascade_face_locked(state, answer, &face))
            {
                return NO_ENTRY;
            }
            if (base->weight > 0.0f && !answer->bold)
            {
                face = emboldened_face(state->self, face, base->weight);
            }
            if (handle_is_valid(face.handle) && base->slant != 0.0f && !answer->italic)
            {
                face = oblique_face(state->self, face, base->slant);
            }
            _face_t *record = _face(state, face);
            return record ? record->index : NO_ENTRY;
        }

        // Mutex held. The cascade for a base face, made on its first miss: its root's source asked at the base's own traits.
        static _cascade_t *_cascade_of(_text_context_t *state, _face_t *base)
        {
            if (atomic_load(&state->cascade_ready[base->index]))
            {
                return state->cascades[base->index];
            }
            _face_t *root = _root_face(state, base);
            char family[128] = {};
            _face_family(root, family, sizeof(family)); // a file face's, with outlines or without; a system face says none
            _cascade_t *cascade = allocate_struct<_cascade_t>(state->allocator);
            if (!cascade)
            {
                return nullptr; // refused: nothing published, made again on the next miss
            }
            cascade->platform = _system_cascade_create(state->allocator, root->outlines == _outlines_t::system ? root->system_font : nullptr, root->monospace, base->weight > 0.0f, base->slant != 0.0f, family, state->languages);
            state->cascades[base->index] = cascade;
            atomic_store(&state->cascade_ready[base->index], 1);
            return cascade;
        }

        uint32_t _cascade_glyph(_text_context_t *state, _face_t *base, uint32_t codepoint, _presentation_t presentation, _face_t **out_face)
        {
            if (state->no_system_fallback || codepoint > 0x10ffffu)
            {
                return 0;
            }
            int32_t entry = _entry_of(state, base->index, presentation, codepoint);
            if (entry == 0)
            {
                // **A refusal is the box for this ask alone, and is kept for no one**: a cascade or a level
                // whose room was refused, or an answered face whose load was - told by the context's count moving - stores
                // nothing, so the codepoint is asked again. A face the pool has no room for keeps its CASCADE_NONE.
                lock(state->mutex);
                uint32_t refusals_before = (uint32_t)atomic_load(&state->refusals);
                _cascade_t *cascade = _cascade_of(state, base);
                atomic_int32_t *slot = cascade ? _entry_slot(state, cascade, presentation, codepoint) : nullptr;
                if (!slot)
                {
                    set_error("text: the room to look up U+%04X in the system's cascade was refused", codepoint);
                    _refused(state);
                    unlock(state->mutex);
                    return 0;
                }
                entry = atomic_load(slot);
                if (entry == 0) // asked by no other thread while this one waited for the mutex
                {
                    entry = CASCADE_NONE;
                    _cascade_answer_t answer = {};
                    state->cascade_asks++;
                    if (cascade->platform && _system_cascade_answer(state->allocator, cascade->platform, codepoint, presentation, &answer))
                    {
                        uint32_t index = _answer_face_locked(state, &answer, base);
                        if (index != NO_ENTRY)
                        {
                            entry = (int32_t)index + 1;
                        }
                        else if ((uint32_t)atomic_load(&state->refusals) != refusals_before)
                        {
                            entry = 0; // the face's room was refused, and said: asked again next time
                        }
                        else if (!state->said_pool_full)
                        {
                            state->said_pool_full = true;
                            log_warn("text: the system's face for U+%04X is not loaded - %s; such codepoints draw the box (said once)", codepoint, error());
                        }
                        _system_answer_release(state->allocator, &answer);
                    }
                    if (entry != 0)
                    {
                        atomic_store(slot, entry);
                    }
                }
                unlock(state->mutex);
            }
            if (entry <= 0)
            {
                return 0;
            }
            _face_t *face = &state->faces.items[entry - 1];
            uint32_t glyph = _glyph_index_of(state, face, codepoint);
            if (glyph)
            {
                *out_face = face;
            }
            return glyph;
        }

        void _cascades_free(_text_context_t *state)
        {
            for (uint32_t base = 0; base < MAXIMUM_FACES; base++)
            {
                if (!atomic_load(&state->cascade_ready[base]))
                {
                    continue;
                }
                _cascade_t *cascade = state->cascades[base];
                for (uint32_t presentation = 0; presentation < PRESENTATIONS; presentation++)
                {
                    for (uint32_t plane = 0; plane < CASCADE_PLANES; plane++)
                    {
                        if (!atomic_load(&cascade->ready[presentation][plane]))
                        {
                            continue;
                        }
                        _cascade_plane_t *planes = cascade->planes[presentation][plane];
                        for (uint32_t block = 0; block < CASCADE_PLANE_BLOCKS; block++)
                        {
                            if (atomic_load(&planes->ready[block]))
                            {
                                free(state->allocator, planes->blocks[block], sizeof(_cascade_block_t));
                            }
                        }
                        free(state->allocator, planes, sizeof(_cascade_plane_t));
                    }
                }
                if (cascade->platform)
                {
                    _system_cascade_release(state->allocator, cascade->platform);
                }
                free(state->allocator, cascade, sizeof(_cascade_t));
                state->cascades[base] = nullptr;
                atomic_store(&state->cascade_ready[base], 0);
            }
        }

        void set_languages(context_t context, const char *languages)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: set_languages: invalid context");
                return;
            }
            lock(state->mutex);
            if (_set_languages_locked(state, languages)) // refused, the languages before stand, and so do their answers
            {
                _cascades_free(state);
                _sequences_clear(state); // the system's answers were under the languages before
            }
            unlock(state->mutex);
        }

        bool _set_languages_locked(_text_context_t *state, const char *languages)
        {
            char preferred[512] = {};
            if (!languages)
            {
                _system_languages(preferred, sizeof(preferred));
                languages = preferred;
            }
            // The new list had before the old one goes: refused, the old one stands, said and counted.
            uint32_t bytes = (uint32_t)strlen(languages) + 1;
            char *copy = (char *)allocate(state->allocator, bytes, 1);
            if (!copy)
            {
                set_error("text: the room for the languages \"%s\" was refused: the ones before stand", languages);
                _refused(state);
                return false;
            }
            memcpy(copy, languages, bytes);
            if (state->languages)
            {
                free(state->allocator, state->languages, state->languages_bytes);
            }
            state->languages = copy;
            state->languages_bytes = bytes;
            return true;
        }

        uint64_t _system_fallback_asks(context_t context)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                return 0;
            }
            lock(state->mutex);
            uint64_t asks = state->cascade_asks;
            unlock(state->mutex);
            return asks;
        }
    } // namespace text
} // namespace pyco
