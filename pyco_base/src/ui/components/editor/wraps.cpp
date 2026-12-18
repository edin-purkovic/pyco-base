// wraps.cpp - a long line's wrapped rows.
//
// Where the view wraps, a line longer than CODE_ROW_BYTES is still cut into its byte-rows (rows.cpp)
// and **each byte-row is wrapped on its own** - so a row is laid out only when it is seen, and the
// line's visual rows are the sum of its byte-rows'. That sum is kept per long line the view has seen,
// in a Fenwick tree over the byte-rows: seeded by the monospace estimate - the row's bytes over the
// columns the view wraps at - and set exactly as each byte-row is laid out. Wrapping a byte-row asks
// nothing of the rows before it, so no pass over the line is ever made to place one in the middle.
//
// The tree follows the text through the edit journal: an edit on an earlier line moves the line it is
// about; an edit inside the line sets every byte-row from the one it began in back to its estimate,
// since the text after it moved across them; an edit that splits the line or joins it to another
// lets the tree go. A change of the columns seeds it again. What is on screen is held by the scroll's
// anchor (view.cpp), never by these sums: a correction moves the rows below the one corrected, and
// the scrollbar, and nothing the person is reading.

#include "internal.h"

#include <string.h> // memcpy

namespace pyco
{
    namespace ui
    {
        void _code_wraps_init(_code_wraps_t *wraps, allocator_t *allocator)
        {
            *wraps = {};
            wraps->allocator = allocator;
            list_init(&wraps->trees, allocator, 4);
        }

        static void _tree_release(_code_wraps_t *wraps, _code_wrap_tree_t *tree)
        {
            if (tree->tree)
            {
                free(wraps->allocator, tree->tree, (size_t)tree->capacity * sizeof(uint32_t));
            }
            *tree = {};
        }

        void _code_wraps_clear(_code_wraps_t *wraps)
        {
            for (uint32_t index = 0; index < wraps->trees.length; index++)
            {
                _tree_release(wraps, &wraps->trees.data[index]);
            }
            list_clear(&wraps->trees);
        }

        void _code_wraps_free(_code_wraps_t *wraps)
        {
            _code_wraps_clear(wraps);
            list_free(&wraps->trees);
            *wraps = {};
        }

        uint64_t _code_wraps_bytes(const _code_wraps_t &wraps)
        {
            uint64_t bytes = (uint64_t)wraps.trees.capacity * sizeof(_code_wrap_tree_t);
            for (uint32_t index = 0; index < wraps.trees.length; index++)
            {
                bytes += (uint64_t)wraps.trees.data[index].capacity * sizeof(uint32_t);
            }
            return bytes;
        }

        static uint32_t _rows_of(uint32_t length) { return length > CODE_ROW_BYTES ? (uint32_t)(((uint64_t)length + CODE_ROW_BYTES - 1) / CODE_ROW_BYTES) : 1; }

        // The estimate of byte-row `row`: its bytes - a row's, or what the last one has left - over the
        // columns, at least one row.
        static uint32_t _estimate(uint32_t length, uint32_t row, uint32_t columns)
        {
            uint32_t rows = _rows_of(length);
            uint32_t bytes = row + 1 < rows ? CODE_ROW_BYTES : length - (rows - 1) * CODE_ROW_BYTES;
            return maximum(1u, (bytes + columns - 1) / maximum(columns, 1u));
        }

        uint32_t _code_wrap_estimate_sum(uint32_t length, uint32_t columns)
        {
            uint32_t rows = _rows_of(length);
            return (rows - 1) * _estimate(length, 0, columns) + _estimate(length, rows - 1, columns);
        }

        // ---- the tree ----------------------------------------------------------------------------

        static uint32_t _lowbit(uint32_t index) { return index & (~index + 1u); }

        uint32_t _code_wrap_before(const _code_wrap_tree_t &tree, uint32_t row)
        {
            uint32_t sum = 0;
            for (uint32_t index = minimum(row, tree.rows); index > 0; index -= _lowbit(index))
            {
                sum += tree.tree[index];
            }
            return sum;
        }

        uint32_t _code_wrap_rows(const _code_wrap_tree_t &tree, uint32_t row) { return _code_wrap_before(tree, row + 1) - _code_wrap_before(tree, row); }

        uint32_t _code_wrap_total(const _code_wrap_tree_t &tree) { return _code_wrap_before(tree, tree.rows); }

        void _code_wrap_set(_code_wrap_tree_t *tree, uint32_t row, uint32_t rows)
        {
            uint32_t now = _code_wrap_rows(*tree, row);
            if (rows == now)
            {
                return;
            }
            for (uint32_t index = row + 1; index <= tree->rows; index += _lowbit(index))
            {
                // each node's sum holds this row's own count, so a smaller one subtracts without going below zero
                if (rows > now)
                {
                    tree->tree[index] += rows - now;
                }
                else
                {
                    tree->tree[index] -= now - rows;
                }
            }
        }

        uint32_t _code_wrap_find(const _code_wrap_tree_t &tree, uint32_t visual, uint32_t *sub)
        {
            // The last byte-row whose rows before it are no more than `visual`: down the tree from its
            // highest power of two, as the line map finds a line.
            uint32_t step = 1;
            while (step * 2 <= tree.rows)
            {
                step *= 2;
            }
            uint32_t at = 0;
            uint32_t below = 0;
            for (; step; step /= 2)
            {
                if (at + step <= tree.rows && below + tree.tree[at + step] <= visual)
                {
                    at += step;
                    below += tree.tree[at];
                }
            }
            uint32_t row = minimum(at, tree.rows - 1);
            uint32_t before = _code_wrap_before(tree, row);
            *sub = visual >= before ? minimum(visual - before, _code_wrap_rows(tree, row) - 1) : 0;
            return row;
        }

        // Every byte-row from `from` on set back to its estimate, the tree sized for `length`: the rows
        // before `from` keep what was laid out. Built again in one pass. **False, said, when a room was
        // refused**, the tree as it was: the caller lets it go, as a journal that no longer
        // reaches does.
        static bool _seed(allocator_t *allocator, _code_wrap_tree_t *tree, uint32_t from)
        {
            uint32_t rows = _rows_of(tree->length);
            uint32_t keep = minimum(from, minimum(rows, tree->rows));
            uint32_t *values = allocate_array<uint32_t>(_code_scratch(), (size_t)rows + 1);
            uint32_t *grown = values && tree->capacity < rows + 1 ? allocate_array<uint32_t>(allocator, (size_t)rows + 1) : nullptr;
            if (!values || (tree->capacity < rows + 1 && !grown))
            {
                set_error("ui: the room for a wrapped line's %u row(s) was refused: it is laid out again when next shown", rows);
                return false;
            }
            for (uint32_t row = 0; row < keep; row++)
            {
                values[row] = _code_wrap_rows(*tree, row);
            }
            for (uint32_t row = keep; row < rows; row++)
            {
                values[row] = _estimate(tree->length, row, tree->columns);
            }
            if (grown)
            {
                if (tree->tree)
                {
                    free(allocator, tree->tree, (size_t)tree->capacity * sizeof(uint32_t));
                }
                tree->capacity = rows + 1;
                tree->tree = grown;
            }
            tree->rows = rows;
            tree->tree[0] = 0;
            for (uint32_t index = 1; index <= rows; index++)
            {
                tree->tree[index] = values[index - 1];
            }
            for (uint32_t index = 1; index <= rows; index++)
            {
                uint32_t parent = index + _lowbit(index);
                if (parent <= rows)
                {
                    tree->tree[parent] += tree->tree[index];
                }
            }
            return true;
        }

        // ---- following the text ------------------------------------------------------------------

        // A tree brought to the buffer's version through the journal, record by record: an edit wholly
        // before its line moves the line; one inside it seeds every byte-row from the one it began in -
        // the one before that, since a cluster across a row's mark begins the row before - back to its
        // estimate; one that adds or takes a line ending in or at it, or reaches its start from before,
        // lets it go, and so does a journal that no longer reaches. **One carry, two uses**: the view's
        // trees in place, and a question's copy in scratch (`_code_wrap_carried`), so what a question
        // answers is what the next frame starts from. False: let it go.
        static bool _carry_tree(allocator_t *allocator, _code_wrap_tree_t *tree, const pyco::text::buffer_t &buffer)
        {
            bool kept = true;
            if (tree->version != buffer.version)
            {
                const pyco::text::edit_record_t *records = nullptr;
                uint32_t count = 0;
                kept = pyco::text::buffer_edits_since(buffer, tree->version, &records, &count);
                uint32_t reseed = UINT32_MAX;
                for (uint32_t at = 0; at < count && kept; at++)
                {
                    const pyco::text::edit_record_t &record = records[at];
                    uint32_t line_end = tree->line_begin + tree->length; // its text's end, where its ending begins
                    if (record.offset + record.removed_length < tree->line_begin)
                    {
                        tree->line = tree->line + record.inserted_lines - record.removed_lines;
                        tree->line_begin = tree->line_begin + record.inserted_length - record.removed_length;
                        continue;
                    }
                    if (record.offset > line_end)
                    {
                        continue; // after its ending: another line's
                    }
                    if (record.removed_lines || record.inserted_lines || record.offset < tree->line_begin)
                    {
                        kept = false; // split, joined, or its start taken
                        continue;
                    }
                    uint32_t row = (record.offset - tree->line_begin) / CODE_ROW_BYTES;
                    reseed = minimum(reseed, row ? row - 1 : 0);
                    tree->length = tree->length + record.inserted_length - record.removed_length;
                }
                if (kept && reseed != UINT32_MAX)
                {
                    kept = _seed(allocator, tree, reseed);
                }
                tree->version = buffer.version;
            }
            return kept;
        }

        static void _carry(_code_wraps_t *wraps, const pyco::text::buffer_t &buffer)
        {
            for (uint32_t index = 0; index < wraps->trees.length;)
            {
                _code_wrap_tree_t *tree = &wraps->trees.data[index];
                if (!_carry_tree(wraps->allocator, tree, buffer))
                {
                    _tree_release(wraps, tree);
                    list_remove_swap(&wraps->trees, index);
                    continue;
                }
                index++;
            }
        }

        bool _code_wrap_carried(const _code_wrap_tree_t &tree, const pyco::text::buffer_t &buffer, allocator_t *scratch, _code_wrap_tree_t *copy)
        {
            *copy = tree;
            copy->tree = allocate_array<uint32_t>(scratch, tree.capacity);
            if (!copy->tree)
            {
                set_error("ui: the room to carry a wrapped line's rows was refused: the question reads the line alone");
                *copy = {};
                return false;
            }
            memcpy(copy->tree, tree.tree, (size_t)tree.capacity * sizeof(uint32_t));
            return _carry_tree(scratch, copy, buffer);
        }

        _code_wrap_tree_t *_code_wraps_find(_code_wraps_t *wraps, const pyco::text::buffer_t &buffer, uint32_t line, uint32_t columns, bool make, uint32_t shown_first, uint32_t shown_last)
        {
            if (!wraps || !columns)
            {
                return nullptr;
            }
            _carry(wraps, buffer);
            for (uint32_t index = 0; index < wraps->trees.length; index++)
            {
                _code_wrap_tree_t *tree = &wraps->trees.data[index];
                if (tree->line != line)
                {
                    continue;
                }
                if (tree->columns != columns)
                {
                    tree->columns = columns; // the width moved: every row its estimate again, nothing laid out
                    if (!_seed(wraps->allocator, tree, 0))
                    {
                        _tree_release(wraps, tree); // refused, and said: made again when next asked
                        list_remove_swap(&wraps->trees, index);
                        return nullptr;
                    }
                }
                return tree;
            }
            if (!make)
            {
                return nullptr;
            }
            if (wraps->trees.length >= CODE_WRAP_TREES)
            {
                // **The farthest from what the view shows goes** - the lines it showed last - so a
                // minified file of many long lines keeps the trees around what is shown, however long
                // ago each was first seen; and a line laid out elsewhere, the caret's off screen, takes
                // the place of a line nobody is looking at, never of one on screen.
                uint32_t farthest = 0;
                uint32_t distance = 0;
                for (uint32_t index = 0; index < wraps->trees.length; index++)
                {
                    uint32_t other = wraps->trees.data[index].line;
                    uint32_t apart = other < shown_first ? shown_first - other : (other > shown_last ? other - shown_last : 0);
                    if (apart > distance)
                    {
                        farthest = index;
                        distance = apart;
                    }
                }
                _tree_release(wraps, &wraps->trees.data[farthest]);
                list_remove_swap(&wraps->trees, farthest);
            }
            _code_wrap_tree_t made = {};
            made.line = line;
            made.line_begin = pyco::text::buffer_line_offset(buffer, line);
            uint32_t next = line + 1 < pyco::text::buffer_line_count(buffer) ? pyco::text::buffer_line_offset(buffer, line + 1) : pyco::text::buffer_length(buffer);
            uint32_t text_end = next;
            if (text_end > made.line_begin && pyco::text::buffer_at(buffer, text_end - 1) == '\n')
            {
                text_end--;
            }
            if (text_end > made.line_begin && pyco::text::buffer_at(buffer, text_end - 1) == '\r')
            {
                text_end--;
            }
            made.length = text_end - made.line_begin;
            made.columns = columns;
            made.version = buffer.version;
            if (!_seed(wraps->allocator, &made, 0))
            {
                return nullptr; // refused, and said: nothing was had
            }
            if (!list_push(&wraps->trees, made))
            {
                set_error("ui: the room to keep a wrapped line's rows was refused: it is laid out again when next shown");
                _tree_release(wraps, &made);
                return nullptr;
            }
            return &wraps->trees.data[wraps->trees.length - 1];
        }
    } // namespace ui
} // namespace pyco
