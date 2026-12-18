// conflicts.cpp - a text's conflict regions, read from the marker lines git's merge writes, and the proposal hunks that
// resolve one by a side or by both (pyco_base.h, "conflict regions"). Pure: bytes in, ranges out, nothing allocated; any
// thread. The text is a stranger's - a file a merge left - so nothing is read past its length, and a marker out of order
// is answered as damage, never guessed: git's own reader (rerere.c, handle_path) gives the file up at the same place.

#include "internal.h"
#include <string.h> // memchr

namespace pyco
{
    namespace text
    {
        enum class _marker_t : uint32_t
        {
            none = 0,
            ours,   // <
            base,   // |
            theirs, // =
            end,    // >
        };

        static bool _white(char byte) { return byte == ' ' || byte == '\t' || byte == '\r' || byte == '\v' || byte == '\f'; }

        // The line [line, line_end) - its break not included - as a marker: `git diff --check`'s rule (diff.c,
        // is_conflict_marker), exactly `size` copies of one marker character, then white space or the line's end.
        static _marker_t _marker(string_t text, uint32_t line, uint32_t line_end, uint32_t size)
        {
            if ((uint64_t)line + size > line_end)
            {
                return _marker_t::none;
            }
            char first = text.data[line];
            _marker_t marker = first == '<'   ? _marker_t::ours
                               : first == '|' ? _marker_t::base
                               : first == '=' ? _marker_t::theirs
                               : first == '>' ? _marker_t::end
                                              : _marker_t::none;
            if (marker == _marker_t::none)
            {
                return marker;
            }
            for (uint32_t index = 1; index < size; index++)
            {
                if (text.data[line + index] != first)
                {
                    return _marker_t::none;
                }
            }
            uint32_t after = line + size;
            return after == line_end || _white(text.data[after]) ? marker : _marker_t::none;
        }

        // A marker line's label: after the marker and the one white space after it, no `\r`, at most CONFLICT_LABEL_BYTES,
        // cut at the first byte that is not UTF-8.
        static match_span_t _label(string_t text, uint32_t line, uint32_t line_end, uint32_t size)
        {
            uint32_t begin = line + size + 1;
            uint32_t end = line_end;
            if (end > line && text.data[end - 1] == '\r')
            {
                end--;
            }
            if (begin >= end)
            {
                return {line_end, line_end};
            }
            uint32_t length = end - begin < CONFLICT_LABEL_BYTES ? end - begin : CONFLICT_LABEL_BYTES;
            length = utf8_valid_end({text.data + begin, length}, 0);
            return {begin, begin + length};
        }

        bool conflicts(string_t text, const conflict_options_t &options, conflict_region_t *out, uint32_t capacity, conflict_scan_t *scan)
        {
            conflict_scan_t answer = {};
            if (scan)
            {
                *scan = {};
            }
            uint32_t size = options.marker_size ? options.marker_size : CONFLICT_MARKER_SIZE;
            const char *reason = !scan                                 ? "no scan to answer into"
                                 : size > CONFLICT_MARKER_SIZE_MAXIMUM ? "a marker size past CONFLICT_MARKER_SIZE_MAXIMUM"
                                 : text.length && !text.data           ? "a text with a length and no bytes"
                                 : capacity && !out                    ? "a capacity and no regions to write"
                                                                       : nullptr;
            if (reason)
            {
                set_error("text: conflicts: %s", reason);
                return false;
            }
            // Where the scan is: outside a region, or after the region's `<`, `|` or `=` line.
            _marker_t state = _marker_t::none;
            conflict_region_t region = {};
            uint32_t line = 0;
            while (line < text.length)
            {
                const char *found = (const char *)memchr(text.data + line, '\n', text.length - line);
                uint32_t line_end = found ? (uint32_t)(found - text.data) : text.length;
                uint32_t next = found ? line_end + 1 : text.length;
                _marker_t marker = _marker(text, line, line_end, size);
                bool damaged = false;
                switch (marker)
                {
                case _marker_t::none:
                    break;
                case _marker_t::ours:
                    if (state != _marker_t::none)
                    {
                        damaged = true; // a region inside a region: never guessed
                        break;
                    }
                    region = {};
                    region.begin = line;
                    region.ours_marker = {line, next};
                    region.ours_label = _label(text, line, line_end, size);
                    state = _marker_t::ours;
                    break;
                case _marker_t::base:
                    if (state == _marker_t::none)
                    {
                        break; // text, outside a region
                    }
                    if (state != _marker_t::ours)
                    {
                        damaged = true;
                        break;
                    }
                    region.ours = {region.ours_marker.end, line};
                    region.base_marker = {line, next};
                    region.base_label = _label(text, line, line_end, size);
                    region.has_base = true;
                    state = _marker_t::base;
                    break;
                case _marker_t::theirs:
                    if (state == _marker_t::none)
                    {
                        break; // a setext heading's underline, outside a region
                    }
                    if (state != _marker_t::ours && state != _marker_t::base)
                    {
                        damaged = true;
                        break;
                    }
                    if (state == _marker_t::ours)
                    {
                        region.ours = {region.ours_marker.end, line};
                    }
                    else
                    {
                        region.base = {region.base_marker.end, line};
                    }
                    region.theirs_marker = {line, next};
                    state = _marker_t::theirs;
                    break;
                case _marker_t::end:
                    if (state == _marker_t::none)
                    {
                        break; // a quote, outside a region
                    }
                    if (state != _marker_t::theirs)
                    {
                        damaged = true;
                        break;
                    }
                    region.theirs = {region.theirs_marker.end, line};
                    region.end_marker = {line, next};
                    region.theirs_label = _label(text, line, line_end, size);
                    region.end = next;
                    if (!region.has_base)
                    {
                        region.base = region.base_marker = region.base_label = {region.ours.end, region.ours.end};
                    }
                    if (answer.count < capacity)
                    {
                        out[answer.count] = region;
                    }
                    answer.count++;
                    state = _marker_t::none;
                    break;
                }
                if (damaged)
                {
                    answer.damaged = true;
                    answer.damaged_at = line;
                    *scan = answer;
                    return true;
                }
                line = next;
            }
            if (state != _marker_t::none)
            {
                answer.damaged = true; // never closed
                answer.damaged_at = region.begin;
            }
            *scan = answer;
            return true;
        }

        // A hunk that removes [begin, end) of `text`, quoting it, and puts `replacement` there.
        static proposed_edit_t _removal(string_t text, uint32_t begin, uint32_t end, string_t replacement)
        {
            proposed_edit_t hunk = {};
            hunk.begin = begin;
            hunk.end = end;
            hunk.text = replacement;
            hunk.expected = {text.data + begin, end - begin};
            return hunk;
        }

        // A span inside [0, length), in order.
        static bool _span_in(match_span_t span, uint32_t length) { return span.begin <= span.end && span.end <= length; }

        uint32_t conflict_resolution(string_t text, const conflict_region_t &region, conflict_choice_t choice, proposed_edit_t *out)
        {
            // The region's lines in order, each inside the text: a region of another text never makes a hunk past this one.
            bool ordered = out && (text.data || !text.length) && region.begin == region.ours_marker.begin && region.ours_marker.end == region.ours.begin &&
                           region.ours.end == (region.has_base ? region.base_marker.begin : region.theirs_marker.begin) &&
                           (!region.has_base || (region.base_marker.end == region.base.begin && region.base.end == region.theirs_marker.begin)) &&
                           region.theirs_marker.end == region.theirs.begin && region.theirs.end == region.end_marker.begin && region.end_marker.end == region.end &&
                           region.ours_marker.begin < region.ours_marker.end && region.theirs_marker.begin < region.theirs_marker.end && region.end_marker.begin < region.end_marker.end &&
                           _span_in(region.ours_marker, text.length) && _span_in(region.ours, text.length) && _span_in(region.base_marker, text.length) && _span_in(region.base, text.length) &&
                           _span_in(region.theirs_marker, text.length) && _span_in(region.theirs, text.length) && _span_in(region.end_marker, text.length);
            if (!ordered)
            {
                set_error("text: conflict_resolution: %s", out ? "a region whose lines are out of order or past the text" : "no hunks to write");
                return 0;
            }
            // Every hunk removes bytes it quotes. `between` is where what stands between ours and theirs begins: the
            // `|||||||` line, or the `=======` line.
            uint32_t between = region.has_base ? region.base_marker.begin : region.theirs_marker.begin;
            uint32_t count = 0;
            switch (choice)
            {
            case conflict_choice_t::ours:
                out[count++] = _removal(text, region.ours_marker.begin, region.ours_marker.end, {});
                out[count++] = _removal(text, between, region.end, {});
                break;
            case conflict_choice_t::theirs:
                out[count++] = _removal(text, region.begin, region.theirs_marker.end, {});
                out[count++] = _removal(text, region.end_marker.begin, region.end_marker.end, {});
                break;
            case conflict_choice_t::ours_then_theirs:
                out[count++] = _removal(text, region.ours_marker.begin, region.ours_marker.end, {});
                out[count++] = _removal(text, between, region.theirs_marker.end, {});
                out[count++] = _removal(text, region.end_marker.begin, region.end_marker.end, {});
                break;
            case conflict_choice_t::theirs_then_ours:
                // the move: ours' lines leave the front with the markers and come back in the `>>>>>>>` line's place
                out[count++] = _removal(text, region.begin, region.theirs_marker.end, {});
                out[count++] = _removal(text, region.end_marker.begin, region.end_marker.end, {text.data + region.ours.begin, region.ours.end - region.ours.begin});
                break;
            }
            if (!count)
            {
                set_error("text: conflict_resolution: a choice that is no enumerator");
            }
            return count;
        }
    } // namespace text
} // namespace pyco
