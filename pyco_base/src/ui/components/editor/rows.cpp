// rows.cpp - a line of any length as rows.
//
// A line no longer than CODE_ROW_BYTES is one row and is the line. A longer one is cut **by bytes,
// at cluster boundaries**: ceil(length / CODE_ROW_BYTES) rows, row k beginning at the first boundary
// at or after k times the bound. So the rows of any line are counted from its length alone, any row
// is found by reading one cluster at its mark, and an edit never re-cuts the rest of its line - the
// text after it flows across the rows as a wrapped line's does. Each row is laid out, colored and
// drawn only when it is seen (the view's row loop, the line cache's `cached_row`).
//
// A cluster longer than the bound lies whole in the row it begins in; the row whose mark falls inside
// it begins where the cluster ends, as the next does, and is empty - drawn as its wrap mark alone, and
// found so without a scan.
//
// **A view keeps the row starts it found**. A start is fixed by the cluster across its mark,
// and inside a run of regional indicators by the run's parity from where the run begins - a walk back
// through the run, a megabyte for a row in the middle of a line of flags, twice a row, every frame. So
// the starts found are kept, per line, row and version: carried to a new version for every start
// strictly before the first offset an edit touched - an edit at a start can move the boundary there -
// and one not known is found, cheapest first: back through one window, where nothing longer is in the
// way; else forward from the nearest start known below it, since pairing forward needs no run start;
// else, once, back through the run. Bounded to CODE_ROW_STARTS, the farthest from the one asked
// let go first.

#include "internal.h"

#include <string.h> // memmove

namespace pyco
{
    namespace ui
    {
        // The line's text without its ending, and where the next line begins.
        static void _line_bounds(const pyco::text::buffer_t &buffer, uint32_t line, uint32_t *begin, uint32_t *text_end, uint32_t *next)
        {
            *begin = pyco::text::buffer_line_offset(buffer, line);
            *next = line + 1 < pyco::text::buffer_line_count(buffer) ? pyco::text::buffer_line_offset(buffer, line + 1) : pyco::text::buffer_length(buffer);
            uint32_t end = *next;
            if (end > *begin && pyco::text::buffer_at(buffer, end - 1) == '\n')
            {
                end--;
            }
            if (end > *begin && pyco::text::buffer_at(buffer, end - 1) == '\r')
            {
                end--;
            }
            *text_end = end;
        }

        uint32_t _code_line_text_end(const pyco::text::buffer_t &buffer, uint32_t line)
        {
            uint32_t begin = 0;
            uint32_t text_end = 0;
            uint32_t next = 0;
            _line_bounds(buffer, line, &begin, &text_end, &next);
            return text_end;
        }

        uint32_t _code_row_count(const pyco::text::buffer_t &buffer, uint32_t line)
        {
            uint32_t begin = 0;
            uint32_t text_end = 0;
            uint32_t next = 0;
            _line_bounds(buffer, line, &begin, &text_end, &next);
            uint32_t length = text_end - begin;
            return length > CODE_ROW_BYTES ? (uint32_t)(((uint64_t)length + CODE_ROW_BYTES - 1) / CODE_ROW_BYTES) : 1;
        }

        void _code_row_starts_init(_code_row_starts_t *starts, allocator_t *allocator)
        {
            *starts = {};
            list_init(&starts->known, allocator, 64);
        }

        void _code_row_starts_free(_code_row_starts_t *starts)
        {
            list_free(&starts->known);
            *starts = {};
        }

        void _code_row_starts_clear(_code_row_starts_t *starts)
        {
            list_clear(&starts->known);
            starts->version = 0;
        }

        static uint64_t _start_key(uint32_t line, uint32_t row) { return ((uint64_t)line << 32) | row; }

        // The first known start at or after (line, row).
        static uint32_t _start_lower_bound(const _code_row_starts_t &starts, uint64_t key)
        {
            uint32_t low = 0;
            uint32_t high = starts.known.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (_start_key(starts.known.data[middle].line, starts.known.data[middle].row) < key)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low;
        }

        // Where the starts kept still hold in the buffer as it is now: every start before the bound is
        // one. All of them at the version they were found in; before the first offset an edit since
        // touched - an edit earlier moved nothing before it, and one at a start may move its boundary
        // - once the journal says; none where it no longer reaches that far back.
        static uint32_t _starts_hold_below(const _code_row_starts_t &starts, const pyco::text::buffer_t &buffer)
        {
            if (starts.version == buffer.version)
            {
                return UINT32_MAX;
            }
            const pyco::text::edit_record_t *records = nullptr;
            uint32_t count = 0;
            if (!pyco::text::buffer_edits_since(buffer, starts.version, &records, &count))
            {
                return 0;
            }
            uint32_t first = UINT32_MAX;
            for (uint32_t index = 0; index < count; index++)
            {
                first = minimum(first, records[index].offset);
            }
            return first;
        }

        // The kept starts brought to the buffer's version: those that no longer hold let go.
        static void _starts_carry(_code_row_starts_t *starts, const pyco::text::buffer_t &buffer)
        {
            uint32_t below = _starts_hold_below(*starts, buffer);
            if (below != UINT32_MAX)
            {
                uint32_t kept = 0;
                for (uint32_t index = 0; index < starts->known.length; index++)
                {
                    if (starts->known.data[index].start < below)
                    {
                        starts->known.data[kept++] = starts->known.data[index];
                    }
                }
                starts->known.length = kept;
            }
            starts->version = buffer.version;
        }

        static void _starts_keep(_code_row_starts_t *starts, uint32_t line, uint32_t row, uint32_t start)
        {
            uint64_t key = _start_key(line, row);
            if (starts->known.length >= CODE_ROW_STARTS)
            {
                // The farthest from the row asked goes: the rows kept are the ones around the view.
                const _code_row_start_t &front = starts->known.data[0];
                const _code_row_start_t &back = starts->known.data[starts->known.length - 1];
                uint64_t front_key = _start_key(front.line, front.row);
                uint64_t back_key = _start_key(back.line, back.row);
                bool drop_front = (key > front_key ? key - front_key : front_key - key) >= (key > back_key ? key - back_key : back_key - key);
                if (drop_front)
                {
                    memmove(starts->known.data, starts->known.data + 1, (size_t)(starts->known.length - 1) * sizeof(_code_row_start_t));
                }
                starts->known.length--;
            }
            // Refused: the start is not kept, and is walked again when it is next asked, as one past the
            // bound is - so the answer is let go.
            list_insert(&starts->known, _start_lower_bound(*starts, key), _code_row_start_t{line, row, start});
        }

        // The first cluster boundary at or after the row's mark: the mark itself where a cluster
        // begins there, else the end of the one it falls inside. Read from `starts` where they hold
        // it and kept there when `keep`, a question - which writes nothing - reading them only.
        static uint32_t _row_start(const pyco::text::buffer_t &buffer, _code_row_starts_t *starts, bool keep, uint32_t line, uint32_t line_begin, uint32_t text_end, uint32_t row)
        {
            if (!row)
            {
                return line_begin;
            }
            uint64_t mark = (uint64_t)line_begin + (uint64_t)row * CODE_ROW_BYTES;
            if (mark >= text_end)
            {
                return text_end;
            }
            uint32_t below = 0; // what of the kept starts holds
            uint32_t at = 0;
            if (starts)
            {
                if (keep)
                {
                    _starts_carry(starts, buffer);
                }
                below = keep ? UINT32_MAX : _starts_hold_below(*starts, buffer);
                at = _start_lower_bound(*starts, _start_key(line, row));
                if (at < starts->known.length && starts->known.data[at].line == line && starts->known.data[at].row == row && starts->known.data[at].start < below)
                {
                    return starts->known.data[at].start;
                }
            }
            uint32_t start = 0;
            uint32_t cluster = 0; // the start of the cluster holding the byte at the mark
            if (pyco::text::buffer_previous_grapheme_within(buffer, (uint32_t)mark + 1, CODE_ROW_START_WINDOW, &cluster))
            {
                start = cluster == mark ? (uint32_t)mark : pyco::text::buffer_next_grapheme(buffer, cluster);
            }
            else if (starts && at && starts->known.data[at - 1].line == line && starts->known.data[at - 1].start < below)
            {
                start = pyco::text::buffer_next_boundary(buffer, starts->known.data[at - 1].start, (uint32_t)mark);
            }
            else
            {
                cluster = pyco::text::buffer_previous_grapheme(buffer, (uint32_t)mark + 1); // the one walk back through the run
                start = cluster == mark ? (uint32_t)mark : pyco::text::buffer_next_grapheme(buffer, cluster);
            }
            if (starts && keep)
            {
                _starts_keep(starts, line, row, start);
            }
            return start;
        }

        _code_row_t _code_row(const pyco::text::buffer_t &buffer, uint32_t line, uint32_t row, _code_row_starts_t *starts, bool keep)
        {
            _code_row_t out = {};
            uint32_t text_end = 0;
            uint32_t next = 0;
            _line_bounds(buffer, line, &out.line_begin, &text_end, &next);
            uint32_t length = text_end - out.line_begin;
            uint32_t rows = length > CODE_ROW_BYTES ? (uint32_t)(((uint64_t)length + CODE_ROW_BYTES - 1) / CODE_ROW_BYTES) : 1;
            out.line = line;
            out.row = minimum(row, rows - 1);
            out.last = out.row + 1 >= rows;
            out.begin = _row_start(buffer, starts, keep, line, out.line_begin, text_end, out.row);
            out.text_end = out.last ? text_end : _row_start(buffer, starts, keep, line, out.line_begin, text_end, out.row + 1);
            out.end = out.last ? next : out.text_end;
            return out;
        }

        _code_row_t _code_whole_row(const pyco::text::buffer_t &buffer, uint32_t line)
        {
            _code_row_t out = {};
            uint32_t next = 0;
            _line_bounds(buffer, line, &out.line_begin, &out.text_end, &next);
            out.line = line;
            out.begin = out.line_begin;
            out.end = next;
            out.last = true;
            return out;
        }

        uint32_t _code_row_at(const pyco::text::buffer_t &buffer, uint32_t line, uint32_t offset, _code_row_starts_t *starts, bool keep)
        {
            uint32_t begin = 0;
            uint32_t text_end = 0;
            uint32_t next = 0;
            _line_bounds(buffer, line, &begin, &text_end, &next);
            uint32_t length = text_end - begin;
            if (length <= CODE_ROW_BYTES || offset <= begin)
            {
                return 0;
            }
            uint32_t rows = (uint32_t)(((uint64_t)length + CODE_ROW_BYTES - 1) / CODE_ROW_BYTES);
            uint32_t at = minimum(offset, text_end);
            uint32_t row = minimum((at - begin) / CODE_ROW_BYTES, rows - 1);
            // A boundary is always in the row its mark says: row k begins at the first boundary at or
            // after its mark, never past one in it. An offset **inside** a cluster across the mark - a
            // find match's end, a selection's - is the row the cluster begins in, which for a cluster
            // longer than a row is not the row before: the rows between are empty.
            if (row && _row_start(buffer, starts, keep, line, begin, text_end, row) > at)
            {
                uint32_t start = pyco::text::buffer_previous_grapheme(buffer, at + 1); // the cluster holding the byte at the offset
                row = minimum((start - begin) / CODE_ROW_BYTES, rows - 1);
            }
            return row;
        }

        bool _code_row_holds(const _code_row_t &row, uint32_t offset, uint32_t line_count)
        {
            if (offset < row.begin)
            {
                return false;
            }
            return offset < row.end || (row.last && offset == row.end && row.line + 1 >= line_count); // the last line's end has no next line to belong to
        }
    } // namespace ui
} // namespace pyco
