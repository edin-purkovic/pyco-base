// guides.cpp - the guides' geometry, one pure function of boxes and points - no graph, no view - so
// a case asks it as the view does. Per axis, what moves - one box and some points - is matched against the candidates'
// lines and, for the box, its gaps in its row against the row's own; the nearest within the distance wins, ties by
// geometry and never by an id. What it answers is the correction on each axis, where the winning line lands,
// and what to draw: the lines the correction lands on and the equal gaps.

#include "internal.h"
#include <stdlib.h>

namespace pyco
{
    namespace diagram
    {
        static float64_t _guide_start(const guide_box_t &box, axis_t axis) { return axis == axis_t::across ? box.x : box.y; }

        static float64_t _guide_size(const guide_box_t &box, axis_t axis) { return axis == axis_t::across ? box.width : box.height; }

        static float64_t _guide_end(const guide_box_t &box, axis_t axis) { return _guide_start(box, axis) + _guide_size(box, axis); }

        static axis_t _guide_other(axis_t axis) { return axis == axis_t::across ? axis_t::down : axis_t::across; }

        // A box's lines on an axis - its start, its centre, its end - of which a point has one.
        static uint32_t _guide_lines(const guide_box_t &box, axis_t axis, bool point, float64_t lines[3])
        {
            lines[0] = _guide_start(box, axis);
            lines[1] = lines[0] + _guide_size(box, axis) * 0.5;
            lines[2] = _guide_end(box, axis);
            return point ? 1u : 3u;
        }

        // **The correction that puts a moving line on a candidate's**: the moving box's line `moving_line` (0 its start, 1 its
        // centre, 2 its end; a point its start) on the candidate's `line` - reckoned from the two starts and a term of the two
        // sizes, so two boxes of one size line up by one correction whichever of their three lines is asked, exactly, and a
        // start put on a start lands on it to the bit.
        static float64_t _guide_offset(const guide_box_t &candidate, uint32_t line, const guide_box_t &moving, uint32_t moving_line, axis_t axis)
        {
            float64_t sizes = (float64_t)line * _guide_size(candidate, axis) - (float64_t)moving_line * _guide_size(moving, axis);
            return _guide_start(candidate, axis) - _guide_start(moving, axis) + sizes * 0.5;
        }

        // How far apart two boxes stand on an axis, 0 where they overlap.
        static float64_t _guide_apart(const guide_box_t &first, const guide_box_t &second, axis_t axis)
        {
            float64_t gap = maximum(_guide_start(second, axis) - _guide_end(first, axis), _guide_start(first, axis) - _guide_end(second, axis));
            return maximum(gap, 0.0);
        }

        static guide_box_t _guide_point(const route_point_t &point) { return {point.x, point.y, 0.0, 0.0}; }

        // **A snap on one axis**: its correction and what decides a tie - a line before a gap, then the candidate nearer
        // across the other axis, then the correction toward the start, then the candidate's place across and along.
        struct _guide_match_t
        {
            float64_t offset;
            float64_t from, at; // the moving line's coordinate and the candidate's it lands on; a gap's, the box's start moved
            bool gap;
            float64_t apart;
            float64_t place_across, place_along;
            bool found;
            // a gap's: its size, and the neighbour the moving box keeps it from, before (true) or after it
            float64_t size;
            guide_box_t neighbour;
            bool before;
        };

        static bool _guide_better(const _guide_match_t &next, const _guide_match_t &best)
        {
            if (!best.found)
            {
                return true;
            }
            float64_t near = fabs(next.offset);
            float64_t far = fabs(best.offset);
            if (near != far)
            {
                return near < far;
            }
            if (next.gap != best.gap)
            {
                return !next.gap;
            }
            if (next.apart != best.apart)
            {
                return next.apart < best.apart;
            }
            if (next.offset != best.offset)
            {
                return next.offset < best.offset;
            }
            if (next.place_across != best.place_across)
            {
                return next.place_across < best.place_across;
            }
            return next.place_along < best.place_along;
        }

        static void _guide_consider(_guide_match_t *best, const _guide_match_t &next, float64_t distance)
        {
            if (fabs(next.offset) <= distance && _guide_better(next, *best))
            {
                *best = next;
            }
        }

        // The row's boxes in order along the axis, ties by the other axis and then by size.
        static int _guide_compare(const guide_box_t &a, const guide_box_t &b, axis_t axis)
        {
            axis_t other = _guide_other(axis);
            const float64_t keys[4][2] = {{_guide_start(a, axis), _guide_start(b, axis)},
                                          {_guide_start(a, other), _guide_start(b, other)},
                                          {_guide_size(a, axis), _guide_size(b, axis)},
                                          {_guide_size(a, other), _guide_size(b, other)}};
            for (uint32_t key = 0; key < 4; key++)
            {
                if (keys[key][0] != keys[key][1])
                {
                    return keys[key][0] < keys[key][1] ? -1 : 1;
                }
            }
            return 0;
        }

        static int _guide_across(const void *first, const void *second) { return _guide_compare(*(const guide_box_t *)first, *(const guide_box_t *)second, axis_t::across); }

        static int _guide_down(const void *first, const void *second) { return _guide_compare(*(const guide_box_t *)first, *(const guide_box_t *)second, axis_t::down); }

        // **The moving box's row** on an axis: the candidate boxes it overlaps on the other axis, in order along this one.
        static void _guide_row(const guide_moving_t &moving, const guide_candidate_t *candidates, uint32_t count, axis_t axis, list_t<guide_box_t> *row)
        {
            axis_t other = _guide_other(axis);
            row->length = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                const guide_box_t &box = candidates[index].box;
                if (!candidates[index].point && _guide_start(box, other) < _guide_end(moving.box, other) && _guide_end(box, other) > _guide_start(moving.box, other))
                {
                    list_push(row, box);
                }
            }
            if (row->length > 1)
            {
                qsort(row->data, row->length, sizeof(guide_box_t), axis == axis_t::across ? _guide_across : _guide_down);
            }
        }

        // Two boxes of the row next to each other, a gap between them.
        struct _guide_pair_t
        {
            guide_box_t first, second;
        };

        // Every gap between two boxes of the row next to each other - none reaching between them - that the moving box does
        // not stand in.
        static void _guide_row_gaps(const list_t<guide_box_t> &row, const guide_box_t &moving, axis_t axis, list_t<_guide_pair_t> *gaps)
        {
            gaps->length = 0;
            if (!row.length)
            {
                return;
            }
            uint32_t reaching = 0; // the box reaching furthest along so far
            for (uint32_t index = 1; index < row.length; index++)
            {
                float64_t from = _guide_end(row.data[reaching], axis);
                float64_t to = _guide_start(row.data[index], axis);
                bool stands_in = _guide_start(moving, axis) < to && _guide_end(moving, axis) > from;
                if (to > from && !stands_in)
                {
                    list_push(gaps, _guide_pair_t{row.data[reaching], row.data[index]});
                }
                if (_guide_end(row.data[index], axis) > from)
                {
                    reaching = index;
                }
            }
        }

        // The best snap on one axis, its row's gaps left in `gaps` for the marks.
        static _guide_match_t _guide_axis(const guide_moving_t &moving, const guide_candidate_t *candidates, uint32_t count, float64_t distance, axis_t axis,
                                          list_t<guide_box_t> *row, list_t<_guide_pair_t> *gaps)
        {
            axis_t other = _guide_other(axis);
            _guide_match_t best = {};
            for (uint32_t index = 0; index < count; index++)
            {
                const guide_candidate_t &candidate = candidates[index];
                uint32_t line_count = candidate.point ? 1u : 3u;
                _guide_match_t next = {};
                next.found = true;
                next.place_across = _guide_start(candidate.box, other);
                next.place_along = _guide_start(candidate.box, axis);
                // the box's lines against a box's
                float64_t candidate_lines[3] = {};
                _guide_lines(candidate.box, axis, candidate.point, candidate_lines);
                if (moving.boxed && !candidate.point)
                {
                    float64_t moving_lines[3] = {};
                    _guide_lines(moving.box, axis, false, moving_lines);
                    next.apart = _guide_apart(moving.box, candidate.box, other);
                    for (uint32_t line = 0; line < 3; line++)
                    {
                        for (uint32_t moving_line = 0; moving_line < 3; moving_line++)
                        {
                            next.offset = _guide_offset(candidate.box, line, moving.box, moving_line, axis);
                            next.from = moving_lines[moving_line];
                            next.at = candidate_lines[line];
                            _guide_consider(&best, next, distance);
                        }
                    }
                }
                // each point against a point's line and a box's three
                for (uint32_t point = 0; point < moving.point_count; point++)
                {
                    guide_box_t at = _guide_point(moving.points[point]);
                    next.apart = _guide_apart(at, candidate.box, other);
                    for (uint32_t line = 0; line < line_count; line++)
                    {
                        next.offset = _guide_offset(candidate.box, line, at, 0, axis);
                        next.from = _guide_start(at, axis);
                        next.at = candidate_lines[line];
                        _guide_consider(&best, next, distance);
                    }
                }
            }
            if (!moving.boxed)
            {
                return best;
            }
            // **equal gaps**: the box's gap to its nearest neighbour either side, against each of the row's own
            _guide_row(moving, candidates, count, axis, row);
            _guide_row_gaps(*row, moving.box, axis, gaps);
            const guide_box_t *before = nullptr;
            const guide_box_t *after = nullptr;
            for (uint32_t index = 0; index < row->length; index++)
            {
                const guide_box_t &box = row->data[index];
                if (_guide_end(box, axis) <= _guide_start(moving.box, axis) && (!before || _guide_end(box, axis) > _guide_end(*before, axis)))
                {
                    before = &box;
                }
                if (_guide_start(box, axis) >= _guide_end(moving.box, axis) && (!after || _guide_start(box, axis) < _guide_start(*after, axis)))
                {
                    after = &box;
                }
            }
            for (uint32_t index = 0; index < gaps->length; index++)
            {
                float64_t size = _guide_start(gaps->data[index].second, axis) - _guide_end(gaps->data[index].first, axis);
                const guide_box_t *sides[2] = {before, after};
                for (uint32_t side = 0; side < 2; side++)
                {
                    if (!sides[side])
                    {
                        continue;
                    }
                    _guide_match_t next = {};
                    next.found = true;
                    next.gap = true;
                    next.size = size;
                    next.neighbour = *sides[side];
                    next.before = side == 0;
                    next.offset = side == 0 ? _guide_end(*sides[side], axis) + size - _guide_start(moving.box, axis) : _guide_start(*sides[side], axis) - size - _guide_end(moving.box, axis);
                    next.from = _guide_start(moving.box, axis);
                    next.at = next.from + next.offset;
                    next.place_across = _guide_start(*sides[side], other);
                    next.place_along = _guide_start(*sides[side], axis);
                    _guide_consider(&best, next, distance);
                }
            }
            return best;
        }

        // A mark's place on the other axis: the middle of the two boxes' overlap there.
        static float64_t _guide_mark(const guide_box_t &first, const guide_box_t &second, axis_t other)
        {
            float64_t from = maximum(_guide_start(first, other), _guide_start(second, other));
            float64_t to = minimum(_guide_end(first, other), _guide_end(second, other));
            return from + (to - from) * 0.5;
        }

        // The lines an axis's correction lands on: every moving line whose offset to a candidate's line is the correction
        // exactly, each spanning, across the other axis, what moves - moved on both axes - and every candidate on it.
        static void _guide_draw_lines(const guide_moving_t &moving, const guide_candidate_t *candidates, uint32_t count, axis_t axis, float64_t correction,
                                      float64_t other_correction, list_t<guide_line_t> *out)
        {
            axis_t other = _guide_other(axis);
            uint32_t first = out->length;
            uint32_t moving_count = (moving.boxed ? 3u : 0u) + moving.point_count;
            for (uint32_t moving_line = 0; moving_line < moving_count; moving_line++)
            {
                bool point = moving_line >= (moving.boxed ? 3u : 0u);
                guide_box_t mover = point ? _guide_point(moving.points[moving_line - (moving.boxed ? 3u : 0u)]) : moving.box;
                uint32_t mover_line = point ? 0u : moving_line;
                float64_t from = _guide_start(mover, other) + other_correction;
                float64_t to = _guide_end(mover, other) + other_correction;
                bool on = false;
                float64_t at = 0.0;
                for (uint32_t index = 0; index < count; index++)
                {
                    const guide_candidate_t &candidate = candidates[index];
                    if (!point && candidate.point)
                    {
                        continue; // the box's lines are matched against boxes alone
                    }
                    float64_t candidate_lines[3] = {};
                    uint32_t line_count = _guide_lines(candidate.box, axis, candidate.point, candidate_lines);
                    for (uint32_t line = 0; line < line_count; line++)
                    {
                        if (_guide_offset(candidate.box, line, mover, mover_line, axis) == correction) // reckoned as the match was
                        {
                            on = true;
                            at = candidate_lines[line];
                            from = minimum(from, _guide_start(candidate.box, other));
                            to = maximum(to, _guide_end(candidate.box, other));
                        }
                    }
                }
                if (!on)
                {
                    continue;
                }
                // one line a place: the box's three lines of a box of no size, or a point on one of them, are one
                bool merged = false;
                for (uint32_t drawn = first; drawn < out->length && !merged; drawn++)
                {
                    guide_line_t &line = out->data[drawn];
                    if (line.at == at)
                    {
                        line.from = minimum(line.from, from);
                        line.to = maximum(line.to, to);
                        merged = true;
                    }
                }
                if (!merged)
                {
                    list_push(out, guide_line_t{axis, at, from, to});
                }
            }
        }

        // The gap marks of an axis's equal gap: the moving box's own, kept from its neighbour, and every gap of its row of
        // that size.
        static void _guide_draw_gaps(const guide_moving_t &moving, const _guide_match_t &match, const list_t<_guide_pair_t> &gaps, axis_t axis, float64_t other_correction,
                                     list_t<guide_gap_t> *out)
        {
            axis_t other = _guide_other(axis);
            guide_box_t moved = moving.box;
            if (other == axis_t::across)
            {
                moved.x += other_correction;
            }
            else
            {
                moved.y += other_correction;
            }
            float64_t from = match.before ? _guide_end(match.neighbour, axis) : _guide_start(match.neighbour, axis) - match.size;
            list_push(out, guide_gap_t{axis, from, from + match.size, _guide_mark(moved, match.neighbour, other)});
            for (uint32_t index = 0; index < gaps.length; index++)
            {
                const _guide_pair_t &pair = gaps.data[index];
                float64_t start = _guide_end(pair.first, axis);
                if (_guide_start(pair.second, axis) - start == match.size)
                {
                    list_push(out, guide_gap_t{axis, start, _guide_start(pair.second, axis), _guide_mark(pair.first, pair.second, other)});
                }
            }
        }

        void snap_guides(const guide_moving_t &moving, const guide_candidate_t *candidates, uint32_t count, float64_t distance, guides_t *out)
        {
            out->dx = 0.0;
            out->dy = 0.0;
            out->snapped_x = false;
            out->snapped_y = false;
            out->from_x = 0.0;
            out->at_x = 0.0;
            out->from_y = 0.0;
            out->at_y = 0.0;
            out->lines.length = 0;
            out->gaps.length = 0;
            list_t<guide_box_t> row = {};
            list_t<_guide_pair_t> gaps[2] = {};
            list_init(&row, out->lines.allocator);
            list_init(&gaps[0], out->lines.allocator);
            list_init(&gaps[1], out->lines.allocator);
            _guide_match_t matches[2] = {};
            const axis_t axes[2] = {axis_t::across, axis_t::down};
            for (uint32_t axis = 0; axis < 2; axis++)
            {
                matches[axis] = _guide_axis(moving, candidates, count, distance, axes[axis], &row, &gaps[axis]);
            }
            out->snapped_x = matches[0].found;
            out->snapped_y = matches[1].found;
            out->dx = matches[0].found ? matches[0].offset : 0.0;
            out->dy = matches[1].found ? matches[1].offset : 0.0;
            out->from_x = matches[0].found ? matches[0].from : 0.0;
            out->at_x = matches[0].found ? matches[0].at : 0.0;
            out->from_y = matches[1].found ? matches[1].from : 0.0;
            out->at_y = matches[1].found ? matches[1].at : 0.0;
            for (uint32_t axis = 0; axis < 2; axis++)
            {
                if (!matches[axis].found)
                {
                    continue;
                }
                float64_t other_correction = axis == 0 ? out->dy : out->dx;
                if (matches[axis].gap)
                {
                    _guide_draw_gaps(moving, matches[axis], gaps[axis], axes[axis], other_correction, &out->gaps);
                }
                else
                {
                    _guide_draw_lines(moving, candidates, count, axes[axis], matches[axis].offset, other_correction, &out->lines);
                }
            }
            list_free(&row);
            list_free(&gaps[0]);
            list_free(&gaps[1]);
        }
    } // namespace diagram
} // namespace pyco
