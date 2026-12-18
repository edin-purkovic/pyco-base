// diff.cpp - two texts compared: the lines that changed, and the exact edits that make the one the
// other. A histogram over interned lines, with a linear-space Myers behind it bounded by a cost -
// never a clock, so the answer is the same on every machine and every run - and every group of
// changed lines slid to where a person reads it; lines aligned by their text without the white
// space at either end (VS Code's), every aligned pair whose bytes differ refined exactly; and the
// words inside a changed block of lines. Pure: bytes in, ranges out, nothing of an editor, no
// state - the string form is safe on any thread.
//
// Three parts, three sources. The histogram is ported from git's xdiff/xhistogram.c at
// 8d1b215c0151, itself from JGit, under the Eclipse Distribution License 1.0: its notice follows,
// and THIRD-PARTY-NOTICES.txt carries it for a binary. Myers' search is the paper's - Eugene W.
// Myers, "An O(ND) Difference Algorithm and Its Variations", Algorithmica 1 (1986), the
// linear-space refinement of its section 4b. The paper has no bound: past the cost, a split settles
// for the furthest point either path reached, as git's xdiff does too. The sliders take git's ideas
// - slide each group both ways, taking in what it meets; beside the other side's change where it
// can be; else judged by the indentation at its edges, by two of its indent heuristic's measures:
// the depth of the first line below an edge with blank lines skipped, and an edge cut just above a
// line that ends a deeper block. The rest of the score, its order and the code are this file's.
//
// The histogram's notice, as xhistogram.c carries it:
//
// Copyright (C) 2010, Google Inc.
// and other copyright owners as documented in JGit's IP log.
//
// This program and the accompanying materials are made available
// under the terms of the Eclipse Distribution License v1.0 which
// accompanies this distribution, is reproduced below, and is
// available at http://www.eclipse.org/org/documents/edl-v10.php
//
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or
// without modification, are permitted provided that the following
// conditions are met:
//
// - Redistributions of source code must retain the above copyright
//   notice, this list of conditions and the following disclaimer.
//
// - Redistributions in binary form must reproduce the above
//   copyright notice, this list of conditions and the following
//   disclaimer in the documentation and/or other materials provided
//   with the distribution.
//
// - Neither the name of the Eclipse Foundation, Inc. nor the
//   names of its contributors may be used to endorse or promote
//   products derived from this software without specific prior
//   written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND
// CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES,
// INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
// OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR
// CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
// NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
// LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
// CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
// STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF
// ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

#include "internal.h"
#include <string.h> // memset, memchr, memcmp

namespace pyco
{
    namespace text
    {
        // The histogram's chain (xhistogram.c's MAX_CHAIN_LEN): a region whose common lines all occur
        // more often than this goes to Myers.
        constexpr uint32_t _HISTOGRAM_CHAIN = 64;
        // Myers' cost bound: the edits each path of a split searches from its corner before the split
        // settles for the furthest point either reached. A count, never a clock: a box whose shortest
        // path is at most twice this many edits is always answered exactly.
        constexpr int64_t _MYERS_COST = 1024;
        // The sliders' reach: the places of a group's range that are scored - the lowest ones - and
        // how many lines down past blank ones an edge's first line with something on it is looked for.
        constexpr uint32_t _SLIDE_PLACES = 64;
        constexpr uint32_t _SLIDE_REACH = 16;
        // A line's depth: a tab to the next multiple of _TAB_COLUMNS and any other white space one
        // column, read from _DEPTH_READ of its first bytes at most - a line whose white space runs
        // past them is as deep as they make it.
        constexpr int64_t _TAB_COLUMNS = 8;
        constexpr uint32_t _DEPTH_READ = 256;
        constexpr uint32_t _NO_ID = UINT32_MAX;
        // The histogram's work bound: the lines its passes look at, counted across
        // every pass, against this times (n + m) log2(n + m). An anchor near an edge leaves a region
        // nearly as large as before, and a pass costs its region, so a run of such anchors is
        // quadratic; past the bound the rest goes to Myers, which its own cost bounds. No input of
        // git's, nor of the cases', comes near it.
        constexpr uint64_t _HISTOGRAM_BUDGET = 4;

        // ---- what the diff reads ---------------------------------------------------------------

        // A string, or a buffer read in place - a chunk at a time, so reading on is a step and only
        // a jump back locates again. Every byte is read by its offset, which is what makes the two
        // forms one algorithm. Three readers, so that the scan through the lines, the reading of
        // each line's key behind it and the comparison with a representative met earlier never move
        // each other's chunk.
        struct _diff_reader_t
        {
            buffer_cursor_t cursor; // where the chunk after `chunk` comes from
            uint32_t chunk_begin;
            string_t chunk;
        };

        struct _diff_text_t
        {
            string_t text;          // the string form
            const buffer_t *buffer; // the buffer form
            uint32_t length;
            _diff_reader_t scan;           // the lines, front to back - and everything read after them
            _diff_reader_t key;            // each line's key, just behind the scan
            _diff_reader_t representative; // the key a new one is compared with, anywhere before it
        };

        // Chunks walked forward at most before a jump ahead locates instead.
        constexpr uint32_t _DIFF_CHUNKS_WALKED = 4;

        static char _read(_diff_text_t *source, _diff_reader_t *reader, uint32_t offset)
        {
            if (!source->buffer)
            {
                return source->text.data[offset];
            }
            if (offset < reader->chunk_begin || offset - reader->chunk_begin >= reader->chunk.length)
            {
                // Forward from where it is, a few chunks at most; anywhere else, located.
                uint32_t walked = 0;
                bool on = reader->chunk.length && offset >= reader->chunk_begin;
                while (on && offset - reader->chunk_begin >= reader->chunk.length && walked < _DIFF_CHUNKS_WALKED)
                {
                    uint32_t next = reader->chunk_begin + reader->chunk.length;
                    string_t chunk = {};
                    on = buffer_next_chunk(&reader->cursor, &chunk);
                    reader->chunk = chunk;
                    reader->chunk_begin = next;
                    walked++;
                }
                if (!on || offset - reader->chunk_begin >= reader->chunk.length)
                {
                    reader->cursor = buffer_chunks(*source->buffer, offset, source->length);
                    reader->chunk = {};
                    buffer_next_chunk(&reader->cursor, &reader->chunk);
                    reader->chunk_begin = offset;
                }
            }
            return reader->chunk.data[offset - reader->chunk_begin];
        }

        // The string form's byte read where it is asked, so a loop over a string's bytes is a loop and
        // never a call a byte.
        static char _byte(_diff_text_t *source, uint32_t offset) { return source->buffer ? _read(source, &source->scan, offset) : source->text.data[offset]; }

        static bool _white(char character) { return character == ' ' || character == '\t' || character == '\r' || character == '\n' || character == '\v' || character == '\f'; }

        static bool _continuation(char character) { return ((uint8_t)character & 0xc0) == 0x80; }

        // ---- the lines ---------------------------------------------------------------------------

        // git's records: a line is its bytes and its break; a text ending in a break has no empty
        // line after it, and an empty text has none at all. Nothing is kept of a line but where it
        // begins - its end is where the next begins - and what is asked of it
        // again is found again by these two, which the scan and every later reader share.

        // A line from `begin`: where it ends, its break included, and its key - its bytes without
        // the white space at either end, what lines are aligned by. A blank line's key is empty, at
        // the end of its leading spaces and tabs, so its break is what follows the key, as every
        // other line's is.
        static void _line_bounds(_diff_text_t *source, uint32_t begin, uint32_t *end, uint32_t *key_begin, uint32_t *key_end)
        {
            uint32_t at = begin;
            uint32_t first = _NO_ID;
            uint32_t last = at;
            while (at < source->length)
            {
                char character = _byte(source, at++);
                if (!_white(character))
                {
                    first = first == _NO_ID ? at - 1 : first;
                    last = at;
                }
                if (character == '\n')
                {
                    break;
                }
            }
            *end = at;
            if (first != _NO_ID)
            {
                *key_begin = first;
                *key_end = last;
                return;
            }
            uint32_t leading = begin;
            while (leading < at && (_byte(source, leading) == ' ' || _byte(source, leading) == '\t'))
            {
                leading++;
            }
            *key_begin = *key_end = leading;
        }

        // How many lines a text has, by git's count, before any is read: its line feeds, and one
        // more for a last line with no break - so every array a line has is made once, exactly.
        static uint32_t _line_count(_diff_text_t *source)
        {
            if (!source->length)
            {
                return 0;
            }
            uint32_t feeds = 0;
            if (source->buffer)
            {
                feeds = buffer_line_count(*source->buffer) - 1;
            }
            else
            {
                for (const char *at = source->text.data, *end = source->text.data + source->length; (at = (const char *)memchr(at, '\n', (size_t)(end - at))) != nullptr; at++)
                {
                    feeds++;
                }
            }
            return feeds + (_byte(source, source->length - 1) == '\n' ? 0 : 1);
        }

        // ---- interning ---------------------------------------------------------------------------

        struct _diff_item_t // the bytes of one side's text an item is compared by
        {
            uint32_t begin, end;
        };

        static bool _items_equal(_diff_text_t *first_source, _diff_item_t first, _diff_text_t *second_source, _diff_item_t second)
        {
            if (first.end - first.begin != second.end - second.begin)
            {
                return false;
            }
            for (uint32_t index = 0; index < first.end - first.begin; index++)
            {
                if (_byte(first_source, first.begin + index) != _byte(second_source, second.begin + index))
                {
                    return false;
                }
            }
            return true;
        }

        // **Equal keys share an id**, dense from 0, so the comparisons below are of integers:
        // an open table of 8-byte slots - the id and 32 bits of the key's hash, which place it
        // and turn away nearly every other key before a byte is read - grown with the distinct keys
        // to a load of at most a half, and for each distinct key its representative, where its bytes
        // are, the first met. A key is hashed with wyhash_64 and compared with a representative only
        // on equal hash bits.
        struct _intern_slot_t
        {
            uint32_t id;       // _NO_ID: an empty slot
            uint32_t fragment; // the key's hash, its low 32 bits: where it goes in a table of any size up to 2^32
        };

        struct _intern_representative_t
        {
            uint32_t side, begin, length;
        };

        struct _interner_t
        {
            _diff_text_t *sources[2];
            _intern_slot_t *slots;
            uint32_t capacity;                                // a power of two
            list_t<_intern_representative_t> representatives; // by id
            allocator_t *allocator;
            bool *refused; // the diff's: set at a refused allocation, and nothing interned after it
        };

        constexpr uint32_t _INTERN_FIRST_CAPACITY = 16;

        // `most`: how many keys there can be at most, when that is known and small - a changed block's
        // tokens - so the table never grows; 0 for the lines, whose distinct ones are not known and
        // whose table grows with them.
        static void _intern_init(_interner_t *interner, _diff_text_t *sources[2], uint32_t most, allocator_t *allocator, bool *refused)
        {
            *interner = {};
            interner->sources[0] = sources[0];
            interner->sources[1] = sources[1];
            interner->allocator = allocator;
            interner->refused = refused;
            interner->capacity = _INTERN_FIRST_CAPACITY;
            while ((uint64_t)most * 2 > interner->capacity)
            {
                interner->capacity *= 2;
            }
            interner->slots = allocate_array<_intern_slot_t>(allocator, interner->capacity);
            if (!interner->slots)
            {
                *refused = true;
                interner->capacity = 0;
                return;
            }
            for (uint32_t slot = 0; slot < interner->capacity; slot++)
            {
                interner->slots[slot].id = _NO_ID;
            }
            list_init(&interner->representatives, allocator, most ? most : _INTERN_FIRST_CAPACITY);
        }

        static void _intern_free(_interner_t *interner)
        {
            if (interner->slots)
            {
                free(interner->allocator, interner->slots, (size_t)interner->capacity * sizeof(_intern_slot_t));
            }
            list_free(&interner->representatives);
            *interner = {};
        }

        // The table twice as large, every slot placed again by its hash bits: no key is read.
        static void _intern_grow(_interner_t *interner)
        {
            uint32_t capacity = interner->capacity * 2;
            _intern_slot_t *slots = allocate_array<_intern_slot_t>(interner->allocator, capacity);
            if (!slots)
            {
                *interner->refused = true; // the old table kept: nothing is interned past it
                return;
            }
            for (uint32_t slot = 0; slot < capacity; slot++)
            {
                slots[slot].id = _NO_ID;
            }
            for (uint32_t slot = 0; slot < interner->capacity; slot++)
            {
                _intern_slot_t moved = interner->slots[slot];
                if (moved.id == _NO_ID)
                {
                    continue;
                }
                uint32_t at = moved.fragment & (capacity - 1);
                while (slots[at].id != _NO_ID)
                {
                    at = (at + 1) & (capacity - 1);
                }
                slots[at] = moved;
            }
            free(interner->allocator, interner->slots, (size_t)interner->capacity * sizeof(_intern_slot_t));
            interner->slots = slots;
            interner->capacity = capacity;
        }

        static uint64_t _key_hash(_diff_text_t *source, uint32_t begin, uint32_t end)
        {
            if (!source->buffer)
            {
                return hash_wyhash_64(source->text.data + begin, end - begin);
            }
            if (begin < end)
            {
                _read(source, &source->key, begin);
            }
            if (begin == end || end - source->key.chunk_begin <= source->key.chunk.length)
            {
                return hash_wyhash_64(begin == end ? "" : source->key.chunk.data + (begin - source->key.chunk_begin), end - begin); // in one chunk: as a string's
            }
            // Across chunks, a run of the one the key reader holds at a time - the same digest as the
            // one-shot's, the key's bytes never assembled.
            hasher_t hasher = hash_begin(hash_function_t::wyhash_64);
            uint32_t at = begin;
            while (at < end)
            {
                _read(source, &source->key, at); // the chunk that holds `at`
                uint32_t run = minimum(end - at, source->key.chunk_begin + source->key.chunk.length - at);
                hash_update(&hasher, source->key.chunk.data + (at - source->key.chunk_begin), run);
                at += run;
            }
            return digest_uint64(hash_end(&hasher));
        }

        // A key against a representative's: the representative read by its own reader, so the key
        // reader stays where the scan left it.
        static bool _key_matches(_interner_t *interner, const _intern_representative_t &representative, uint32_t side, uint32_t begin, uint32_t end)
        {
            if (representative.length != end - begin)
            {
                return false;
            }
            _diff_text_t *held = interner->sources[representative.side];
            _diff_text_t *asked = interner->sources[side];
            if (!held->buffer && !asked->buffer)
            {
                return memcmp(held->text.data + representative.begin, asked->text.data + begin, representative.length) == 0;
            }
            for (uint32_t index = 0; index < representative.length; index++)
            {
                if (_read(held, &held->representative, representative.begin + index) != _read(asked, &asked->key, begin + index))
                {
                    return false;
                }
            }
            return true;
        }

        // The id of the key [begin, end) of `side`'s text: an existing one, or the next. 0, and the diff
        // refused, once an allocation has been: its caller stops at the flag.
        static uint32_t _intern(_interner_t *interner, uint32_t side, uint32_t begin, uint32_t end)
        {
            if (*interner->refused)
            {
                return 0;
            }
            uint64_t hash = _key_hash(interner->sources[side], begin, end);
            uint32_t fragment = (uint32_t)hash;
            uint32_t at = fragment & (interner->capacity - 1);
            while (interner->slots[at].id != _NO_ID)
            {
                const _intern_slot_t &slot = interner->slots[at];
                if (slot.fragment == fragment && _key_matches(interner, interner->representatives.data[slot.id], side, begin, end))
                {
                    return slot.id;
                }
                at = (at + 1) & (interner->capacity - 1);
            }
            uint32_t id = interner->representatives.length;
            if (!list_push(&interner->representatives, _intern_representative_t{side, begin, end - begin}))
            {
                *interner->refused = true;
                return 0;
            }
            interner->slots[at] = {id, fragment};
            if ((uint64_t)interner->representatives.length * 2 > interner->capacity)
            {
                _intern_grow(interner); // a load of at most a half
            }
            return id;
        }

        // ---- the comparison of two id sequences --------------------------------------------------

        // One comparison: each side's ids and which of its items are changed.
        struct _diff_sides_t
        {
            const uint32_t *ids[2];
            uint32_t counts[2];
            bool *changed[2];
            uint32_t distinct;
            allocator_t *allocator;
            bool *bounded; // set when a bound cut the search short: the histogram's budget or Myers' cost
            bool *refused; // set at a refused allocation: the comparison stops, and the diff answers false
        };

        // ---- Myers, bounded by a cost ------------------------------------------------------------
        //
        // The paper's linear-space search: from a box's two corners at once, one cost at a time, each
        // path as far as it reaches on every diagonal - diagonal k holds the points where x - y = k -
        // until the two overlap. The snake, the run of equal items, the path took last when they met
        // lies on a shortest path, and the box splits where it starts; the two boxes that leaves are
        // done the same way, on a stack and not by recursion, since a box can split as deep as it is
        // long. Past _MYERS_COST a split settles for the furthest point either path reached, which is
        // on a path through the box and not necessarily a shortest one, and `bounded` says so.
        //
        // A box is searched with its equal ends gone, so its first items differ and its last ones
        // do: its shortest path has two edits at least, the paths meet after one edit each at least,
        // short of the far corner, and a snake they meet on never starts at a corner of the box - a
        // split always leaves two smaller boxes.

        struct _myers_box_t
        {
            uint32_t first_begin, first_end, second_begin, second_end;
        };

        // The furthest x each path has reached on each diagonal, -1 where it has reached none,
        // indexed by the diagonal from -(m + 1) to n + 1. The backward path's are in the box turned
        // around: its u = n - x and v = m - y, its diagonal u - v.
        struct _myers_paths_t
        {
            int64_t *forward;
            int64_t *backward;
        };

        // The furthest x one more edit reaches on `diagonal` of an n x m box, from the furthest points
        // of the diagonals beside it - a deletion from the one below, an insertion from the one above,
        // whichever reaches further and stays in the box; -1 when neither does. A path the edge of
        // the box stops is never a shortest one through it: another of one edit less reached the
        // edge first, and what is left is a straight run along it.
        static int64_t _myers_step(const int64_t *reached, int64_t diagonal, int64_t n, int64_t m)
        {
            int64_t deleted = reached[diagonal - 1] >= 0 ? reached[diagonal - 1] + 1 : -1;
            int64_t inserted = reached[diagonal + 1];
            if (deleted > n)
            {
                deleted = -1;
            }
            if (inserted >= 0 && inserted - diagonal > m)
            {
                inserted = -1;
            }
            return maximum(deleted, inserted);
        }

        // One box's split, in its own coordinates - `first` and `second` its n and m items, the first
        // two different and the last two different: -> true at the start of a snake the two paths
        // met on, false when the cost ran out first, at the furthest point either path reached.
        static bool _myers_split(const uint32_t *first, int64_t n, const uint32_t *second, int64_t m, const _myers_paths_t &paths, int64_t *split_x, int64_t *split_y)
        {
            int64_t delta = n - m;
            bool odd = (delta & 1) != 0;
            // No more costs than the bound, nor than a shortest path can need.
            int64_t costs = minimum(_MYERS_COST, (n + m + 1) / 2 + 1);
            // The diagonals those costs reach, and one past them on either side, start unreached.
            int64_t low = maximum(-costs - 1, -m - 1);
            int64_t high = minimum(costs + 1, n + 1);
            for (int64_t diagonal = low; diagonal <= high; diagonal++)
            {
                paths.forward[diagonal] = -1;
                paths.backward[diagonal] = -1;
            }
            paths.forward[1] = 0; // each path starts at its corner, as though from the diagonal above
            paths.backward[1] = 0;
            for (int64_t cost = 0; cost <= costs; cost++)
            {
                // The diagonals this cost reaches: every other one from -cost to cost, inside the box.
                int64_t lowest = cost <= m ? -cost : -m + ((cost - m) & 1);
                int64_t highest = cost <= n ? cost : n - ((cost - n) & 1);
                for (int64_t diagonal = lowest; diagonal <= highest; diagonal += 2)
                {
                    int64_t snake = _myers_step(paths.forward, diagonal, n, m);
                    int64_t x = snake;
                    while (x >= 0 && x < n && x - diagonal < m && first[x] == second[x - diagonal])
                    {
                        x++;
                    }
                    paths.forward[diagonal] = x;
                    // An odd difference meets here: the backward path one cost behind, on this
                    // diagonal turned around.
                    int64_t turned = delta - diagonal;
                    if (x >= 0 && odd && turned >= 1 - cost && turned <= cost - 1 && paths.backward[turned] >= 0 && x + paths.backward[turned] >= n)
                    {
                        *split_x = snake;
                        *split_y = snake - diagonal;
                        PYCO_ASSERT(*split_x + *split_y > 0 && *split_x + *split_y < n + m);
                        return true;
                    }
                }
                for (int64_t diagonal = lowest; diagonal <= highest; diagonal += 2)
                {
                    int64_t snake = _myers_step(paths.backward, diagonal, n, m);
                    int64_t u = snake;
                    while (u >= 0 && u < n && u - diagonal < m && first[n - 1 - u] == second[m - 1 - (u - diagonal)])
                    {
                        u++;
                    }
                    paths.backward[diagonal] = u;
                    // An even difference meets here: the forward path at the same cost. The snake,
                    // in the box's own order, starts where the backward path got to.
                    int64_t straight = delta - diagonal;
                    if (u >= 0 && !odd && straight >= -cost && straight <= cost && paths.forward[straight] >= 0 && u + paths.forward[straight] >= n)
                    {
                        *split_x = n - u;
                        *split_y = m - (u - diagonal);
                        PYCO_ASSERT(*split_x + *split_y > 0 && *split_x + *split_y < n + m);
                        return true;
                    }
                }
            }
            // The cost ran out: the furthest point either path reached, by how far it went - x + y
            // forward, u + v backward - the forward path's first among equals. Every point a path
            // reached is in the box, and none is a corner: neither path got to the other's.
            int64_t best = 0;
            for (int64_t diagonal = low; diagonal <= high; diagonal++)
            {
                int64_t x = paths.forward[diagonal];
                if (x >= 0 && x - diagonal >= 0 && 2 * x - diagonal > best)
                {
                    best = 2 * x - diagonal;
                    *split_x = x;
                    *split_y = x - diagonal;
                }
            }
            for (int64_t diagonal = low; diagonal <= high; diagonal++)
            {
                int64_t u = paths.backward[diagonal];
                if (u >= 0 && u - diagonal >= 0 && 2 * u - diagonal > best)
                {
                    best = 2 * u - diagonal;
                    *split_x = n - u;
                    *split_y = m - (u - diagonal);
                }
            }
            PYCO_ASSERT(best > 0 && *split_x + *split_y > 0 && *split_x + *split_y < n + m);
            return false;
        }

        // Two id sequences compared by Myers: the items of each that are not on the path marked
        // changed, `bounded` set where a split ran out of cost, `refused` at a refused allocation.
        static void _myers(const uint32_t *first, uint32_t first_count, bool *first_changed, const uint32_t *second, uint32_t second_count, bool *second_changed, allocator_t *allocator, bool *bounded, bool *refused)
        {
            // Each path's furthest points on every diagonal of the largest box, the first one: from
            // -(second_count + 1) to first_count + 1.
            size_t diagonals = (size_t)first_count + second_count + 3;
            int64_t *vectors = allocate_array<int64_t>(allocator, 2 * diagonals);
            if (!vectors)
            {
                *refused = true;
                return;
            }
            _myers_paths_t paths = {vectors + second_count + 1, vectors + diagonals + second_count + 1};
            list_t<_myers_box_t> boxes = {};
            list_init(&boxes, allocator, 16);
            *refused = *refused || !list_push(&boxes, _myers_box_t{0, first_count, 0, second_count});
            while (!*refused && boxes.length)
            {
                _myers_box_t box = list_pop(&boxes);
                // A box's equal ends are on a shortest path through it: past them.
                while (box.first_begin < box.first_end && box.second_begin < box.second_end && first[box.first_begin] == second[box.second_begin])
                {
                    box.first_begin++;
                    box.second_begin++;
                }
                while (box.first_begin < box.first_end && box.second_begin < box.second_end && first[box.first_end - 1] == second[box.second_end - 1])
                {
                    box.first_end--;
                    box.second_end--;
                }
                if (box.first_begin == box.first_end || box.second_begin == box.second_end)
                {
                    for (uint32_t item = box.first_begin; item < box.first_end; item++)
                    {
                        first_changed[item] = true;
                    }
                    for (uint32_t item = box.second_begin; item < box.second_end; item++)
                    {
                        second_changed[item] = true;
                    }
                    continue;
                }
                int64_t split_x = 0;
                int64_t split_y = 0;
                if (!_myers_split(first + box.first_begin, box.first_end - box.first_begin, second + box.second_begin, box.second_end - box.second_begin, paths, &split_x, &split_y))
                {
                    *bounded = true;
                }
                uint32_t first_split = box.first_begin + (uint32_t)split_x;
                uint32_t second_split = box.second_begin + (uint32_t)split_y;
                // The later box goes on the stack first, so the earlier is done first.
                *refused = !list_push(&boxes, _myers_box_t{first_split, box.first_end, second_split, box.second_end}) || !list_push(&boxes, _myers_box_t{box.first_begin, first_split, box.second_begin, second_split});
            }
            list_free(&boxes);
            free(allocator, vectors, 2 * diagonals * sizeof(int64_t));
        }

        // ---- the histogram (xhistogram.c) --------------------------------------------------------
        //
        // Lines here are numbered from 1, as git's are, so 0 is "none" - which the search for the
        // longest common run relies on. The index is by id rather than by hash bucket: ids are
        // already the lines' equality, so a bucket holds one record and git's bucket chain limit
        // (a failure there) cannot arise.

        struct _histogram_t
        {
            uint32_t *head;  // per id: its first line in the first region, 0 for none
            uint32_t *count; // per id: its lines in the first region
            uint32_t *next;  // per line of the first sequence, less 1: the next line with its id, 0 for none
            uint32_t best_count;
            bool has_common;
        };

        struct _histogram_region_t
        {
            uint32_t begin1, count1, begin2, count2;
        };

        struct _histogram_run_t
        {
            uint32_t begin1, end1, begin2, end2; // inclusive, as git's; all 0 when nothing was found
        };

        static uint32_t _first_id(const _diff_sides_t &sides, uint32_t line) { return sides.ids[0][line - 1]; }

        static uint32_t _second_id(const _diff_sides_t &sides, uint32_t line) { return sides.ids[1][line - 1]; }

        // try_lcs: every run through this line of the second region that some line of the first
        // shares, grown both ways, the longest of the rarest kept.
        static uint32_t _histogram_try(const _diff_sides_t &sides, _histogram_t *index, _histogram_run_t *run, uint32_t second_line, _histogram_region_t region)
        {
            uint32_t second_next = second_line + 1;
            uint32_t id = _second_id(sides, second_line);
            if (!index->head[id])
            {
                return second_next;
            }
            if (index->count[id] > index->best_count)
            {
                index->has_common = true;
                return second_next;
            }
            index->has_common = true;
            uint32_t first_end_line = region.begin1 + region.count1 - 1;
            uint32_t second_end_line = region.begin2 + region.count2 - 1;
            uint32_t as = index->head[id];
            for (;;)
            {
                uint32_t following = index->next[as - 1];
                uint32_t bs = second_line;
                uint32_t ae = as;
                uint32_t be = bs;
                uint32_t rarity = index->count[id];
                while (region.begin1 < as && region.begin2 < bs && _first_id(sides, as - 1) == _second_id(sides, bs - 1))
                {
                    as--;
                    bs--;
                    rarity = rarity > 1 ? minimum(rarity, index->count[_first_id(sides, as)]) : rarity;
                }
                while (ae < first_end_line && be < second_end_line && _first_id(sides, ae + 1) == _second_id(sides, be + 1))
                {
                    ae++;
                    be++;
                    rarity = rarity > 1 ? minimum(rarity, index->count[_first_id(sides, ae)]) : rarity;
                }
                if (second_next <= be)
                {
                    second_next = be + 1;
                }
                // git keeps the first of runs equal in length and rarity, and so anchors a region of
                // unique lines changed every other line on its first line, pass after pass: quadratic
                // (git 2.50.1 takes 12.7 s over 100 000 such lines). Here the tie goes to the run whose
                // centre is nearest the centre of the first region - the lower on an exact tie - and
                // the passes halve; either keeps as many lines by the histogram's own measure.
                bool longer = run->end1 - run->begin1 < ae - as;
                bool tied = run->begin1 && run->end1 - run->begin1 == ae - as && rarity == index->best_count;
                int64_t centre = 2 * (int64_t)region.begin1 + region.count1 - 1; // twice the region's centre, and twice each run's below: whole numbers
                int64_t distance = (int64_t)as + ae - centre;
                int64_t kept_distance = (int64_t)run->begin1 + run->end1 - centre;
                distance = distance < 0 ? -distance : distance;
                kept_distance = kept_distance < 0 ? -kept_distance : kept_distance;
                bool nearer = distance < kept_distance || (distance == kept_distance && as < run->begin1);
                if (longer || rarity < index->best_count || (tied && nearer))
                {
                    *run = {as, ae, bs, be};
                    index->best_count = rarity;
                }
                if (!following)
                {
                    break;
                }
                while (following <= ae)
                {
                    following = index->next[following - 1];
                    if (!following)
                    {
                        return second_next;
                    }
                }
                as = following;
            }
            return second_next;
        }

        // find_lcs: -> true when the region's common lines are all too common to anchor on, and
        // Myers is to do it.
        static bool _histogram_find(const _diff_sides_t &sides, _histogram_t *index, _histogram_region_t region, _histogram_run_t *run)
        {
            uint32_t end_line = region.begin1 + region.count1 - 1;
            for (uint32_t line = end_line; line >= region.begin1; line--)
            {
                uint32_t id = _first_id(sides, line);
                index->next[line - 1] = index->head[id];
                index->head[id] = line;
                index->count[id]++;
            }
            index->best_count = _HISTOGRAM_CHAIN + 1;
            index->has_common = false;
            *run = {};
            for (uint32_t line = region.begin2; line <= region.begin2 + region.count2 - 1;)
            {
                line = _histogram_try(sides, index, run, line, region);
            }
            for (uint32_t line = region.begin1; line <= end_line; line++) // the index is the next region's, clean
            {
                uint32_t id = _first_id(sides, line);
                index->head[id] = 0;
                index->count[id] = 0;
            }
            return index->has_common && _HISTOGRAM_CHAIN < index->best_count;
        }

        static void _histogram_all_changed(const _diff_sides_t &sides, _histogram_region_t region)
        {
            for (uint32_t line = region.begin1; line < region.begin1 + region.count1; line++)
            {
                sides.changed[0][line - 1] = true;
            }
            for (uint32_t line = region.begin2; line < region.begin2 + region.count2; line++)
            {
                sides.changed[1][line - 1] = true;
            }
        }

        // histogram_diff: the longest run of the rarest common lines anchors, and the two sides of
        // it are done the same way; a region with nothing in common is all changed.
        static void _histogram(const _diff_sides_t &sides, uint32_t first_begin, uint32_t first_end, uint32_t second_begin, uint32_t second_end)
        {
            allocator_t *allocator = sides.allocator;
            _histogram_t index = {};
            index.head = allocate_array<uint32_t>(allocator, sides.distinct + 1);
            index.count = allocate_array<uint32_t>(allocator, sides.distinct + 1);
            index.next = allocate_array<uint32_t>(allocator, sides.counts[0] + 1);
            list_t<_histogram_region_t> regions = {};
            list_init(&regions, allocator, 16);
            if (!index.head || !index.count || !index.next || !list_push(&regions, _histogram_region_t{first_begin + 1, first_end - first_begin, second_begin + 1, second_end - second_begin}))
            {
                *sides.refused = true;
                regions.length = 0; // nothing compared: the loop below is passed over
            }
            else
            {
                memset(index.head, 0, (sides.distinct + 1) * sizeof(uint32_t));
                memset(index.count, 0, (sides.distinct + 1) * sizeof(uint32_t));
            }
            uint64_t total = (uint64_t)(first_end - first_begin) + (second_end - second_begin);
            uint64_t bits = 1;
            while ((1ull << bits) < total)
            {
                bits++;
            }
            uint64_t budget = _HISTOGRAM_BUDGET * total * bits;
            uint64_t spent = 0;
            while (regions.length && !*sides.refused)
            {
                _histogram_region_t region = regions.data[--regions.length];
                for (; !*sides.refused;)
                {
                    if (!region.count1 && !region.count2)
                    {
                        break;
                    }
                    if (!region.count1 || !region.count2)
                    {
                        _histogram_all_changed(sides, region);
                        break;
                    }
                    // A pass looks at its region, so the work is counted by the region: past the budget,
                    // this region and every one after it are Myers'.
                    spent += (uint64_t)region.count1 + region.count2;
                    _histogram_run_t run = {};
                    if (spent > budget || _histogram_find(sides, &index, region, &run))
                    {
                        *sides.bounded = *sides.bounded || spent > budget;
                        _myers(sides.ids[0] + region.begin1 - 1, region.count1, sides.changed[0] + region.begin1 - 1, sides.ids[1] + region.begin2 - 1, region.count2, sides.changed[1] + region.begin2 - 1, allocator, sides.bounded, sides.refused);
                        break;
                    }
                    if (!run.begin1 && !run.begin2)
                    {
                        _histogram_all_changed(sides, region); // nothing in common
                        break;
                    }
                    if (!list_push(&regions, _histogram_region_t{region.begin1, run.begin1 - region.begin1, region.begin2, run.begin2 - region.begin2}))
                    {
                        *sides.refused = true;
                        break;
                    }
                    uint32_t first_last = region.begin1 + region.count1 - 1;
                    uint32_t second_last = region.begin2 + region.count2 - 1;
                    region = {run.end1 + 1, first_last - run.end1, run.end2 + 1, second_last - run.end2};
                }
            }
            list_free(&regions);
            if (index.next)
            {
                free(allocator, index.next, (sides.counts[0] + 1) * sizeof(uint32_t));
            }
            if (index.count)
            {
                free(allocator, index.count, (sides.distinct + 1) * sizeof(uint32_t));
            }
            if (index.head)
            {
                free(allocator, index.head, (sides.distinct + 1) * sizeof(uint32_t));
            }
        }

        // The two id sequences compared: the common ends stripped, as git and imara do first, and
        // the middle by the histogram.
        static void _diff_ids(const _diff_sides_t &sides)
        {
            uint32_t prefix = 0;
            while (prefix < sides.counts[0] && prefix < sides.counts[1] && sides.ids[0][prefix] == sides.ids[1][prefix])
            {
                prefix++;
            }
            uint32_t suffix = 0;
            while (suffix < sides.counts[0] - prefix && suffix < sides.counts[1] - prefix && sides.ids[0][sides.counts[0] - 1 - suffix] == sides.ids[1][sides.counts[1] - 1 - suffix])
            {
                suffix++;
            }
            _histogram(sides, prefix, sides.counts[0] - suffix, prefix, sides.counts[1] - suffix);
        }

        // ---- the sliders ----------------------------------------------------------------------------
        //
        // A group of changed lines whose first line equals the line after it can move down a line,
        // and up when its last equals the line before it: the same diff, read differently. Each
        // group moves as far as it goes both ways, taking in every group it meets on the way, and is
        // then put where it reads best: the lowest place beside a change of the other side, where
        // there is one - one change, not a deletion here and an insertion there - else the place
        // whose edges fall where the text's own units do, as the depth of its lines tells, without a
        // word of any language.
        //
        // A group that slides into another may hold a line the other side's change holds too, which
        // a diff of the two changes alone would keep; that is not looked for. The histogram strips
        // the texts' common ends before it starts, which takes away most of what such a slide
        // crosses: git's own cases for it (t/t4074-diff-shifted-matched-group.sh) come out as git,
        // which does look, answers them.

        struct _slide_side_t
        {
            const uint32_t *ids;
            bool *changed;
            uint32_t count;
            _diff_text_t *source;
            const uint32_t *begins; // each line's first byte, and the text's length after the last
        };

        // A line's depth: the columns of its leading white space; -1 for a blank line.
        static int64_t _line_depth(const _slide_side_t &side, uint32_t line)
        {
            uint32_t begin = side.begins[line];
            int64_t depth = 0;
            for (uint32_t offset = begin; offset < side.begins[line + 1]; offset++)
            {
                char character = _byte(side.source, offset);
                if (!_white(character) || offset - begin == _DEPTH_READ)
                {
                    return depth;
                }
                if (character == '\t')
                {
                    depth = (depth / _TAB_COLUMNS + 1) * _TAB_COLUMNS;
                }
                else
                {
                    depth++;
                }
            }
            return -1;
        }

        // The depth of the first line from `line` down that is not blank, within _SLIDE_REACH lines
        // and the text; -1 for none.
        static int64_t _depth_down(const _slide_side_t &side, uint32_t line)
        {
            for (uint32_t below = line; below < side.count && below - line < _SLIDE_REACH; below++)
            {
                int64_t depth = _line_depth(side, below);
                if (depth >= 0)
                {
                    return depth;
                }
            }
            return -1;
        }

        // How a place reads: each field worse the higher it is, the first field first.
        struct _slide_score_t
        {
            int64_t depth;     // of the first line with something on it below each edge: a unit of the text begins at a shallow one
            uint32_t closings; // edges cut just above a line that ends the deeper lines above it, as a `}` does
            uint32_t cuts;     // edges with a line on either side that is not blank
            uint32_t blank;    // 1 when the group's first line is blank
        };

        static bool _slide_better(const _slide_score_t &score, const _slide_score_t &than)
        {
            if (score.depth != than.depth)
            {
                return score.depth < than.depth;
            }
            if (score.closings != than.closings)
            {
                return score.closings < than.closings;
            }
            if (score.cuts != than.cuts)
            {
                return score.cuts < than.cuts;
            }
            return score.blank < than.blank;
        }

        // One edge of a place, just above line `at`. An edge at the end of the text has nothing
        // below it and adds nothing; one at its start has nothing above it to cut apart.
        static void _slide_edge(const _slide_side_t &side, uint32_t at, _slide_score_t *score)
        {
            if (at == side.count)
            {
                return;
            }
            int64_t below = _depth_down(side, at);
            score->depth += maximum(below, (int64_t)0);
            if (at == 0)
            {
                return;
            }
            int64_t above = _line_depth(side, at - 1);
            if (above < 0 || _line_depth(side, at) < 0)
            {
                return;
            }
            score->cuts++;
            // `below` is line `at`'s own depth: shallower than the line above it, with nothing
            // deeper after it, it ends what is above - and an edge just above it cuts that apart.
            if (below < above && _depth_down(side, at + 1) <= below)
            {
                score->closings++;
            }
        }

        static _slide_score_t _slide_score(const _slide_side_t &side, uint32_t start, uint32_t end)
        {
            _slide_score_t score = {};
            _slide_edge(side, start, &score);
            _slide_edge(side, end, &score);
            score.blank = _line_depth(side, start) < 0 ? 1 : 0;
            return score;
        }

        // A group while it is placed: the lines it holds now, and the unchanged lines above them. Its
        // own lines are not marked changed until it has its place, so every mark outside it is
        // another group's.
        struct _slide_group_t
        {
            uint32_t start;
            uint32_t end;
            uint32_t above;
        };

        // The lines the group can move up: each line above it the same as the line `size` lower,
        // and none of them another group's.
        static uint32_t _reach_up(const _slide_side_t &side, const _slide_group_t &group)
        {
            uint32_t size = group.end - group.start;
            uint32_t reach = 0;
            for (uint32_t line = group.start; line > 0 && !side.changed[line - 1] && side.ids[line - 1] == side.ids[line - 1 + size]; line--)
            {
                reach++;
            }
            return reach;
        }

        // The lines the group can move down: each line below it the same as the line `size` higher.
        static uint32_t _reach_down(const _slide_side_t &side, const _slide_group_t &group)
        {
            uint32_t size = group.end - group.start;
            uint32_t reach = 0;
            for (uint32_t line = group.end; line < side.count && !side.changed[line] && side.ids[line] == side.ids[line - size]; line++)
            {
                reach++;
            }
            return reach;
        }

        // The group grown by the changed lines that touch it, above and below, their marks taken off
        // - a group just found takes in its own lines so. False for none.
        static bool _take_in(const _slide_side_t &side, _slide_group_t *group)
        {
            bool grew = false;
            for (; group->start > 0 && side.changed[group->start - 1]; group->start--)
            {
                side.changed[group->start - 1] = false;
                grew = true;
            }
            for (; group->end < side.count && side.changed[group->end]; group->end++)
            {
                side.changed[group->end] = false;
                grew = true;
            }
            return grew;
        }

        // Where a group of `size` lines that can end anywhere from `highest` down to `lowest` goes,
        // by where it ends: the lowest place beside a change of the other side, else the best read
        // of the lowest _SLIDE_PLACES, the lowest of equals. `above` is the unchanged lines above it
        // ending at `lowest`; each line it rises takes one of them.
        static uint32_t _slide_place(const _slide_side_t &side, const bool *gaps, uint32_t size, uint32_t highest, uint32_t lowest, uint32_t above)
        {
            uint32_t places = lowest - highest + 1;
            for (uint32_t rise = 0; rise < places; rise++)
            {
                if (gaps[above - rise])
                {
                    return lowest - rise;
                }
            }
            uint32_t place = lowest;
            _slide_score_t best = _slide_score(side, lowest - size, lowest);
            for (uint32_t rise = 1; rise < minimum(places, _SLIDE_PLACES); rise++)
            {
                _slide_score_t score = _slide_score(side, lowest - rise - size, lowest - rise);
                if (_slide_better(score, best))
                {
                    best = score;
                    place = lowest - rise;
                }
            }
            return place;
        }

        // One side's groups put in their places, against the other side's changes as they stand.
        static void _slide(const _slide_side_t &side, const _slide_side_t &other, allocator_t *allocator, bool *refused)
        {
            // The two sides' unchanged lines pair up in order. A group here with `above` unchanged
            // lines above it lies between the pair of that many and the next; the other side's gap
            // there holds a change of its own, or none.
            uint32_t pairs = 0;
            for (uint32_t line = 0; line < other.count; line++)
            {
                pairs += other.changed[line] ? 0 : 1;
            }
            bool *gaps = allocate_array<bool>(allocator, (size_t)pairs + 1); // zeroed: no gap holds a change
            if (!gaps)
            {
                *refused = true;
                return;
            }
            for (uint32_t line = 0, gap = 0; line < other.count; line++)
            {
                if (other.changed[line])
                {
                    gaps[gap] = true;
                }
                else
                {
                    gap++;
                }
            }
            uint32_t above = 0; // the unchanged lines above `line`
            for (uint32_t line = 0; line < side.count;)
            {
                if (!side.changed[line])
                {
                    line++;
                    above++;
                    continue;
                }
                _slide_group_t group = {line, line, above};
                _take_in(side, &group);
                // Up as far as it goes, then down, taking in each group it meets, until a slide each
                // way takes in none: it then stands at the lowest of its places, and every place up
                // to the highest it reaches from there is the same diff.
                for (bool grew = true; grew;)
                {
                    uint32_t up = _reach_up(side, group);
                    group = {group.start - up, group.end - up, group.above - up};
                    grew = _take_in(side, &group);
                    uint32_t down = _reach_down(side, group);
                    group = {group.start + down, group.end + down, group.above + down};
                    grew = _take_in(side, &group) || grew;
                }
                uint32_t size = group.end - group.start;
                uint32_t place = _slide_place(side, gaps, size, group.end - _reach_up(side, group), group.end, group.above);
                for (uint32_t at = place - size; at < place; at++)
                {
                    side.changed[at] = true;
                }
                above = group.above - (group.end - place);
                line = place;
            }
            free(allocator, gaps, ((size_t)pairs + 1) * sizeof(bool));
        }

        // ---- the output ----------------------------------------------------------------------

        // An edit of the old bytes to the new, its common ends left out - at whole characters, so
        // an edit never begins or ends inside one.
        static void _push_edit(_diff_text_t *sources[2], diff_t *out, uint32_t old_begin, uint32_t old_end, uint32_t new_begin, uint32_t new_end, bool *refused)
        {
            uint32_t prefix = 0;
            while (old_begin + prefix < old_end && new_begin + prefix < new_end && _byte(sources[0], old_begin + prefix) == _byte(sources[1], new_begin + prefix))
            {
                prefix++;
            }
            while (prefix && ((old_begin + prefix < old_end && _continuation(_byte(sources[0], old_begin + prefix))) || (new_begin + prefix < new_end && _continuation(_byte(sources[1], new_begin + prefix)))))
            {
                prefix--;
            }
            uint32_t suffix = 0;
            while (old_begin + prefix < old_end - suffix && new_begin + prefix < new_end - suffix && _byte(sources[0], old_end - suffix - 1) == _byte(sources[1], new_end - suffix - 1))
            {
                suffix++;
            }
            while (suffix && _continuation(_byte(sources[0], old_end - suffix)))
            {
                suffix--;
            }
            if (old_begin + prefix == old_end - suffix && new_begin + prefix == new_end - suffix)
            {
                return; // the same bytes
            }
            *refused = *refused || !list_push(&out->edits, diff_range_t{old_begin + prefix, old_end - suffix, new_begin + prefix, new_end - suffix});
        }

        // A text's tokens for the words of a changed block: a run of word characters (`text`'s own
        // class), a run of spaces and tabs, or any other character alone - a punctuation mark, a
        // line break.
        static void _diff_tokens(string_t text, list_t<_diff_item_t> *items, bool *refused)
        {
            for (uint32_t at = 0; at < text.length && !*refused;)
            {
                uint32_t codepoint = 0;
                uint32_t end = decode(text, at, &codepoint);
                bool word = is_word_character(codepoint);
                bool space = codepoint == ' ' || codepoint == '\t';
                while ((word || space) && end < text.length)
                {
                    uint32_t following = 0;
                    uint32_t after = decode(text, end, &following);
                    if (word ? !is_word_character(following) : (following != ' ' && following != '\t'))
                    {
                        break;
                    }
                    end = after;
                }
                *refused = !list_push(items, _diff_item_t{at, end});
                at = end;
            }
        }

        // The words of a changed block of lines, compared as the lines were - the histogram over
        // interned tokens, Myers behind it - and an edit for each run of tokens that differ.
        static void _diff_words(_diff_text_t *sources[2], diff_t *out, uint32_t old_begin, uint32_t old_end, uint32_t new_begin, uint32_t new_end, allocator_t *allocator, bool *refused)
        {
            uint32_t lengths[2] = {old_end - old_begin, new_end - new_begin};
            uint32_t begins[2] = {old_begin, new_begin};
            char *copies[2] = {};
            list_t<_diff_item_t> tokens[2] = {};
            _diff_text_t token_sources[2] = {};
            for (uint32_t side = 0; side < 2; side++)
            {
                copies[side] = (char *)allocate(allocator, lengths[side] + 1, 1);
                list_init(&tokens[side], allocator, 32);
                if (!copies[side])
                {
                    *refused = true;
                    continue;
                }
                for (uint32_t index = 0; index < lengths[side]; index++)
                {
                    copies[side][index] = _byte(sources[side], begins[side] + index);
                }
                token_sources[side] = {};
                token_sources[side].text = {copies[side], lengths[side]};
                token_sources[side].length = lengths[side];
                _diff_tokens(token_sources[side].text, &tokens[side], refused);
            }
            _diff_text_t *token_texts[2] = {&token_sources[0], &token_sources[1]};
            const _diff_item_t *items[2] = {tokens[0].data, tokens[1].data};
            uint32_t counts[2] = {tokens[0].length, tokens[1].length};
            uint32_t *ids[2] = {};
            bool *changed[2] = {};
            for (uint32_t side = 0; side < 2 && !*refused; side++)
            {
                ids[side] = allocate_array<uint32_t>(allocator, counts[side] + 1);
                changed[side] = allocate_array<bool>(allocator, counts[side] + 1);
                *refused = !ids[side] || !changed[side];
                if (changed[side])
                {
                    memset(changed[side], 0, counts[side] + 1);
                }
            }
            _diff_sides_t sides = {{ids[0], ids[1]}, {counts[0], counts[1]}, {changed[0], changed[1]}, 0, allocator, &out->bounded, refused};
            if (!*refused)
            {
                _interner_t interner = {};
                _intern_init(&interner, token_texts, counts[0] + counts[1], allocator, refused);
                for (uint32_t side = 0; side < 2 && !*refused; side++)
                {
                    for (uint32_t index = 0; index < counts[side] && !*refused; index++)
                    {
                        ids[side][index] = _intern(&interner, side, items[side][index].begin, items[side][index].end);
                    }
                }
                sides.distinct = interner.representatives.length;
                _intern_free(&interner);
            }
            if (!*refused)
            {
                _diff_ids(sides);
            }
            uint32_t first = 0;
            uint32_t second = 0;
            while (!*refused && (first < counts[0] || second < counts[1]))
            {
                if (first < counts[0] && second < counts[1] && !sides.changed[0][first] && !sides.changed[1][second])
                {
                    first++;
                    second++;
                    continue;
                }
                uint32_t first_from = first;
                uint32_t second_from = second;
                while (first < counts[0] && sides.changed[0][first])
                {
                    first++;
                }
                while (second < counts[1] && sides.changed[1][second])
                {
                    second++;
                }
                PYCO_ASSERT(first > first_from || second > second_from); // the unchanged tokens of the two sides pair up
                uint32_t old_from = first_from < counts[0] ? items[0][first_from].begin : lengths[0];
                uint32_t old_to = first < counts[0] ? items[0][first].begin : lengths[0];
                uint32_t new_from = second_from < counts[1] ? items[1][second_from].begin : lengths[1];
                uint32_t new_to = second < counts[1] ? items[1][second].begin : lengths[1];
                _push_edit(sources, out, old_begin + old_from, old_begin + old_to, new_begin + new_from, new_begin + new_to, refused);
            }
            for (uint32_t side = 0; side < 2; side++)
            {
                if (changed[side])
                {
                    free(allocator, changed[side], counts[side] + 1);
                }
                if (ids[side])
                {
                    free(allocator, ids[side], (counts[side] + 1) * sizeof(uint32_t));
                }
                list_free(&tokens[side]);
                if (copies[side])
                {
                    free(allocator, copies[side], lengths[side] + 1);
                }
            }
        }

        // **A diff refuses whole**: every allocation asked, the comparison stopped at the first
        // refused, and then the lists let go - empty, as `= {}` - and the refusal said once.
        static bool _diff(_diff_text_t sources_in[2], allocator_t *allocator, diff_t *out)
        {
            *out = {};
            bool refused = false;
            list_init(&out->hunks, allocator, 16);
            list_init(&out->edits, allocator, 16);
            _diff_text_t *sources[2] = {&sources_in[0], &sources_in[1]};
            // **What a line holds**: where it begins, its id and whether it is
            // changed - 9 bytes - in arrays made once, at the count of lines asked before the scan.
            // Its key is found, hashed and interned as the scan reaches it, and kept by no line; the
            // interner, its table and its representatives, is let go before the comparison begins.
            uint32_t *begins[2] = {};
            uint32_t *ids[2] = {};
            bool *changed[2] = {};
            uint32_t counts[2] = {};
            _interner_t interner = {};
            _intern_init(&interner, sources, 0, allocator, &refused);
            for (uint32_t side = 0; side < 2 && !refused; side++)
            {
                counts[side] = _line_count(sources[side]);
                begins[side] = allocate_array<uint32_t>(allocator, counts[side] + 1);
                ids[side] = allocate_array<uint32_t>(allocator, counts[side] + 1);
                changed[side] = allocate_array<bool>(allocator, counts[side] + 1);
                if (!begins[side] || !ids[side] || !changed[side])
                {
                    refused = true;
                    break;
                }
                memset(changed[side], 0, counts[side] + 1);
                uint32_t at = 0;
                for (uint32_t line = 0; line < counts[side] && !refused; line++)
                {
                    uint32_t end = 0;
                    uint32_t key_begin = 0;
                    uint32_t key_end = 0;
                    begins[side][line] = at;
                    _line_bounds(sources[side], at, &end, &key_begin, &key_end);
                    ids[side][line] = _intern(&interner, side, key_begin, key_end);
                    at = end;
                }
                PYCO_ASSERT(refused || at == sources[side]->length); // the count asked before is the count scanned
                begins[side][counts[side]] = at;
            }
            _diff_sides_t sides = {{ids[0], ids[1]}, {counts[0], counts[1]}, {changed[0], changed[1]}, interner.representatives.length, allocator, &out->bounded, &refused};
            _intern_free(&interner);
            if (!refused)
            {
                _diff_ids(sides);
            }
            if (!refused)
            {
                _slide_side_t slides[2] = {{ids[0], sides.changed[0], counts[0], sources[0], begins[0]}, {ids[1], sides.changed[1], counts[1], sources[1], begins[1]}};
                _slide(slides[0], slides[1], allocator, &refused);
                if (!refused)
                {
                    _slide(slides[1], slides[0], allocator, &refused);
                }
            }

            // The walk: unchanged lines pair up in order; a pair whose bytes differ only at their
            // ends is refined there, a block of changed lines by its words where it is small
            // enough, else replaced. A hunk is the run of both with no identical pair between.
            const uint32_t *old_begins = begins[0];
            const uint32_t *new_begins = begins[1];
            uint32_t old_line = 0;
            uint32_t new_line = 0;
            bool open = false;
            diff_range_t hunk = {};
            while (!refused && (old_line < counts[0] || new_line < counts[1]))
            {
                diff_range_t piece = {};
                if (old_line < counts[0] && new_line < counts[1] && !sides.changed[0][old_line] && !sides.changed[1][new_line])
                {
                    uint32_t old_begin = old_begins[old_line];
                    uint32_t old_end = old_begins[old_line + 1];
                    uint32_t new_begin = new_begins[new_line];
                    uint32_t new_end = new_begins[new_line + 1];
                    old_line++;
                    new_line++;
                    if (_items_equal(sources[0], {old_begin, old_end}, sources[1], {new_begin, new_end}))
                    {
                        if (open)
                        {
                            refused = !list_push(&out->hunks, hunk);
                            open = false;
                        }
                        continue;
                    }
                    // Aligned by their keys and not the same bytes: the keys found again, as the scan found them.
                    uint32_t ends[2] = {};
                    uint32_t old_key[2] = {};
                    uint32_t new_key[2] = {};
                    _line_bounds(sources[0], old_begin, &ends[0], &old_key[0], &old_key[1]);
                    _line_bounds(sources[1], new_begin, &ends[1], &new_key[0], &new_key[1]);
                    piece = {old_begin, old_end, new_begin, new_end};
                    _push_edit(sources, out, old_begin, old_key[0], new_begin, new_key[0], &refused);
                    _push_edit(sources, out, old_key[1], old_end, new_key[1], new_end, &refused);
                }
                else
                {
                    uint32_t old_from = old_line;
                    uint32_t new_from = new_line;
                    while (old_line < counts[0] && sides.changed[0][old_line])
                    {
                        old_line++;
                    }
                    while (new_line < counts[1] && sides.changed[1][new_line])
                    {
                        new_line++;
                    }
                    PYCO_ASSERT(old_line > old_from || new_line > new_from); // the unchanged lines of the two sides pair up
                    uint32_t old_begin = old_begins[old_from];               // the text's length past the last line
                    uint32_t new_begin = new_begins[new_from];
                    piece = {old_begin, old_begins[old_line], new_begin, new_begins[new_line]};
                    bool small = old_line - old_from <= DIFF_WORD_LINES && new_line - new_from <= DIFF_WORD_LINES && piece.old_end - piece.old_begin <= DIFF_WORD_BYTES && piece.new_end - piece.new_begin <= DIFF_WORD_BYTES;
                    if (small && old_line > old_from && new_line > new_from)
                    {
                        _diff_words(sources, out, piece.old_begin, piece.old_end, piece.new_begin, piece.new_end, allocator, &refused);
                    }
                    else
                    {
                        _push_edit(sources, out, piece.old_begin, piece.old_end, piece.new_begin, piece.new_end, &refused);
                    }
                }
                if (!open)
                {
                    hunk = piece;
                    open = true;
                }
                hunk.old_end = piece.old_end;
                hunk.new_end = piece.new_end;
            }
            if (open && !refused)
            {
                refused = !list_push(&out->hunks, hunk);
            }
            for (uint32_t side = 0; side < 2; side++)
            {
                if (changed[side])
                {
                    free(allocator, changed[side], counts[side] + 1);
                }
                if (ids[side])
                {
                    free(allocator, ids[side], (counts[side] + 1) * sizeof(uint32_t));
                }
                if (begins[side])
                {
                    free(allocator, begins[side], (counts[side] + 1) * sizeof(uint32_t));
                }
            }
            if (refused)
            {
                set_error("diff: the room to compare %u bytes with %u was refused", sources[0]->length, sources[1]->length);
                diff_free(out);
                return false;
            }
            return true;
        }

        bool diff(string_t before, string_t after, allocator_t *allocator, diff_t *out)
        {
            _diff_text_t sources[2] = {{before, nullptr, before.length, {}, {}, {}}, {after, nullptr, after.length, {}, {}, {}}};
            return _diff(sources, allocator, out);
        }

        bool diff(const buffer_t &before, string_t after, allocator_t *allocator, diff_t *out)
        {
            _diff_text_t sources[2] = {{{}, &before, buffer_length(before), {}, {}, {}}, {after, nullptr, after.length, {}, {}, {}}};
            return _diff(sources, allocator, out);
        }

        void diff_free(diff_t *diff)
        {
            list_free(&diff->hunks);
            list_free(&diff->edits);
            *diff = {};
        }

        // ---- one side's changed bytes ------------------------------------------------------------

        // An edit's range on one side.
        static void _diff_side_range(const diff_range_t &edit, diff_side_t side, uint32_t *begin, uint32_t *end)
        {
            switch (side)
            {
            case diff_side_t::old_text:
                *begin = edit.old_begin;
                *end = edit.old_end;
                return;
            case diff_side_t::new_text:
                *begin = edit.new_begin;
                *end = edit.new_end;
                return;
            }
            *begin = 0;
            *end = 0; // a side that is neither: nothing
        }

        // The start of the grapheme cluster `offset` is in - itself at a boundary. Cluster rules read backwards, so
        // the cluster ending past `offset` is found from the one before it.
        static uint32_t _diff_cluster_start(string_t text, uint32_t offset)
        {
            if (offset == 0 || offset >= text.length)
            {
                return minimum(offset, text.length);
            }
            uint32_t before = previous_grapheme(text, offset);
            return next_grapheme(text, before) > offset ? before : offset;
        }

        // ... and the end of the cluster the byte before `offset` is in - itself at a boundary.
        static uint32_t _diff_cluster_end(string_t text, uint32_t offset)
        {
            if (offset == 0 || offset >= text.length)
            {
                return minimum(offset, text.length);
            }
            uint32_t end = next_grapheme(text, previous_grapheme(text, offset));
            return end > offset ? end : offset;
        }

        uint32_t diff_changes(const diff_t &diff, diff_side_t side, string_t text, uint32_t begin, uint32_t end, match_span_t *out, uint32_t capacity)
        {
            if (!text.data)
            {
                text = {"", 0};
            }
            end = minimum(end, text.length);
            if (begin >= end || !diff.edits.data || !diff.edits.length)
            {
                return 0;
            }
            // The first edit whose end on this side is past `begin`: the edits are sorted and apart on both sides, so the
            // ends are in order.
            uint32_t low = 0;
            uint32_t high = diff.edits.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                uint32_t from = 0;
                uint32_t to = 0;
                _diff_side_range(diff.edits.data[middle], side, &from, &to);
                if (to <= begin)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            uint32_t count = 0;
            match_span_t pending = {};
            bool held = false;
            for (uint32_t index = low; index < diff.edits.length; index++)
            {
                uint32_t from = 0;
                uint32_t to = 0;
                _diff_side_range(diff.edits.data[index], side, &from, &to);
                if (from >= end)
                {
                    break;
                }
                from = maximum(from, begin);
                to = minimum(to, end);
                if (from >= to)
                {
                    continue; // empty on this side: the other side's insertion
                }
                from = maximum(_diff_cluster_start(text, from), begin);
                to = minimum(_diff_cluster_end(text, to), end);
                if (held && from <= pending.end)
                {
                    pending.end = maximum(pending.end, to); // met once widened: one
                    continue;
                }
                if (held)
                {
                    if (count < capacity && out)
                    {
                        out[count] = pending;
                    }
                    count++;
                }
                pending = {from, to};
                held = true;
            }
            if (held)
            {
                if (count < capacity && out)
                {
                    out[count] = pending;
                }
                count++;
            }
            return count;
        }
    } // namespace text
} // namespace pyco
