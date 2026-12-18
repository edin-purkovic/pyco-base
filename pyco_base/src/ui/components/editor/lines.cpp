// lines.cpp - the code editor's line map: logical lines to visual rows.
//
// A view that shows forty rows of a million-line file must place them without walking the file,
// and it must go both ways - a row from a scroll offset to the line on it, a line to the y a
// caret is drawn at. A prefix sum over per-line row counts answers both; a Fenwick tree over
// that array answers them in O(log n) and takes one update per line whose height changed, which
// is what a fold and a wrapped line are.
//
// Nothing here knows about text, faces or elements: it is arithmetic over a list of counts,
// checked headlessly against a plain array exactly as the dock tree's maths is.

#include "internal.h"
#include <string.h> // memmove

namespace pyco
{
    namespace ui
    {
        static uint32_t _lowbit(uint32_t index) { return index & (~index + 1u); }

        // **A map with no lines**: what a refused room leaves - never a tree about another array, nor an
        // array longer than its tree. Every lookup answers it as the empty document it reads as: no rows, line 0.
        static void _empty(_line_map_t *map)
        {
            list_truncate(&map->rows, 0);
            list_truncate(&map->tree, minimum(map->tree.length, 1u));
            if (map->tree.length)
            {
                map->tree.data[0] = 0;
            }
            map->total_rows = 0;
            map->tree_stale = false;
        }

        // The linear build: every node takes its own line, then pushes its total into its
        // parent. One pass over the array, which is what a line-count change costs. Its room
        // refused, the map is emptied and the answer false.
        static bool _rebuild(_line_map_t *map)
        {
            uint32_t count = map->rows.length;
            if (!list_resize(&map->tree, count + 1))
            {
                _empty(map);
                return false;
            }
            map->tree.data[0] = 0;
            map->total_rows = 0;
            for (uint32_t index = 1; index <= count; index++)
            {
                map->tree.data[index] = map->rows.data[index - 1];
                map->total_rows += map->rows.data[index - 1];
            }
            for (uint32_t index = 1; index <= count; index++)
            {
                uint32_t parent = index + _lowbit(index);
                if (parent <= count)
                {
                    map->tree.data[parent] += map->tree.data[index];
                }
            }
            map->tree_stale = false;
            return true;
        }

        void _line_map_init(_line_map_t *map, allocator_t *allocator)
        {
            *map = {};
            map->allocator = allocator ? allocator : allocator_default();
            list_init(&map->rows, map->allocator, 256);
            list_init(&map->tree, map->allocator, 257);
            list_push(&map->tree, 0u); // index 0 is the tree's unused root slot
        }

        void _line_map_free(_line_map_t *map)
        {
            list_free(&map->rows);
            list_free(&map->tree);
            allocator_t *allocator = map->allocator;
            *map = {};
            map->allocator = allocator;
        }

        // The tree from the array, once, if a splice left it stale. Nothing else in this file
        // rebuilds: `_row_set` skips the tree rather than asking for it, so a batch of any shape
        // reaches here exactly once.
        bool _line_map_rebuild(_line_map_t *map)
        {
            if (map->allocator && map->tree_stale)
            {
                return _rebuild(map);
            }
            return true;
        }

        bool _line_map_reset(_line_map_t *map, uint32_t lines)
        {
            if (!map->allocator)
            {
                return true;
            }
            if (!list_resize(&map->rows, lines))
            {
                _empty(map);
                return false;
            }
            for (uint32_t line = 0; line < lines; line++)
            {
                map->rows.data[line] = 1;
            }
            return _rebuild(map);
        }

        uint32_t _line_map_rows(const _line_map_t &map, uint32_t line) { return line < map.rows.length ? map.rows.data[line] : 0; }

        // One line's row count: the array and the total kept exact, and the tree kept exact **only
        // while it already is**. That last clause is the whole of how a batch works. A splice that
        // changed the line count has left the tree about a different array, so adding a delta up
        // it would corrupt it - and there is nothing to correct, because the rebuild that ends the
        // batch reads the array. So the tree walk is *skipped* rather than the tree being rebuilt
        // to receive it: a mixed batch then costs one rebuild at its end instead of one in the
        // middle and another at the end, and this stays the O(log n) it is advertised as.
        //
        // The walk below is bounded by the tree rather than by `rows` for a second reason, which
        // is safety rather than correctness: `rows` is what a growing splice has just moved, and
        // `tree` is not resized until the rebuild.
        static void _row_set(_line_map_t *map, uint32_t line, uint32_t rows)
        {
            if (line >= map->rows.length || map->rows.data[line] == rows)
            {
                return;
            }
            int64_t delta = (int64_t)rows - (int64_t)map->rows.data[line];
            map->rows.data[line] = rows;
            map->total_rows = (uint32_t)((int64_t)map->total_rows + delta);
            if (map->tree_stale)
            {
                return;
            }
            // Bounded by the **tree**, which is the array being written, and not by `rows`, which
            // is the one that just moved. The two say the same thing while the tree is current -
            // it is one longer, being 1-based - and only the tree's own length is still true when
            // it is not. Against `rows` a growing splice makes this walk run off the end of a
            // `tree` that is not resized until the rebuild, which is a heap write and not a wrong
            // answer; the guard above already prevents it, and a bound that cannot be wrong is
            // better than a guard that must not be forgotten.
            for (uint32_t index = line + 1; index < map->tree.length; index += _lowbit(index))
            {
                map->tree.data[index] = (uint32_t)((int64_t)map->tree.data[index] + delta);
            }
        }

        void _line_map_set_rows(_line_map_t *map, uint32_t line, uint32_t rows)
        {
            // The **caller's** obligation, unlike `_row_set`'s, and asserted rather than repaired:
            // this is the door the view's row loop comes through, where the tree is expected to be
            // current and a stale one means a `_line_map_rebuild` was missed. Nothing in the
            // library reaches it during a batch - the splice below uses `_row_set` directly.
            PYCO_ASSERT(!map->tree_stale);
            _row_set(map, line, rows);
        }

        uint32_t _line_map_row_of(const _line_map_t &map, uint32_t line)
        {
            PYCO_ASSERT(!map.tree_stale); // a splice left the tree about a different array: `_line_map_rebuild` first
            uint32_t last = minimum(line, map.rows.length);
            uint32_t sum = 0;
            for (uint32_t index = last; index; index -= _lowbit(index))
            {
                sum += map.tree.data[index];
            }
            return sum;
        }

        uint32_t _line_map_line_at(const _line_map_t &map, uint32_t row, uint32_t *row_in_line)
        {
            PYCO_ASSERT(!map.tree_stale); // ... and this one cannot ensure for itself: it answers from the map by reference
            if (row_in_line)
            {
                *row_in_line = 0;
            }
            if (!map.rows.length || !map.total_rows)
            {
                return 0;
            }
            // The tree walked from the top: the largest line whose rows all lie above `row`.
            // Taking the largest is what steps over a fold - a hidden line adds nothing, so the
            // prefix at the line after it is the same and the walk lands on the visible line the
            // row is actually on. A row past the last one answers with the last visible line,
            // which is what makes a drag below the view keep selecting.
            uint32_t remaining = minimum(row, map.total_rows - 1);
            uint32_t line = 0;
            uint32_t step = 1;
            while (step * 2 <= map.rows.length)
            {
                step *= 2;
            }
            for (; step; step /= 2)
            {
                uint32_t probe = line + step;
                if (probe <= map.rows.length && map.tree.data[probe] <= remaining)
                {
                    remaining -= map.tree.data[probe];
                    line = probe;
                }
            }
            if (row_in_line)
            {
                *row_in_line = remaining;
            }
            return line;
        }

        bool _line_map_splice(_line_map_t *map, uint32_t line, uint32_t removed, uint32_t inserted)
        {
            if (!map->allocator)
            {
                return true;
            }
            uint32_t count = map->rows.length;
            if (line > count)
            {
                return true;
            }
            removed = minimum(removed, count - line);
            if (removed == inserted)
            {
                // The line count did not move, so nothing below shifts and the tree stands: only
                // the lines the edit wrote are worth anything less than what they say. Kept exact
                // as it goes rather than left for the rebuild - this is every ordinary keystroke,
                // and a keystroke that marked the tree stale would be the very cost being removed.
                // Through `_row_set`, which is what makes that true whether or not an earlier
                // record of the same batch has already shifted the lines.
                for (uint32_t index = line; index <= line + inserted && index < map->rows.length; index++)
                {
                    _row_set(map, index, 1);
                }
                return true;
            }
            // The window the splice consumes, summed before it goes: `rows` and `total_rows` stay
            // exact through a stale tree, so the only thing a caller may not do before rebuilding
            // is the two lookups - and both of those say so.
            // The room first: refused, the map is as it was and the answer false - the caller builds it again,
            // never splicing the next record into a map this one did not reach.
            if (inserted > removed && !list_resize(&map->rows, count + (inserted - removed)))
            {
                return false;
            }
            uint64_t consumed = 0;
            for (uint32_t index = line; index <= line + removed && index < count; index++)
            {
                consumed += map->rows.data[index];
            }
            memmove(map->rows.data + line + inserted, map->rows.data + line + removed, (size_t)(count - line - removed) * sizeof(uint32_t));
            if (inserted < removed)
            {
                list_truncate(&map->rows, count - (removed - inserted));
            }
            uint32_t written = 0;
            for (uint32_t index = line; index <= line + inserted && index < map->rows.length; index++)
            {
                map->rows.data[index] = 1; // the line the edit began on and the ones it wrote: nothing has laid them out
                written++;
            }
            map->total_rows = (uint32_t)((uint64_t)map->total_rows - consumed + written);
            map->tree_stale = true; // the indices moved: every node of the tree is about a different range now
            return true;
        }
    } // namespace ui
} // namespace pyco
