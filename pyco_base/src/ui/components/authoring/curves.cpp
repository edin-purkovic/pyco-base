// curves.cpp - the curve, the editor over it and the field around that.
//
// A curve is a piecewise cubic function y(x): points sorted by x, each with a tangent handle per
// side and a mode per side that says where that handle comes from. One type serves a tone curve,
// an easing, an animation channel, a falloff and an envelope - what tells them apart is which
// modes the points are in and which options the editor was given.
//
// Three rules hold the whole file up.
//
// **Every curve is a function of x.** A handle's x is clamped into its own segment, by the editor
// while it is being dragged and by the evaluation when it is read, so the x cubic is monotone and
// x -> t is one solve. A curve built by hand, read from a file or produced by a bug is still
// single-valued; there is no branch anywhere that has to cope with one that is not.
//
// **There is one inversion.** `pyco::bezier_parameter` in core is it, shared with
// `easing_evaluate` - two numeric inversions of a cubic agree only to the looser of their
// tolerances, and an easing and the curve drawn of that easing that disagreed would be the
// library contradicting itself in one picture.
//
// **The value is the caller's.** The editor writes the curve as a drag runs and reports
// `committed` at the release that changed it; it keeps no copy, so a programmatic change needs no
// second door.
// What it does keep is the snapshot Escape puts back, which lives only for the length of a drag.

#include "internal.h"
#include <math.h>
#include <string.h>

namespace pyco
{
    namespace ui
    {
        // Whether the points are no longer what the snapshot holds, and so whether a gesture was
        // an edit: a press and a release that moved nothing selected a point and edited nothing,
        // and an undo step for nothing is one a person has to press Undo through to reach the one
        // they wanted. Field by field and never a memcmp, which would compare the padding after
        // `broken` as well - levels' `_levels_differs`, for a list.
        static bool _curve_differs(const _authoring_snapshot_t &snapshot, const curve_t &curve)
        {
            if (snapshot.length != curve.points.length)
            {
                return true;
            }
            const curve_point_t *was = (const curve_point_t *)snapshot.bytes;
            for (uint32_t index = 0; index < curve.points.length; index++)
            {
                const curve_point_t &before = was[index];
                const curve_point_t &now = curve.points.data[index];
                if (before.position != now.position || before.in_handle != now.in_handle || before.out_handle != now.out_handle || before.in_mode != now.in_mode ||
                    before.out_mode != now.out_mode || before.broken != now.broken)
                {
                    return true;
                }
            }
            return false;
        }

        // ---- the domain ---------------------------------------------------------------------
        // "both equal -> 0..1" said once. A zeroed curve_t is a usable curve over the unit square,
        // which is what `= {}` being valid means here.

        static void _curve_domain(const curve_t &curve, float32_t *minimum_x, float32_t *maximum_x, float32_t *minimum_y, float32_t *maximum_y)
        {
            bool no_x = curve.minimum_x == curve.maximum_x;
            bool no_y = curve.minimum_y == curve.maximum_y;
            *minimum_x = no_x ? 0.0f : curve.minimum_x;
            *maximum_x = no_x ? 1.0f : curve.maximum_x;
            *minimum_y = no_y ? 0.0f : curve.minimum_y;
            *maximum_y = no_y ? 1.0f : curve.maximum_y;
        }

        // ---- the tangents a mode derives -----------------------------------------------------
        // `automatic` is pyco::monotone_slopes - the limiter is a forward sweep that writes
        // back, so a point's tangent is not a function of its two neighbours and the whole point
        // list has to be swept. That is the one expensive thing about evaluating a curve, and it
        // is why curve_bake exists beside curve_evaluate: the sweep is done once for every sample
        // a bake writes.
        //
        // The array is on the stack up to CURVE_MAXIMUM_POINTS, which is every curve the editor
        // can produce, so the ordinary path allocates **nothing at all**. That matters more than
        // it looks: the main thread's temporary arena is not given back until the end of the
        // frame, and a plot samples a column at a time, so an allocation here would be one per
        // column per editor per frame.
        //
        // A curve held in code or read from a file may hold more points than the editor would
        // ever add, and that path takes one temporary allocation per call. It is bounded and it
        // is not the drawing path - `curve_bake` sweeps once for every sample it writes and is
        // what the plot and any bulk reader go through - but a caller that evaluates such a curve
        // in a tight loop on the main thread is filling the frame's arena, and `curve_evaluate`'s
        // own note names the batch door for that reason.

        struct _curve_slopes_t
        {
            float32_t inline_slopes[CURVE_MAXIMUM_POINTS];
            float32_t *slopes; // null when no point is `automatic` and nothing had to be swept
        };

        static bool _curve_any_automatic(const curve_t &curve)
        {
            for (uint32_t index = 0; index < curve.points.length; index++)
            {
                const curve_point_t &point = curve.points.data[index];
                if (point.in_mode == curve_tangent_t::automatic || point.out_mode == curve_tangent_t::automatic)
                {
                    return true;
                }
            }
            return false;
        }

        static void _curve_slopes(const curve_t &curve, _curve_slopes_t *out)
        {
            out->slopes = nullptr;
            uint32_t count = curve.points.length;
            if (!count || !_curve_any_automatic(curve))
            {
                return;
            }
            // monotone_slopes wants the positions as a polyline; a curve_point_t is wider than a
            // vector2_t, so the positions are gathered. Both arrays are the same length, so the
            // one bound covers both.
            allocator_t *scratch = allocator_temporary();
            vector2_t *positions = nullptr;
            vector2_t inline_positions[CURVE_MAXIMUM_POINTS];
            if (count <= CURVE_MAXIMUM_POINTS)
            {
                positions = inline_positions;
                out->slopes = out->inline_slopes;
            }
            else
            {
                // A curve built in code or read from a file may hold more points than the editor
                // would ever add. One allocation for the whole sweep, and the doc on
                // curve_evaluate names curve_bake as the door for anything that reads in bulk.
                positions = allocate_array<vector2_t>(scratch, count);
                out->slopes = allocate_array<float32_t>(scratch, count);
                if (!positions || !out->slopes)
                {
                    out->slopes = nullptr;
                    return;
                }
            }
            for (uint32_t index = 0; index < count; index++)
            {
                positions[index] = curve.points.data[index].position;
            }
            monotone_slopes(positions, count, out->slopes);
        }

        // The spans either side of a point. An end has no segment on its outer side, so it borrows
        // the span of the side it does have - which is what makes "the mirror of their other side"
        // a definition rather than a special case in four places.
        static void _curve_spans(const curve_t &curve, uint32_t index, float32_t *span_in, float32_t *span_out)
        {
            uint32_t count = curve.points.length;
            const curve_point_t *points = curve.points.data;
            float32_t before = index > 0 ? points[index].position.x - points[index - 1].position.x : 0.0f;
            float32_t after = index + 1 < count ? points[index + 1].position.x - points[index].position.x : 0.0f;
            *span_in = before > 0.0f ? before : after;
            *span_out = after > 0.0f ? after : before;
        }

        static void _curve_point_handles(const curve_t &curve, uint32_t index, const float32_t *slopes, vector2_t *in_handle, vector2_t *out_handle)
        {
            uint32_t count = curve.points.length;
            const curve_point_t *points = curve.points.data;
            vector2_t in_result = {};
            vector2_t out_result = {};
            if (!count || index >= count)
            {
                if (in_handle)
                {
                    *in_handle = in_result;
                }
                if (out_handle)
                {
                    *out_handle = out_result;
                }
                return;
            }
            const curve_point_t &point = points[index];
            float32_t span_in = 0.0f;
            float32_t span_out = 0.0f;
            _curve_spans(curve, index, &span_in, &span_out);
            float32_t slope = slopes ? slopes[index] : 0.0f;
            bool has_before = index > 0;
            bool has_after = index + 1 < count;

            // the out side
            switch (point.out_mode)
            {
            case curve_tangent_t::free:
            {
                out_result = {clamp(point.out_handle.x, 0.0f, span_out), point.out_handle.y};
                break;
            }
            case curve_tangent_t::linear:
            {
                if (has_after)
                {
                    vector2_t run = points[index + 1].position - point.position;
                    out_result = {run.x / 3.0f, run.y / 3.0f};
                }
                break;
            }
            case curve_tangent_t::constant:
            {
                // flat: the segment holds this point's value and the step is at the next point
                out_result = {span_out / 3.0f, 0.0f};
                break;
            }
            case curve_tangent_t::automatic:
            {
                out_result = {span_out / 3.0f, slope * span_out / 3.0f};
                break;
            }
            }

            // the in side. `constant` reads as `linear` here: a step is a property of the segment
            // that *leaves* a point, and there is nothing for it to say about the one arriving.
            switch (point.in_mode)
            {
            case curve_tangent_t::free:
            {
                in_result = {clamp(point.in_handle.x, -span_in, 0.0f), point.in_handle.y};
                break;
            }
            case curve_tangent_t::linear:
            case curve_tangent_t::constant:
            {
                if (has_before)
                {
                    vector2_t run = points[index - 1].position - point.position;
                    in_result = {run.x / 3.0f, run.y / 3.0f};
                }
                break;
            }
            case curve_tangent_t::automatic:
            {
                in_result = {-span_in / 3.0f, -slope * span_in / 3.0f};
                break;
            }
            }

            // The first point's in and the last point's out are the mirror of their other side -
            // there is no neighbour to derive them from, and a stalk that collapsed to nothing
            // would draw as a point with no tangent at all. A `free` side keeps what it was given.
            if (!has_before && point.in_mode != curve_tangent_t::free)
            {
                in_result = {-out_result.x, -out_result.y};
            }
            if (!has_after && point.out_mode != curve_tangent_t::free)
            {
                out_result = {-in_result.x, -in_result.y};
            }
            if (in_handle)
            {
                *in_handle = in_result;
            }
            if (out_handle)
            {
                *out_handle = out_result;
            }
        }

        void curve_handles(const curve_t &curve, uint32_t index, vector2_t *in_handle, vector2_t *out_handle)
        {
            _curve_slopes_t slopes = {};
            _curve_slopes(curve, &slopes);
            _curve_point_handles(curve, index, slopes.slopes, in_handle, out_handle);
        }

        // ---- evaluation ----------------------------------------------------------------------

        // The segment from P0 to P1 at x. The x cubic is inverted by core's one solver and the y
        // cubic is then evaluated in the curve's own units - not normalised to the unit square,
        // because a segment whose two ends share a y has no rise to divide by and a flat segment
        // with turned handles is an ordinary thing to draw.
        static float32_t _curve_segment(const curve_point_t &first, vector2_t out_handle, const curve_point_t &second, vector2_t in_handle, float32_t x)
        {
            float32_t span = second.position.x - first.position.x;
            if (!(span > 0.0f))
            {
                return first.position.y;
            }
            if (first.out_mode == curve_tangent_t::constant)
            {
                return first.position.y; // a step: the value holds and the jump is at `second`
            }
            float32_t normalised_x = clamp((x - first.position.x) / span, 0.0f, 1.0f);
            // The clamp said again where the curve is *read*, so a handle written past its segment
            // by hand or by a file still describes a function.
            float32_t control_first = clamp(out_handle.x / span, 0.0f, 1.0f);
            float32_t control_second = clamp(1.0f + in_handle.x / span, 0.0f, 1.0f);
            float32_t t = bezier_parameter(control_first, control_second, normalised_x);
            float32_t y0 = first.position.y;
            float32_t y1 = first.position.y + out_handle.y;
            float32_t y2 = second.position.y + in_handle.y;
            float32_t y3 = second.position.y;
            float32_t inverse = 1.0f - t;
            return inverse * inverse * inverse * y0 + 3.0f * inverse * inverse * t * y1 + 3.0f * inverse * t * t * y2 + t * t * t * y3;
        }

        // The largest index whose x is at or before `x`; `count` when x is before every point.
        static uint32_t _curve_segment_at(const curve_t &curve, float32_t x)
        {
            uint32_t count = curve.points.length;
            const curve_point_t *points = curve.points.data;
            if (!count || x < points[0].position.x)
            {
                return count;
            }
            uint32_t low = 0;
            uint32_t high = count - 1;
            while (low < high)
            {
                uint32_t middle = low + (high - low + 1) / 2;
                if (points[middle].position.x <= x)
                {
                    low = middle;
                }
                else
                {
                    high = middle - 1;
                }
            }
            return low;
        }

        // The tangent the curve leaves each end with, for `curve_extrapolation_t::linear`: the
        // first segment's slope at its start and the last one's at its finish, both read off the
        // handle that describes them.
        static float32_t _curve_end_slope(const curve_t &curve, const float32_t *slopes, bool at_end)
        {
            uint32_t count = curve.points.length;
            if (count < 2)
            {
                return 0.0f;
            }
            uint32_t index = at_end ? count - 1 : 0;
            vector2_t in_handle = {};
            vector2_t out_handle = {};
            _curve_point_handles(curve, index, slopes, &in_handle, &out_handle);
            vector2_t handle = at_end ? in_handle : out_handle;
            return fabsf(handle.x) > 1.0e-9f ? handle.y / handle.x : 0.0f;
        }

        static float32_t _curve_evaluate(const curve_t &curve, const float32_t *slopes, float32_t x);

        // Before the first point and after the last, as curve_extrapolation_t says. `loop` and
        // `ping_pong` fold x back into the points' own span and read it there, so they cost one
        // wrap and share every other line with an ordinary read.
        static float32_t _curve_extrapolate(const curve_t &curve, const float32_t *slopes, float32_t x, bool after)
        {
            uint32_t count = curve.points.length;
            const curve_point_t *points = curve.points.data;
            float32_t first_x = points[0].position.x;
            float32_t last_x = points[count - 1].position.x;
            float32_t edge_y = after ? points[count - 1].position.y : points[0].position.y;
            curve_extrapolation_t rule = after ? curve.after : curve.before;
            switch (rule)
            {
            case curve_extrapolation_t::constant:
            {
                return edge_y;
            }
            case curve_extrapolation_t::linear:
            {
                float32_t edge_x = after ? last_x : first_x;
                return edge_y + _curve_end_slope(curve, slopes, after) * (x - edge_x);
            }
            case curve_extrapolation_t::loop:
            case curve_extrapolation_t::ping_pong:
            {
                float32_t span = last_x - first_x;
                if (!(span > 0.0f))
                {
                    return edge_y;
                }
                float32_t period = rule == curve_extrapolation_t::ping_pong ? span * 2.0f : span;
                float32_t offset = fmodf(x - first_x, period);
                if (offset < 0.0f)
                {
                    offset += period;
                }
                if (rule == curve_extrapolation_t::ping_pong && offset > span)
                {
                    offset = period - offset;
                }
                return _curve_evaluate(curve, slopes, first_x + offset);
            }
            }
            return edge_y;
        }

        static float32_t _curve_evaluate(const curve_t &curve, const float32_t *slopes, float32_t x)
        {
            uint32_t count = curve.points.length;
            const curve_point_t *points = curve.points.data;
            if (!count)
            {
                return 0.0f;
            }
            if (count == 1)
            {
                return points[0].position.y;
            }
            if (x < points[0].position.x)
            {
                return _curve_extrapolate(curve, slopes, x, false);
            }
            if (x > points[count - 1].position.x)
            {
                return _curve_extrapolate(curve, slopes, x, true);
            }
            uint32_t index = _curve_segment_at(curve, x);
            if (index + 1 >= count)
            {
                return points[count - 1].position.y;
            }
            vector2_t out_handle = {};
            vector2_t in_handle = {};
            _curve_point_handles(curve, index, slopes, nullptr, &out_handle);
            _curve_point_handles(curve, index + 1, slopes, &in_handle, nullptr);
            return _curve_segment(points[index], out_handle, points[index + 1], in_handle, x);
        }

        float32_t curve_evaluate(const curve_t &curve, float32_t x)
        {
            _curve_slopes_t slopes = {};
            _curve_slopes(curve, &slopes);
            return _curve_evaluate(curve, slopes.slopes, x);
        }

        void curve_bake(const curve_t &curve, float32_t *out, uint32_t count, float32_t from_x, float32_t to_x)
        {
            if (!out || !count)
            {
                return;
            }
            // One sweep for every sample: this is the batch door curve_evaluate's own note points
            // at, and what the editor draws a pixel column at a time with.
            _curve_slopes_t slopes = {};
            _curve_slopes(curve, &slopes);
            if (count == 1)
            {
                out[0] = _curve_evaluate(curve, slopes.slopes, from_x);
                return;
            }
            float32_t step = (to_x - from_x) / (float32_t)(count - 1);
            for (uint32_t index = 0; index < count; index++)
            {
                // from + index * step rather than an accumulator: a running sum drifts over a
                // thousand columns and the last sample would miss to_x by a visible amount.
                out[index] = _curve_evaluate(curve, slopes.slopes, from_x + step * (float32_t)index);
            }
        }

        // ---- the list --------------------------------------------------------------------------

        void curve_free(curve_t *curve)
        {
            if (!curve)
            {
                return;
            }
            list_free(&curve->points);
        }

        void curve_clear(curve_t *curve)
        {
            if (!curve)
            {
                return;
            }
            list_clear(&curve->points);
        }

        uint32_t curve_add(curve_t *curve, const curve_point_t &point)
        {
            if (!curve)
            {
                return 0;
            }
            if (!curve->points.allocator)
            {
                curve->points.allocator = curve->allocator ? curve->allocator : allocator_default();
            }
            uint32_t count = curve->points.length;
            uint32_t index = 0;
            while (index < count && curve->points.data[index].position.x < point.position.x)
            {
                index++;
            }
            // A point already at that x is replaced rather than joined by a twin: two points at one
            // x is the one shape that is not a function of x, so it cannot be allowed to exist.
            if (index < count && curve->points.data[index].position.x == point.position.x)
            {
                curve->points.data[index] = point;
                return index;
            }
            if (!list_push(&curve->points, point))
            {
                return count;
            }
            for (uint32_t moved = curve->points.length - 1; moved > index; moved--)
            {
                curve->points.data[moved] = curve->points.data[moved - 1];
            }
            curve->points.data[index] = point;
            return index;
        }

        uint32_t curve_insert(curve_t *curve, float32_t x)
        {
            if (!curve)
            {
                return 0;
            }
            curve_point_t point = {};
            point.position = {x, curve_evaluate(*curve, x)};
            point.in_mode = curve_tangent_t::automatic;
            point.out_mode = curve_tangent_t::automatic;
            return curve_add(curve, point);
        }

        void curve_remove(curve_t *curve, uint32_t index)
        {
            if (!curve || index >= curve->points.length)
            {
                return;
            }
            list_remove_ordered(&curve->points, index);
        }

        uint32_t curve_index_at(const curve_t &curve, float32_t x, float32_t tolerance)
        {
            uint32_t count = curve.points.length;
            uint32_t best = count;
            float32_t best_distance = tolerance;
            for (uint32_t index = 0; index < count; index++)
            {
                float32_t distance = fabsf(curve.points.data[index].position.x - x);
                if (distance <= best_distance)
                {
                    best_distance = distance;
                    best = index;
                }
            }
            return best;
        }

        // ---- the editor ------------------------------------------------------------------------
        // One item is the plot: focusable, a tab stop, holding the chords and the drag. The points
        // and the tangent handles are **absolute child items** placed at this frame's projected
        // positions, which is the whole reason this is not built on begin_chart / end_chart - a
        // chart fits its domain from its marks inside end_chart, and a handle has to be an item
        // *now*, at a place the domain already decides.
        //
        // Nothing the children carry is drawn: every mark is recorded into the plot's own buffer,
        // in one order, and the children exist only to be hit. That keeps the drawing one pass and
        // means a mark and its target are the same rectangle by construction
        // (`_authoring_handle_box`).

        enum class _curve_drag_t : uint32_t
        {
            none = 0,
            points, // one or more selected points, by the same delta
            handle, // one tangent handle
            box,    // a rubber band over empty space
            pan,    // the view under Space or the middle button
        };

        struct _curve_state_t
        {
            list_t<uint64_t> selection;     // point indices, sorted, through _id_set_listed
            _authoring_snapshot_t snapshot; // the points as they were at the press; Escape puts them back
            _curve_drag_t drag;
            uint32_t drag_point;    // `points`: the one pressed. `handle`: whose handle
            bool drag_in_handle;    // `handle`: which side
            bool drag_added;        // this drag began by adding a point, so the snapshot predates it
            bool drag_broke;        // Alt broke the point during this handle drag
            vector2_t press_value;  // the curve-space point under the press
            vector2_t press_handle; // the handle as it was at the press
            vector2_t box_from, box_to;
            bool box_additive;
            // A selection change a press held back until it knows whether the press became a
            // drag. Index + 1, so 0 is "nothing pending".
            uint32_t deselect_pending; // Shift on a point that was already selected
            uint32_t narrow_pending;   // a plain press inside a selection of several
            bool view_set;
            float32_t view_minimum_x, view_maximum_x, view_minimum_y, view_maximum_y;
            float32_t press_minimum_x, press_maximum_x, press_minimum_y, press_maximum_y;
            uint64_t applied_select; // the select request's serial this editor has already taken
        };

        // The selection an app asks for from outside. Its own kind under the same id, because the
        // store applies **one writer per entry** and the last one applied wins - a select() that
        // wrote the editor's own entry would throw away everything curve_editor put in its copy
        // that frame, drag and view included. Five doors, five kinds, is the code editor's rule
        // and this is the same trap said again.
        struct _curve_select_request_t
        {
            uint64_t serial; // bumped per call; the editor remembers the one it last applied
            uint32_t count;
            uint32_t indices[CURVE_MAXIMUM_POINTS];
        };

        static void _curve_state_release(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data);
            _curve_state_t *state = (_curve_state_t *)value;
            if (!state)
            {
                return;
            }
            list_free(&state->selection);
            _authoring_snapshot_free(&state->snapshot);
        }

        static state_kind_t _curve_state_kind(context_t owner)
        {
            return register_state(owner, "ui.curve_editor", sizeof(_curve_state_t), alignof(_curve_state_t), state_lifetime_t::while_declared,
                                  _curve_state_release, nullptr);
        }

        static state_kind_t _curve_select_kind(context_t owner)
        {
            return register_state(owner, "ui.curve_editor.select", sizeof(_curve_select_request_t), alignof(_curve_select_request_t),
                                  state_lifetime_t::while_declared);
        }

        // ---- the projection ---------------------------------------------------------------------

        struct _curve_plot_t
        {
            bool valid;
            rectangle_t area; // points, in the element's own space
            scale_t x, y;
            float32_t minimum_x, maximum_x, minimum_y, maximum_y;
        };

        static vector2_t _curve_project(const _curve_plot_t &plot, vector2_t value)
        {
            return {scale_project(plot.x, value.x), scale_project(plot.y, value.y)};
        }

        static vector2_t _curve_unproject(const _curve_plot_t &plot, vector2_t point)
        {
            return {(float32_t)scale_invert(plot.x, point.x), (float32_t)scale_invert(plot.y, point.y)};
        }

        // `element` is last frame's pixels and `points_scale` the scale they were solved at - the
        // item's, never this frame's, which is another number while a zoom moves.
        static _curve_plot_t _curve_geometry(const curve_t &curve, const _curve_state_t &state, const curve_editor_options_t &options,
                                             rectangle_t element, float32_t points_scale)
        {
            _curve_plot_t plot = {};
            float32_t width = element.width / points_scale;
            float32_t height = element.height / points_scale;
            if (!(width > 1.0f) || !(height > 1.0f))
            {
                return plot; // the frame before the solve has placed it: nothing is drawn and nothing is hit
            }
            // The plot does not use the element's last few points, all round. A curve's first and
            // last points stand on the domain's own x edges, so with no margin their marks are
            // half outside the element - drawn clipped, and outside what the hit test answers for,
            // which makes the two most-dragged points of a tone curve impossible to grab. Every
            // curve editor leaves this room and this is why.
            float32_t margin = CURVE_PLOT_MARGIN;
            if (width < margin * 4.0f || height < margin * 4.0f)
            {
                margin = 0.0f; // a plot too small to spare it is better drawn whole than not drawn
            }
            plot.area = {margin, margin, width - margin * 2.0f, height - margin * 2.0f};
            if (options.square)
            {
                // held to 1:1 and centred, which is what a tone curve is: the identity has to be
                // the diagonal of a square or it says nothing
                float32_t side = plot.area.width < plot.area.height ? plot.area.width : plot.area.height;
                plot.area = {(width - side) * 0.5f, (height - side) * 0.5f, side, side};
            }
            float32_t domain_minimum_x = 0.0f, domain_maximum_x = 0.0f, domain_minimum_y = 0.0f, domain_maximum_y = 0.0f;
            _curve_domain(curve, &domain_minimum_x, &domain_maximum_x, &domain_minimum_y, &domain_maximum_y);
            plot.minimum_x = state.view_set ? state.view_minimum_x : domain_minimum_x;
            plot.maximum_x = state.view_set ? state.view_maximum_x : domain_maximum_x;
            plot.minimum_y = state.view_set ? state.view_minimum_y : domain_minimum_y;
            plot.maximum_y = state.view_set ? state.view_maximum_y : domain_maximum_y;
            plot.x = scale_linear(plot.minimum_x, plot.maximum_x, plot.area.x, plot.area.x + plot.area.width);
            // reversed: y grows upward in a curve and downward on a screen
            plot.y = scale_linear(plot.minimum_y, plot.maximum_y, plot.area.y + plot.area.height, plot.area.y);
            plot.valid = scale_valid(plot.x) && scale_valid(plot.y);
            return plot;
        }

        static void _curve_store_view(_curve_state_t *state, const scale_t &x, const scale_t &y)
        {
            state->view_set = true;
            state->view_minimum_x = (float32_t)x.domain_minimum;
            state->view_maximum_x = (float32_t)x.domain_maximum;
            state->view_minimum_y = (float32_t)y.domain_minimum;
            state->view_maximum_y = (float32_t)y.domain_maximum;
        }

        // ---- the selection ----------------------------------------------------------------------
        // Indices, through the same sorted set every list-shaped component in the library keeps its
        // ids in. They shift when a point is added or removed, which is the one thing an index-based
        // selection has to be told about - and it is told here rather than by each caller.

        // Whether the selection this frame is a different set from the one handed in. Reported
        // changes have to *be* changes: a caller that rebuilds a properties pane on
        // `selection_changed` would otherwise rebuild it on every drag start and on every press
        // that reselected what was already selected.
        static uint32_t _curve_selection_copy(const _curve_state_t &state, uint64_t *out)
        {
            uint32_t count = state.selection.length < CURVE_MAXIMUM_POINTS ? state.selection.length : CURVE_MAXIMUM_POINTS;
            memcpy(out, state.selection.data, (size_t)count * sizeof(uint64_t));
            return count;
        }

        static bool _curve_selection_differs(const _curve_state_t &state, const uint64_t *previous, uint32_t previous_count)
        {
            // A selection longer than the editor can ever produce is not compared: the honest
            // answer for a set that does not fit the copy is "assume it moved".
            if (state.selection.length > CURVE_MAXIMUM_POINTS || previous_count > CURVE_MAXIMUM_POINTS)
            {
                return true;
            }
            if (state.selection.length != previous_count)
            {
                return true;
            }
            return memcmp(state.selection.data, previous, (size_t)previous_count * sizeof(uint64_t)) != 0;
        }

        static bool _curve_selected(const _curve_state_t &state, uint32_t index)
        {
            return _id_listed(state.selection.data, state.selection.length, (uint64_t)index);
        }

        static void _curve_select_only(_curve_state_t *state, uint32_t index)
        {
            list_clear(&state->selection);
            _id_set_listed(&state->selection, (uint64_t)index, true);
        }

        static void _curve_selection_shift(_curve_state_t *state, uint32_t from, int32_t by)
        {
            for (uint32_t entry = 0; entry < state->selection.length; entry++)
            {
                uint64_t index = state->selection.data[entry];
                if (index >= from)
                {
                    state->selection.data[entry] = (uint64_t)((int64_t)index + by);
                }
            }
        }

        // A point may go behind the editor's back - the caller owns the curve - so a selection that
        // names one that is no longer there is trimmed rather than answered with.
        static void _curve_selection_trim(_curve_state_t *state, uint32_t count)
        {
            uint32_t kept = 0;
            for (uint32_t entry = 0; entry < state->selection.length; entry++)
            {
                if (state->selection.data[entry] < count)
                {
                    state->selection.data[kept++] = state->selection.data[entry];
                }
            }
            state->selection.length = kept;
        }

        // ---- the gestures ------------------------------------------------------------------------

        static bool _curve_snap_held(builder_t builder)
        {
            return (modifiers(builder) & application::MODIFIER_SHIFT) != 0;
        }

        static float32_t _curve_snap_value(float32_t value, float32_t step)
        {
            if (!(step > 0.0f))
            {
                return value;
            }
            return step * floorf(value / step + 0.5f);
        }

        // Which selected points move in x at all. `lock_x` fixes a lookup table's shape and
        // `lock_ends` pins the two ends to the domain's edges - both still move in y.
        static bool _curve_moves_in_x(const curve_t &curve, const _curve_state_t &state, const curve_editor_options_t &options, uint32_t index)
        {
            if (options.lock_x || !_curve_selected(state, index))
            {
                return false;
            }
            return !(options.lock_ends && (index == 0 || index + 1 == curve.points.length));
        }

        // **The selection moves rigidly**: one delta, clamped by the tightest constraint any
        // member is under, and that one clamped delta applied to every one of them.
        //
        // Clamping each point separately against its neighbours' *current* positions distorts the
        // group, because the walk has to happen in some order: a rightward drag clamps point i
        // against point i+1 before i+1 has moved this frame, so a single frame's travel larger
        // than the spacing between two adjacent selected points squeezes them together - and the
        // release frame applies no travel at all, so whatever the last motion frame left is what
        // stays. "A point stops against its neighbour" is therefore said as **"the group stops
        // when any member does"**, which is what every animation editor does and what needs no
        // rule about the order of the walk.
        //
        // A neighbour that moves by the same delta constrains nothing - the spacing between two
        // selected points is preserved by construction - so only a neighbour that stays put is
        // asked about, which is what makes a locked end a wall to the points beside it.
        static vector2_t _curve_clamp_delta(const curve_t &curve, const _curve_state_t &state, const curve_editor_options_t &options,
                                            vector2_t wanted, const curve_point_t *origins, uint32_t origin_count,
                                            float32_t domain_minimum_x, float32_t domain_maximum_x, float32_t domain_minimum_y, float32_t domain_maximum_y)
        {
            constexpr float32_t UNBOUNDED = 1.0e30f;
            float32_t gap = (domain_maximum_x - domain_minimum_x) * CURVE_MINIMUM_SPACING;
            float32_t lowest_x = -UNBOUNDED, highest_x = UNBOUNDED;
            float32_t lowest_y = -UNBOUNDED, highest_y = UNBOUNDED;
            uint32_t count = curve.points.length;
            for (uint32_t entry = 0; entry < state.selection.length; entry++)
            {
                uint32_t index = (uint32_t)state.selection.data[entry];
                if (index >= count)
                {
                    continue;
                }
                vector2_t origin = origins && index < origin_count ? origins[index].position : curve.points.data[index].position;
                float32_t low_y = domain_minimum_y - origin.y;
                float32_t high_y = domain_maximum_y - origin.y;
                lowest_y = low_y > lowest_y ? low_y : lowest_y;
                highest_y = high_y < highest_y ? high_y : highest_y;
                if (!_curve_moves_in_x(curve, state, options, index))
                {
                    continue;
                }
                float32_t low = domain_minimum_x;
                float32_t high = domain_maximum_x;
                if (index > 0 && !_curve_moves_in_x(curve, state, options, index - 1))
                {
                    low = curve.points.data[index - 1].position.x + gap;
                }
                if (index + 1 < count && !_curve_moves_in_x(curve, state, options, index + 1))
                {
                    high = curve.points.data[index + 1].position.x - gap;
                }
                float32_t low_x = low - origin.x;
                float32_t high_x = high - origin.x;
                lowest_x = low_x > lowest_x ? low_x : lowest_x;
                highest_x = high_x < highest_x ? high_x : highest_x;
            }
            // An over-constrained group - two selected points already closer than the gap - has
            // its bounds crossed; the lower one wins, which holds the group still rather than
            // letting it jump to satisfy an upper bound it is already past.
            highest_x = highest_x < lowest_x ? lowest_x : highest_x;
            highest_y = highest_y < lowest_y ? lowest_y : highest_y;
            return {clamp(wanted.x, lowest_x, highest_x), clamp(wanted.y, lowest_y, highest_y)};
        }

        // ...and applying it. `origins` is where the selection stood when the gesture began (the
        // drag's snapshot) or null for a keyboard nudge, which moves from where the points are.
        static bool _curve_move_selection(curve_t *curve, const _curve_state_t &state, const curve_editor_options_t &options, vector2_t delta,
                                          const curve_point_t *origins, uint32_t origin_count,
                                          float32_t domain_minimum_x, float32_t domain_maximum_x, float32_t domain_minimum_y, float32_t domain_maximum_y)
        {
            vector2_t settled_delta = _curve_clamp_delta(*curve, state, options, delta, origins, origin_count,
                                                         domain_minimum_x, domain_maximum_x, domain_minimum_y, domain_maximum_y);
            bool moved = false;
            for (uint32_t entry = 0; entry < state.selection.length; entry++)
            {
                uint32_t index = (uint32_t)state.selection.data[entry];
                if (index >= curve->points.length)
                {
                    continue;
                }
                vector2_t origin = origins && index < origin_count ? origins[index].position : curve->points.data[index].position;
                vector2_t settled = curve->points.data[index].position;
                settled.y = clamp(origin.y + settled_delta.y, domain_minimum_y, domain_maximum_y);
                if (_curve_moves_in_x(*curve, state, options, index))
                {
                    settled.x = origin.x + settled_delta.x;
                }
                if (settled != curve->points.data[index].position)
                {
                    curve->points.data[index].position = settled;
                    moved = true;
                }
            }
            return moved;
        }

        // The keys a focused plot takes. Escape is declared **only while there is something for it
        // to do** - a drag to cancel or a selection to clear - exactly as a field's is, so an
        // editor inside a dialog lets Escape through to the dialog when it has nothing to say.
        // One frame behind, like every item option.
        constexpr uint32_t CURVE_CHORDS = 10;

        static uint32_t _curve_chords(chord_t *chords, const curve_editor_options_t &options)
        {
            uint32_t count = 0;
            chords[count++] = {application::key_t::left, 0};
            chords[count++] = {application::key_t::right, 0};
            chords[count++] = {application::key_t::up, 0};
            chords[count++] = {application::key_t::down, 0};
            chords[count++] = {application::key_t::left, application::MODIFIER_SHIFT};
            chords[count++] = {application::key_t::right, application::MODIFIER_SHIFT};
            chords[count++] = {application::key_t::up, application::MODIFIER_SHIFT};
            chords[count++] = {application::key_t::down, application::MODIFIER_SHIFT};
            if (!options.read_only)
            {
                chords[count++] = {application::key_t::delete_key, 0};
                chords[count++] = {application::key_t::backspace, 0};
            }
            return count;
        }

        constexpr uint32_t CURVE_EXTRA_CHORDS = 4;

        static uint32_t _curve_extra_chords(chord_t *chords, const _curve_state_t &state, const curve_editor_options_t &options)
        {
            uint32_t count = 0;
            chords[count++] = {application::key_t::a, application::MODIFIER_CONTROL};
            chords[count++] = {application::key_t::a, application::MODIFIER_SUPER};
            if (options.interactions & CURVE_RESET)
            {
                chords[count++] = {application::key_t::home, 0};
            }
            // declared only while it has something to do, or a dialog around this editor could
            // never be cancelled from inside it
            if (state.drag != _curve_drag_t::none || state.selection.length)
            {
                chords[count++] = {application::key_t::escape, 0};
            }
            return count;
        }

        // ---- the drawing -------------------------------------------------------------------------

        _curve_tokens_t _curve_theme(const theme_t &tokens, color_t color)
        {
            _curve_tokens_t out = {};
            out.plot_background = tokens.chart.plot_background.a > 0.0f ? tokens.chart.plot_background : tokens.background;
            // `border`, never `divider` - divider is every preset's background_recessed value, so a
            // grid line drawn in it on a plot whose ground is the page is invisible on the light
            // presets. The chart's own finding, and the same tokens for the same reason.
            out.grid = tokens.chart.grid.a > 0.0f ? tokens.chart.grid : tokens.border;
            out.grid_minor = tokens.chart.grid_minor.a > 0.0f ? tokens.chart.grid_minor : _fade(out.grid, 0.4f);
            out.line = color.a > 0.0f ? color : tokens.accent;
            out.selected = tokens.selection.a > 0.0f ? tokens.selection : tokens.accent;
            out.muted = tokens.text_muted;
            out.box = _fade(out.selected, 0.25f);
            return out;
        }

        static _curve_tokens_t _curve_tokens(builder_t builder, const curve_editor_options_t &options)
        {
            _curve_tokens_t out = _curve_theme(theme(builder), options.color);
            out.text = text_context(context(builder));
            out.style.face = face(builder);
            out.style.pixel_size = font_size(builder) * scale(builder);
            return out;
        }

        // The active curve, sampled **per pixel column of the plot** - bounded by the width and
        // never by the point count, so a 256-point curve and a two-point one cost the same to draw
        // and a curve with more points than the plot has columns cannot make the frame quadratic.
        static void _curve_draw_line(render_buffer_t buffer, const curve_t &curve, const _curve_plot_t &plot, float32_t points_scale,
                                     color_t color, float32_t width, allocator_t *scratch)
        {
            uint32_t columns = (uint32_t)(plot.area.width * points_scale);
            columns = columns < 2 ? 2 : (columns > CURVE_MAXIMUM_PLOT_SAMPLES ? CURVE_MAXIMUM_PLOT_SAMPLES : columns);
            float32_t *values = allocate_array<float32_t>(scratch, columns);
            vector2_t *line = allocate_array<vector2_t>(scratch, columns);
            if (!values || !line)
            {
                return;
            }
            curve_bake(curve, values, columns, plot.minimum_x, plot.maximum_x);
            for (uint32_t column = 0; column < columns; column++)
            {
                float32_t x = plot.area.x + plot.area.width * (float32_t)column / (float32_t)(columns - 1);
                line[column] = {x, scale_project(plot.y, values[column])};
            }
            add_stroke(buffer, line, columns, {.width = points(width), .cap = shapes::cap_t::butt, .join = shapes::join_t::round, .paint = solid(color)});
        }

        static void _curve_draw_grid(builder_t builder, render_buffer_t buffer, const _curve_plot_t &plot, const _curve_tokens_t &tokens, allocator_t *scratch)
        {
            constexpr uint32_t TICK_CAPACITY = 32;
            tick_t ticks[TICK_CAPACITY];
            uint32_t count = scale_ticks(plot.x, ticks, TICK_CAPACITY, {}, scratch);
            for (uint32_t index = 0; index < count; index++)
            {
                vector2_t line[2] = {{ticks[index].position, plot.area.y}, {ticks[index].position, plot.area.y + plot.area.height}};
                add_stroke(buffer, line, 2, {.width = pixels(1), .paint = solid(ticks[index].major ? tokens.grid : tokens.grid_minor)});
            }
            count = scale_ticks(plot.y, ticks, TICK_CAPACITY, {}, scratch);
            for (uint32_t index = 0; index < count; index++)
            {
                vector2_t line[2] = {{plot.area.x, ticks[index].position}, {plot.area.x + plot.area.width, ticks[index].position}};
                add_stroke(buffer, line, 2, {.width = pixels(1), .paint = solid(ticks[index].major ? tokens.grid : tokens.grid_minor)});
            }
            PYCO_UNUSED(builder);
        }

        // Removes the selected points, newest index first so the ones still to go keep their
        // places. The two ends are kept under `lock_ends` and nothing goes under `lock_x`, which
        // is what those options mean: a lookup table's shape is fixed.
        static bool _curve_remove_selected(curve_t *curve, _curve_state_t *state, const curve_editor_options_t &options, uint32_t *lowest)
        {
            if (options.lock_x || options.read_only || !state->selection.length)
            {
                return false;
            }
            bool removed = false;
            for (uint32_t entry = state->selection.length; entry > 0; entry--)
            {
                uint32_t index = (uint32_t)state->selection.data[entry - 1];
                if (index >= curve->points.length)
                {
                    continue;
                }
                if (options.lock_ends && (index == 0 || index + 1 == curve->points.length))
                {
                    continue;
                }
                curve_remove(curve, index);
                *lowest = index;
                removed = true;
            }
            if (removed)
            {
                list_clear(&state->selection);
            }
            return removed;
        }

        curve_event_t curve_editor(builder_t builder, const char *label, curve_t *curve, const curve_editor_options_t &options, source_t source)
        {
            curve_event_t event = {};
            if (!curve)
            {
                set_error("ui::curve_editor: a curve is required");
                return event;
            }
            // The option, where set, wins - `box_t::source`'s rule: a component passes its caller's
            // place through it, and the call's own is what stands where it passed none. It stood the
            // other way round here, where the option was read by nothing: a call's own place is
            // always there in a debug build.
            source = options.source.file ? options.source : source;
            context_t owner = context(builder);
            _label_t named = _label(builder, label, options.id, options.key);
            uint64_t control = id(builder, named.id, named.key);
            float32_t points_scale = scale(builder);
            allocator_t *scratch = allocator_temporary();
            _curve_tokens_t tokens = _curve_tokens(builder, options);
            const theme_t &theme_tokens = theme(builder);

            // The results of this frame's resolve, for an element that does not exist yet: the
            // zoom has to be answered **before** the geometry is built, or the frame a notch
            // arrives on moves the domain to hold a point still at the new zoom and then draws at
            // the old one - the data grid's lesson, and one notch of it is a visible jolt.
            item_t plot_item = interaction(builder, control);
            _curve_state_t *state = (_curve_state_t *)write_state(builder, control, _curve_state_kind(owner));
            if (!state)
            {
                return event;
            }
            if (!state->selection.allocator)
            {
                state->selection.allocator = allocator(owner);
            }
            bool interactive = !options.disabled;
            bool editable = interactive && !options.read_only;

            // A selection an app asked for, from its own kind: one writer per entry. Asked before this declaration
            // in the frame, it is the app's copy and taken now; asked after it, it is taken next frame.
            const _curve_select_request_t *request = (const _curve_select_request_t *)pyco::ui::state(builder, control, _curve_select_kind(owner));
            if (request && request->serial != state->applied_select)
            {
                uint64_t previous[CURVE_MAXIMUM_POINTS];
                uint32_t previous_count = _curve_selection_copy(*state, previous);
                state->applied_select = request->serial;
                list_clear(&state->selection);
                for (uint32_t entry = 0; entry < request->count; entry++)
                {
                    _id_set_listed(&state->selection, (uint64_t)request->indices[entry], true);
                }
                event.selection_changed = _curve_selection_differs(*state, previous, previous_count);
            }
            _curve_selection_trim(state, curve->points.length);

            float32_t domain_minimum_x = 0.0f, domain_maximum_x = 0.0f, domain_minimum_y = 0.0f, domain_maximum_y = 0.0f;
            _curve_domain(*curve, &domain_minimum_x, &domain_maximum_x, &domain_minimum_y, &domain_maximum_y);
            _curve_plot_t plot = _curve_geometry(*curve, *state, options, plot_item.rectangle, plot_item.scale);
            vector2_t pointer_point = {plot_item.pointer.x / plot_item.scale, plot_item.pointer.y / plot_item.scale}; // last frame's pixels, by the scale they were solved at

            // ---- the view: zoom, pan, reset -------------------------------------------------
            if (plot.valid && interactive && (options.interactions & (CURVE_ZOOM | CURVE_WHEEL_ZOOM)) && plot_item.wheel.y != 0.0f)
            {
                // the value under the pointer does not move, which is the whole specification of a
                // wheel zoom and what its case asserts
                float32_t factor = plot_item.wheel.y > 0.0f ? 1.0f + plot_item.wheel.y * CURVE_ZOOM_STEP : 1.0f / (1.0f - plot_item.wheel.y * CURVE_ZOOM_STEP);
                factor = clamp(factor, 0.2f, 5.0f);
                _curve_store_view(state, scale_zoom(plot.x, pointer_point.x, factor), scale_zoom(plot.y, pointer_point.y, factor));
                plot = _curve_geometry(*curve, *state, options, plot_item.rectangle, plot_item.scale);
                event.view_changed = true;
            }
            if (plot.valid && interactive && (options.interactions & CURVE_ZOOM) && plot_item.pinch_scale > 0.0f && plot_item.pinch_scale != 1.0f)
            {
                _curve_store_view(state, scale_zoom(plot.x, pointer_point.x, plot_item.pinch_scale), scale_zoom(plot.y, pointer_point.y, plot_item.pinch_scale));
                plot = _curve_geometry(*curve, *state, options, plot_item.rectangle, plot_item.scale);
                event.view_changed = true;
            }
            // A double click on empty space puts the domain back. Checked before the drag, because
            // a reset undone by the same frame's motion is a reset nobody sees.
            if (interactive && (options.interactions & CURVE_RESET) && plot_item.double_clicked && state->drag != _curve_drag_t::points)
            {
                state->view_set = false;
                plot = _curve_geometry(*curve, *state, options, plot_item.rectangle, plot_item.scale);
                event.view_changed = true;
            }

            // ---- what the children report ---------------------------------------------------
            // Read before anything is declared, for the same reason the plot's own results are:
            // where a point is drawn this frame depends on what its own drag did to it.
            uint32_t point_count = curve->points.length;
            bool press_on_child = false;
            if (plot.valid && interactive)
            {
                for (uint32_t index = 0; index < point_count; index++)
                {
                    item_t mark = interaction(builder, child_id(control, "point", index + 1));
                    if (mark.pressed)
                    {
                        press_on_child = true;
                        bool additive = (modifiers(builder) & application::MODIFIER_SHIFT) != 0;
                        bool already = _curve_selected(*state, index);
                        if (additive && !already)
                        {
                            _id_set_listed(&state->selection, (uint64_t)index, true);
                            event.selection_changed = true;
                        }
                        else if (additive)
                        {
                            // **A selected point pressed with Shift stays selected until a release
                            // with no drag.** Taking it out on the press would mean a Shift-drag
                            // moved the group *without* the point under the pointer, which is the
                            // one member the person is actually holding. Blender's and After
                            // Effects' rule.
                            state->deselect_pending = index + 1;
                        }
                        else if (!already)
                        {
                            _curve_select_only(state, index);
                            event.selection_changed = true;
                        }
                        else if (state->selection.length > 1)
                        {
                            // A plain press inside a multiple selection leaves it alone and drags
                            // the whole of it - the data grid's rule for a press inside a range,
                            // and for the same reason: what the press is about to do acts on all
                            // of it. Narrowing to this point happens at a release with no drag.
                            state->narrow_pending = index + 1;
                        }
                        // Selecting is not editing, so a read-only editor still selects - but it
                        // begins no drag and takes no snapshot, which is what leaves it with
                        // nothing to commit or to cancel.
                        if (editable && _authoring_snapshot_take(&state->snapshot, allocator(owner), curve->points.data, point_count, sizeof(curve_point_t)))
                        {
                            state->drag = _curve_drag_t::points;
                            state->drag_point = index;
                            state->drag_added = false;
                            state->press_value = curve->points.data[index].position;
                        }
                    }
                    // A double click puts both sides back to `automatic`: the way out of a `free`
                    // handle someone has dragged into a shape they no longer want.
                    //
                    // A double click is reported with the release of its second press, and that
                    // press began a drag whose end - in this same frame - is what says `committed`,
                    // having found the value moved. Said here whatever the reset found, a double
                    // click on a point already automatic was an undo step for nothing.
                    if (mark.double_clicked && editable)
                    {
                        curve_point_t *point = &curve->points.data[index];
                        if (point->in_mode != curve_tangent_t::automatic || point->out_mode != curve_tangent_t::automatic || point->broken)
                        {
                            point->in_mode = curve_tangent_t::automatic;
                            point->out_mode = curve_tangent_t::automatic;
                            point->broken = false;
                            event.changed = true;
                            if (state->drag == _curve_drag_t::none)
                            {
                                event.committed = true; // no gesture of its own to say it: the snapshot for one could not be taken
                            }
                        }
                    }
                    if (!_curve_selected(*state, index) || options.no_handles)
                    {
                        continue;
                    }
                    for (uint32_t side = 0; side < 2; side++)
                    {
                        bool in_side = side == 0;
                        if ((in_side ? curve->points.data[index].in_mode : curve->points.data[index].out_mode) != curve_tangent_t::free)
                        {
                            continue;
                        }
                        item_t stalk = interaction(builder, child_id(control, in_side ? "in" : "out", index + 1));
                        if (!stalk.pressed)
                        {
                            continue;
                        }
                        press_on_child = true;
                        if (!editable)
                        {
                            continue; // a read-only editor has no handle to drag, only one to look at
                        }
                        if (!_authoring_snapshot_take(&state->snapshot, allocator(owner), curve->points.data, point_count, sizeof(curve_point_t)))
                        {
                            continue; // no snapshot, no gesture
                        }
                        state->drag = _curve_drag_t::handle;
                        state->drag_point = index;
                        state->drag_in_handle = in_side;
                        state->drag_broke = false;
                        state->press_handle = in_side ? curve->points.data[index].in_handle : curve->points.data[index].out_handle;
                    }
                }
            }

            // ---- a press on the plot itself ---------------------------------------------------
            if (plot.valid && interactive && plot_item.pressed && !press_on_child)
            {
                bool pan_armed = (options.interactions & CURVE_PAN) != 0 &&
                                 (key_held(builder, application::key_t::space) || plot_item.button == POINTER_BUTTON_MIDDLE);
                state->press_minimum_x = plot.minimum_x;
                state->press_maximum_x = plot.maximum_x;
                state->press_minimum_y = plot.minimum_y;
                state->press_maximum_y = plot.maximum_y;
                state->press_value = _curve_unproject(plot, pointer_point);
                if (pan_armed)
                {
                    state->drag = _curve_drag_t::pan;
                }
                else
                {
                    // On the line: the press adds a point there and goes straight on to dragging
                    // it, so one gesture places a point *and* puts it where it belongs. The
                    // snapshot is taken **before** the add, which is what makes Escape take the
                    // new point away again rather than leaving it where it was dropped.
                    float32_t at_pointer = curve_evaluate(*curve, state->press_value.x);
                    float32_t drawn_y = scale_project(plot.y, at_pointer);
                    bool on_line = fabsf(drawn_y - pointer_point.y) <= CURVE_HIT_DISTANCE;
                    if (on_line && editable && !options.lock_x && point_count < CURVE_MAXIMUM_POINTS)
                    {
                        // No snapshot, no gesture: the add is undone from it and the drag measured
                        // from it, so a press that cannot take one adds nothing and starts nothing.
                        if (_authoring_snapshot_take(&state->snapshot, allocator(owner), curve->points.data, point_count, sizeof(curve_point_t)))
                        {
                            uint32_t added = curve_insert(curve, state->press_value.x);
                            _curve_selection_shift(state, added, 1);
                            _curve_select_only(state, added);
                            state->drag = _curve_drag_t::points;
                            state->drag_point = added;
                            state->drag_added = true;
                            state->press_value = curve->points.data[added].position;
                            event.point_added = true;
                            event.point = added;
                            event.changed = true;
                            event.selection_changed = true;
                            point_count = curve->points.length;
                        }
                    }
                    else
                    {
                        state->drag = _curve_drag_t::box;
                        state->box_additive = (modifiers(builder) & application::MODIFIER_SHIFT) != 0;
                        state->box_from = pointer_point;
                        state->box_to = pointer_point;
                    }
                }
            }

            // ---- has the gesture ended? ------------------------------------------------------
            // Asked **before** the drag below is applied, and that order is the whole of it: the
            // frame that reports a release has no travel in it at all - the core clears `active`,
            // `dragging` and `drag_total` before the results are filled - so a drag applied on
            // that frame reads a travel of 0 and puts every point back where the press began.
            // The gesture's whole effect, undone by letting go of it. Anything a gesture acts on
            // at its end has to have been written down while it ran, and here that is the point
            // list itself: by the release it already holds the answer, so the release has only to
            // say `committed` and let go.
            bool released = plot_item.released;
            if (plot.valid && interactive && (state->drag != _curve_drag_t::none || state->deselect_pending || state->narrow_pending))
            {
                for (uint32_t index = 0; index < curve->points.length && !released; index++)
                {
                    released = interaction(builder, child_id(control, "point", index + 1)).released ||
                               interaction(builder, child_id(control, "in", index + 1)).released ||
                               interaction(builder, child_id(control, "out", index + 1)).released;
                }
            }

            // **A drag lives while the item holding it is held.** The core can let go of a gesture
            // with no release at all - the window lost focus, the input queue overflowed - and a
            // drag that went on believing it ran read a travel of 0 every frame after: its points
            // went back to where the press began, and every nudge or pan afterwards was undone on
            // the frame after it, until the next press on the plot. So on a frame where the item
            // holding the drag is neither held nor released, the gesture ended some other way, and
            // it ends here as a release would: the points where the drag left them, `committed`
            // said once if they moved, a band dropped rather than applied, and nothing reads its
            // travel again.
            if (plot.valid && state->drag != _curve_drag_t::none && !released)
            {
                uint64_t holder_id = control;
                if (state->drag == _curve_drag_t::points && !state->drag_added)
                {
                    holder_id = child_id(control, "point", state->drag_point + 1);
                }
                else if (state->drag == _curve_drag_t::handle)
                {
                    holder_id = child_id(control, state->drag_in_handle ? "in" : "out", state->drag_point + 1);
                }
                if (!interaction(builder, holder_id).held)
                {
                    if (editable && (state->drag == _curve_drag_t::points || state->drag == _curve_drag_t::handle) && _curve_differs(state->snapshot, *curve))
                    {
                        event.committed = true;
                    }
                    state->drag = _curve_drag_t::none;
                    state->drag_added = false;
                    state->deselect_pending = 0; // a press that never came up decides nothing
                    state->narrow_pending = 0;
                    _authoring_snapshot_free(&state->snapshot);
                }
            }

            // ---- the drag, while it runs -------------------------------------------------------
            // Absolute travel from the press against the values the press began in, never
            // accumulated deltas: the property grid's divider rule, and what lets the same travel
            // driven twice move the same distance rather than twice as far.
            bool drag_running = (plot_item.held || state->drag != _curve_drag_t::none) && !released;
            if (plot.valid && interactive && drag_running && state->drag != _curve_drag_t::none)
            {
                vector2_t travel = {};
                if (state->drag == _curve_drag_t::points || state->drag == _curve_drag_t::handle)
                {
                    item_t owner_item = state->drag == _curve_drag_t::points
                                            ? interaction(builder, child_id(control, "point", state->drag_point + 1))
                                            : interaction(builder, child_id(control, state->drag_in_handle ? "in" : "out", state->drag_point + 1));
                    travel = {owner_item.drag_total.x / points_scale, owner_item.drag_total.y / points_scale};
                    if (state->drag_added)
                    {
                        // The point was added by this very press, so the gesture belongs to the
                        // plot and not to a mark that did not exist when the button went down.
                        travel = {plot_item.drag_total.x / points_scale, plot_item.drag_total.y / points_scale};
                    }
                }
                else
                {
                    travel = {plot_item.drag_total.x / points_scale, plot_item.drag_total.y / points_scale};
                }
                vector2_t value_delta = {(float32_t)(scale_invert(plot.x, plot.area.x + travel.x) - scale_invert(plot.x, plot.area.x)),
                                         (float32_t)(scale_invert(plot.y, plot.area.y + travel.y) - scale_invert(plot.y, plot.area.y))};
                switch (state->drag)
                {
                case _curve_drag_t::pan:
                {
                    scale_t panned_x = scale_linear(state->press_minimum_x, state->press_maximum_x, plot.area.x, plot.area.x + plot.area.width);
                    scale_t panned_y = scale_linear(state->press_minimum_y, state->press_maximum_y, plot.area.y + plot.area.height, plot.area.y);
                    _curve_store_view(state, scale_pan(panned_x, travel.x), scale_pan(panned_y, travel.y));
                    plot = _curve_geometry(*curve, *state, options, plot_item.rectangle, plot_item.scale);
                    event.view_changed = true;
                    break;
                }
                case _curve_drag_t::box:
                {
                    state->box_to = pointer_point;
                    break;
                }
                case _curve_drag_t::points:
                {
                    if (!editable)
                    {
                        break;
                    }
                    // The **pressed** point is what the snap lands on and what the delta is
                    // measured from; the rest of the selection follows it rigidly. Snapping each
                    // point to its own grid would pull a group apart the moment two of them were
                    // not a whole step from each other.
                    const curve_point_t *before = (const curve_point_t *)state->snapshot.bytes;
                    uint32_t before_count = before ? state->snapshot.length : 0;
                    // What every moved point is measured from: the points as they stood when the
                    // gesture began. A drag that began by adding a point began **after** the add,
                    // while the snapshot is taken before it - so that Escape takes the point away
                    // again - so the add is put back into the origins here, at the place it left
                    // the point. Never the points as they are now: the travel is absolute from the
                    // press, and a travel measured from wherever the last frame left a point is
                    // applied on top of itself every frame, which is a point that runs away from
                    // the pointer while the button is held - moving or not.
                    const curve_point_t *origins = before;
                    uint32_t origin_count = before_count;
                    if (state->drag_added)
                    {
                        // The snapshot has to be the curve **one add ago**, or there is nothing to
                        // rebuild the origins from - and indexing it as though it were is reading
                        // past it. A press that could not take one began no drag, so this is the
                        // guard that says the rule rather than a path that runs.
                        origin_count = before_count + 1;
                        if (origin_count != curve->points.length || (before_count && !before))
                        {
                            break;
                        }
                        curve_point_t *rebuilt = allocate_array<curve_point_t>(allocator_temporary(), origin_count);
                        if (!rebuilt)
                        {
                            break;
                        }
                        uint32_t added = state->drag_point;
                        for (uint32_t index = 0; index < origin_count; index++)
                        {
                            if (index == added)
                            {
                                rebuilt[index] = {};
                                rebuilt[index].position = state->press_value;
                            }
                            else
                            {
                                rebuilt[index] = before[index < added ? index : index - 1];
                            }
                        }
                        origins = rebuilt;
                    }
                    vector2_t origin = state->drag_point < origin_count ? origins[state->drag_point].position : curve->points.data[state->drag_point].position;
                    vector2_t target = {origin.x + value_delta.x, origin.y + value_delta.y};
                    if (!_curve_snap_held(builder))
                    {
                        target = {_curve_snap_value(target.x, options.snap.x), _curve_snap_value(target.y, options.snap.y)};
                    }
                    vector2_t delta = {target.x - origin.x, target.y - origin.y};
                    if (_curve_move_selection(curve, *state, options, delta, origins, origin_count,
                                              domain_minimum_x, domain_maximum_x, domain_minimum_y, domain_maximum_y))
                    {
                        event.changed = true;
                    }
                    break;
                }
                case _curve_drag_t::handle:
                {
                    if (!editable || state->drag_point >= curve->points.length)
                    {
                        break;
                    }
                    curve_point_t *point = &curve->points.data[state->drag_point];
                    // Alt breaks the point while the drag runs, and it **stays** broken - what was
                    // asked for was two independent tangents, not two for the length of a gesture.
                    if ((modifiers(builder) & application::MODIFIER_ALT) && !point->broken)
                    {
                        point->broken = true;
                        state->drag_broke = true;
                        event.changed = true;
                    }
                    float32_t span_in = 0.0f, span_out = 0.0f;
                    _curve_spans(*curve, state->drag_point, &span_in, &span_out);
                    vector2_t wanted = {state->press_handle.x + value_delta.x, state->press_handle.y + value_delta.y};
                    wanted.x = state->drag_in_handle ? clamp(wanted.x, -span_in, 0.0f) : clamp(wanted.x, 0.0f, span_out);
                    vector2_t *side = state->drag_in_handle ? &point->in_handle : &point->out_handle;
                    vector2_t *other = state->drag_in_handle ? &point->out_handle : &point->in_handle;
                    curve_tangent_t other_mode = state->drag_in_handle ? point->out_mode : point->in_mode;
                    if (wanted != *side)
                    {
                        *side = wanted;
                        event.changed = true;
                    }
                    // Not broken: the other side turns to stay collinear and **keeps its own
                    // length**, which is what every animation editor does - a handle's length is
                    // how sharply that side leaves the point and is nobody else's business.
                    if (!point->broken && other_mode == curve_tangent_t::free)
                    {
                        float32_t length = sqrtf(other->x * other->x + other->y * other->y);
                        float32_t reach = sqrtf(wanted.x * wanted.x + wanted.y * wanted.y);
                        if (length > 1.0e-6f && reach > 1.0e-6f)
                        {
                            vector2_t turned = {-wanted.x / reach * length, -wanted.y / reach * length};
                            turned.x = state->drag_in_handle ? clamp(turned.x, 0.0f, span_out) : clamp(turned.x, -span_in, 0.0f);
                            *other = turned;
                        }
                    }
                    break;
                }
                case _curve_drag_t::none:
                {
                    break;
                }
                }
            }

            // ---- what the release does --------------------------------------------------------
            // A press that never became a drag is an ordinary press after all, and the selection
            // change it held back happens now. **A drag never reports a `clicked`**, which is
            // exactly the question being asked - and it is asked of the mark that was pressed,
            // since that is the one the pending is about.
            if (released && (state->deselect_pending || state->narrow_pending))
            {
                uint32_t pending = (state->deselect_pending ? state->deselect_pending : state->narrow_pending) - 1;
                if (pending < curve->points.length && interaction(builder, child_id(control, "point", pending + 1)).clicked)
                {
                    uint64_t previous[CURVE_MAXIMUM_POINTS];
                    uint32_t previous_count = _curve_selection_copy(*state, previous);
                    if (state->deselect_pending)
                    {
                        _id_set_listed(&state->selection, (uint64_t)pending, false);
                    }
                    else
                    {
                        _curve_select_only(state, pending);
                    }
                    if (_curve_selection_differs(*state, previous, previous_count))
                    {
                        event.selection_changed = true;
                    }
                }
                state->deselect_pending = 0;
                state->narrow_pending = 0;
            }
            if (released && state->drag != _curve_drag_t::none)
            {
                if (state->drag == _curve_drag_t::box)
                {
                    // the points the band covers, taken at the release - a box that selected as it
                    // was dragged would flicker the selection through everything it passed over
                    vector2_t low = {state->box_from.x < state->box_to.x ? state->box_from.x : state->box_to.x,
                                     state->box_from.y < state->box_to.y ? state->box_from.y : state->box_to.y};
                    vector2_t high = {state->box_from.x > state->box_to.x ? state->box_from.x : state->box_to.x,
                                      state->box_from.y > state->box_to.y ? state->box_from.y : state->box_to.y};
                    bool moved = (high.x - low.x) > 1.0f || (high.y - low.y) > 1.0f;
                    uint64_t previous[CURVE_MAXIMUM_POINTS];
                    uint32_t previous_count = _curve_selection_copy(*state, previous);
                    if (!state->box_additive)
                    {
                        list_clear(&state->selection);
                    }
                    if (moved)
                    {
                        for (uint32_t index = 0; index < curve->points.length; index++)
                        {
                            vector2_t at = _curve_project(plot, curve->points.data[index].position);
                            if (at.x >= low.x && at.x <= high.x && at.y >= low.y && at.y <= high.y)
                            {
                                _id_set_listed(&state->selection, (uint64_t)index, true);
                            }
                        }
                    }
                    if (_curve_selection_differs(*state, previous, previous_count))
                    {
                        event.selection_changed = true;
                    }
                }
                else if (editable && (state->drag == _curve_drag_t::points || state->drag == _curve_drag_t::handle) && _curve_differs(state->snapshot, *curve))
                {
                    event.committed = true; // asked of the snapshot before it is given back
                }
                state->drag = _curve_drag_t::none;
                state->drag_added = false;
                _authoring_snapshot_free(&state->snapshot);
            }

            // ---- the keyboard -------------------------------------------------------------------
            for (uint32_t key_index = 0; key_index < plot_item.key_count; key_index++)
            {
                const key_event_t &chord = plot_item.keys[key_index];
                bool shift = (chord.modifiers & application::MODIFIER_SHIFT) != 0;
                switch (chord.key)
                {
                case application::key_t::escape:
                {
                    if (state->drag != _curve_drag_t::none && state->snapshot.taken)
                    {
                        // the whole point list back as it was at the press, which is what takes a
                        // point the same press added away with it - to no points at all, when the
                        // press added the first. `cancelled` is said for a restore that happened, and
                        // `changed` for one that moved something: a cancel is a change like any other,
                        // and no more of one than it is.
                        bool moved = _curve_differs(state->snapshot, *curve);
                        // Refused, the points stand as they are: the restore is asked only into room had.
                        if (list_reserve(&curve->points, state->snapshot.length) &&
                            _authoring_snapshot_restore(state->snapshot, curve->points.data, &curve->points.length, curve->points.capacity))
                        {
                            event.changed = event.changed || moved;
                            event.cancelled = true;
                        }
                        _curve_selection_trim(state, curve->points.length);
                    }
                    else if (state->selection.length)
                    {
                        list_clear(&state->selection);
                        event.selection_changed = true;
                    }
                    state->drag = _curve_drag_t::none;
                    state->drag_added = false;
                    _authoring_snapshot_free(&state->snapshot);
                    break;
                }
                case application::key_t::home:
                {
                    if (options.interactions & CURVE_RESET)
                    {
                        state->view_set = false;
                        plot = _curve_geometry(*curve, *state, options, plot_item.rectangle, plot_item.scale);
                        event.view_changed = true;
                    }
                    break;
                }
                case application::key_t::a:
                {
                    uint64_t previous[CURVE_MAXIMUM_POINTS];
                    uint32_t previous_count = _curve_selection_copy(*state, previous);
                    list_clear(&state->selection);
                    for (uint32_t index = 0; index < curve->points.length; index++)
                    {
                        _id_set_listed(&state->selection, (uint64_t)index, true);
                    }
                    if (_curve_selection_differs(*state, previous, previous_count))
                    {
                        event.selection_changed = true;
                    }
                    break;
                }
                case application::key_t::delete_key:
                case application::key_t::backspace:
                {
                    uint32_t lowest = 0;
                    if (_curve_remove_selected(curve, state, options, &lowest))
                    {
                        event.point_removed = true;
                        event.point = lowest;
                        event.changed = true;
                        event.committed = true;
                        event.selection_changed = true;
                    }
                    break;
                }
                case application::key_t::left:
                case application::key_t::right:
                case application::key_t::up:
                case application::key_t::down:
                {
                    if (!editable || !state->selection.length)
                    {
                        break;
                    }
                    float32_t step_x = options.snap.x > 0.0f ? options.snap.x : (domain_maximum_x - domain_minimum_x) * CURVE_NUDGE;
                    float32_t step_y = options.snap.y > 0.0f ? options.snap.y : (domain_maximum_y - domain_minimum_y) * CURVE_NUDGE;
                    float32_t multiplier = shift ? 10.0f : 1.0f;
                    vector2_t by = {};
                    if (chord.key == application::key_t::left)
                    {
                        by.x = -step_x * multiplier;
                    }
                    else if (chord.key == application::key_t::right)
                    {
                        by.x = step_x * multiplier;
                    }
                    else if (chord.key == application::key_t::up)
                    {
                        by.y = step_y * multiplier;
                    }
                    else
                    {
                        by.y = -step_y * multiplier;
                    }
                    // The same rigid rule as a drag, which is what retires the walk-from-the-far-end
                    // this used to need: a group that moves as one cannot pile up against a member
                    // that has not moved yet, so there is no order for the walk to get wrong.
                    bool moved = _curve_move_selection(curve, *state, options, by, nullptr, 0,
                                                       domain_minimum_x, domain_maximum_x, domain_minimum_y, domain_maximum_y);
                    if (moved)
                    {
                        event.changed = true;
                        event.committed = true; // a key is a whole edit, unlike a drag's step
                    }
                    break;
                }
                default:
                {
                    break;
                }
                }
            }
            event.activated = plot_item.focus_gained;
            event.deactivated = plot_item.focus_lost;

            // ---- the declaration ------------------------------------------------------------
            chord_t chords[CURVE_CHORDS + CURVE_EXTRA_CHORDS];
            uint32_t chord_count = _curve_chords(chords, options);
            chord_count += _curve_extra_chords(chords + chord_count, *state, options);

            style_t plot_style = options.style;
            if (plot_style.fill.kind == paint_kind_t::unset)
            {
                plot_style.fill = solid(tokens.plot_background);
            }
            if (plot_style.border.kind == paint_kind_t::unset)
            {
                plot_style.border = solid(theme_tokens.border);
                plot_style.border_width = pixels(1);
                plot_style.corner_radius = corners(theme_tokens.corner_radius);
            }
            box_t frame = {};
            frame.id = named.id;
            frame.key = named.key;
            frame.width = options.width > 0.0f ? fixed(options.width) : grow();
            frame.height = options.height > 0.0f ? fixed(options.height) : grow();
            frame.overflow = overflow_t::clip; // the element clips its own buffer too: a curve that leaves the view stops at the edge
            frame.style = plot_style;
            frame.disabled = options.disabled;
            frame.source = source;

            item_options_t gesture = {};
            gesture.focusable = !options.disabled;
            gesture.tab_stop = _control_tab_stop(builder, options.disabled);
            gesture.no_activation_keys = true; // Space is the pan's, not an activation
            gesture.role = role_t::none;
            gesture.label = named.name;
            // The crosshair through the option and never through set_cursor: an option is the
            // fallback the core uses when nothing inner asked, and a container that *called*
            // set_cursor would stomp the hand every point and handle under it asks for.
            gesture.cursor = application::cursor_t::crosshair;
            if (interactive)
            {
                gesture.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT | POINTER_BUTTON_MIDDLE;
                gesture.drag = true;
                // the middle pans, on purpose; the right is the menu's and drags nothing
                gesture.drag_buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_MIDDLE;
                gesture.wheel = (options.interactions & (CURVE_ZOOM | CURVE_WHEEL_ZOOM)) != 0;
                // gated always, or a page of editors inside a scroll container could never be
                // scrolled past one - and a mouse's notch let through where the editor owns its
                // space, never a trackpad's pan: see CURVE_WHEEL_ZOOM
                gesture.wheel_modifiers = application::MODIFIER_CONTROL | application::MODIFIER_SUPER;
                gesture.wheel_notched = (options.interactions & CURVE_WHEEL_ZOOM) != 0;
                gesture.pinch = (options.interactions & CURVE_ZOOM) != 0;
                gesture.focus_keys = chords; // every frame: the frame the keyboard arrives in is routed by this one's
                gesture.focus_key_count = chord_count;
            }
            item_t declared = begin_item(builder, frame, gesture, source);
            _curve_plot_t drawn = _curve_geometry(*curve, *state, options, declared.rectangle, declared.scale);
            if (!drawn.valid)
            {
                drawn = plot; // the first frame: nothing has been solved yet and nothing is drawn
            }

            // The points and the handles, as absolute child items at this frame's projected
            // positions. They draw nothing - every mark goes into the plot's own buffer, in one
            // order - so a mark and the thing a pointer can hit are the same rectangle by
            // construction rather than by agreement.
            if (drawn.valid && interactive)
            {
                for (uint32_t index = 0; index < curve->points.length; index++)
                {
                    vector2_t at = _curve_project(drawn, curve->points.data[index].position);
                    rectangle_t mark = _authoring_handle_box(at, CURVE_HANDLE_SIZE);
                    item_options_t handle_gesture = {};
                    handle_gesture.buttons = POINTER_BUTTON_LEFT;
                    handle_gesture.drag = true;
                    handle_gesture.no_blur = true; // a press on a point is not a press away from the editor
                    handle_gesture.no_focus_ring = true;
                    handle_gesture.cursor = application::cursor_t::pointer;
                    item(builder, {.id = "point", .key = index + 1, .width = fixed(mark.width), .height = fixed(mark.height), .position = position_t::absolute, .offset = {mark.x, mark.y}}, handle_gesture, source);
                    if (!_curve_selected(*state, index) || options.no_handles)
                    {
                        continue;
                    }
                    for (uint32_t side = 0; side < 2; side++)
                    {
                        bool in_side = side == 0;
                        if ((in_side ? curve->points.data[index].in_mode : curve->points.data[index].out_mode) != curve_tangent_t::free)
                        {
                            continue; // a derived side has nothing to drag, so there is no target where its handle would be
                        }
                        vector2_t handle = in_side ? curve->points.data[index].in_handle : curve->points.data[index].out_handle;
                        vector2_t tip = _curve_project(drawn, curve->points.data[index].position + handle);
                        rectangle_t knob = _authoring_handle_box(tip, CURVE_TANGENT_SIZE);
                        item(builder, {.id = in_side ? "in" : "out", .key = index + 1, .width = fixed(knob.width), .height = fixed(knob.height), .position = position_t::absolute, .offset = {knob.x, knob.y}}, handle_gesture, source);
                    }
                }
            }
            // A press on a mark is a press on the editor: the marks are `no_blur` so they take no
            // focus themselves, which leaves nothing to give the keyboard to the plot but this.
            // `pointer`, and not the default, because a press never shows the focus ring. At the press
            // and not at the end of the gesture, as a part that only hands the keyboard on does:
            // a drag of a point needs it while it is held, Escape putting the curve back mid-drag.
            if (press_on_child && !plot_item.focused)
            {
                focus(builder, control, focus_reason_t::pointer);
            }

            // ---- the drawing ------------------------------------------------------------------
            // Into the plot's own buffer, in the element's own space - which is why nothing here
            // reads the solved rectangle's origin: a component that drew at the coordinates
            // element_result gave it would put its content at twice its own offset.
            if (drawn.valid)
            {
                render_buffer_t buffer = element_render(builder, declared.element);
                float32_t dim = options.disabled ? _disabled_alpha() : 1.0f;
                // The histogram first, **behind the grid**: it is a reference for where the pixels
                // are and never the subject, and a grid drawn under it would be read as part of
                // the shape. Through `_histogram_ribbon`, the one function the histogram view
                // draws with - Photoshop's Curves is this editor with `square`, `lock_ends` and
                // one of these, and no code of its own.
                if (options.backdrop && options.backdrop->counts)
                {
                    uint32_t backdrop_channels = options.backdrop_channel ? options.backdrop_channel : HISTOGRAM_LUMINANCE;
                    _histogram_draw(builder, buffer, *options.backdrop, drawn.area, backdrop_channels, options.backdrop_logarithmic,
                                    nullptr, HISTOGRAM_BACKDROP_OPACITY * dim);
                }
                if (!options.no_grid)
                {
                    _curve_draw_grid(builder, buffer, drawn, tokens, scratch);
                }
                for (uint32_t other = 0; other < options.other_count; other++)
                {
                    const curve_t *behind = options.others ? options.others[other] : nullptr;
                    if (!behind)
                    {
                        continue;
                    }
                    color_t color = options.other_colors && options.other_colors[other].a > 0.0f ? options.other_colors[other] : tokens.muted;
                    _curve_draw_line(buffer, *behind, drawn, points_scale, _fade(color, 0.55f * dim), CURVE_LINE_WIDTH, scratch);
                }
                _curve_draw_line(buffer, *curve, drawn, points_scale, _fade(tokens.line, dim), CURVE_LINE_WIDTH, scratch);

                // the stalks and their knobs, then the point marks over them: a handle drawn on
                // top of the point it belongs to reads as a second point
                if (!options.no_handles)
                {
                    for (uint32_t index = 0; index < curve->points.length; index++)
                    {
                        if (!_curve_selected(*state, index))
                        {
                            continue;
                        }
                        for (uint32_t side = 0; side < 2; side++)
                        {
                            bool in_side = side == 0;
                            if ((in_side ? curve->points.data[index].in_mode : curve->points.data[index].out_mode) != curve_tangent_t::free)
                            {
                                continue;
                            }
                            vector2_t handle = in_side ? curve->points.data[index].in_handle : curve->points.data[index].out_handle;
                            vector2_t from = _curve_project(drawn, curve->points.data[index].position);
                            vector2_t to = _curve_project(drawn, curve->points.data[index].position + handle);
                            vector2_t stalk[2] = {from, to};
                            add_stroke(buffer, stalk, 2, {.width = pixels(1), .paint = solid(_fade(tokens.muted, dim))});
                            add_rect(buffer, _authoring_handle_box(to, CURVE_TANGENT_SIZE),
                                     {.fill = solid(_fade(tokens.muted, dim)), .corner_radius = corners(CURVE_TANGENT_SIZE * 0.5f)});
                        }
                    }
                }
                for (uint32_t index = 0; index < curve->points.length; index++)
                {
                    bool selected = _curve_selected(*state, index);
                    vector2_t at = _curve_project(drawn, curve->points.data[index].position);
                    rectangle_t mark = _authoring_handle_box(at, CURVE_HANDLE_SIZE);
                    // Filled versus hollow, and **the two swap fill and outline** rather than
                    // differing only in color. That is structural on purpose: the curve's color
                    // is the caller's and may be anything, and on two of the six presets
                    // `selection` *is* `accent` exactly (measured in test_ui_curve_theme), so a
                    // selected point drawn in the selection's color with no ring is the same
                    // color as the line it sits on and reads as a thickening of it rather than
                    // as a point. The ground-colored ring is what cuts it out of the line, and it
                    // cannot fail on a preset or a palette nobody has tried.
                    style_t style = {};
                    style.fill = solid(_fade(selected ? tokens.selected : tokens.plot_background, dim));
                    style.border = solid(_fade(selected ? tokens.plot_background : tokens.line, dim));
                    style.border_width = pixels(1);
                    add_rect(buffer, mark, style);
                }
                if (state->drag == _curve_drag_t::box)
                {
                    rectangle_t band = {state->box_from.x < state->box_to.x ? state->box_from.x : state->box_to.x,
                                        state->box_from.y < state->box_to.y ? state->box_from.y : state->box_to.y,
                                        fabsf(state->box_to.x - state->box_from.x), fabsf(state->box_to.y - state->box_from.y)};
                    add_rect(buffer, band, {.fill = solid(tokens.box), .border = solid(tokens.selected), .border_width = pixels(1)});
                }
                // The pointer's own x and y, boxed against the plot's edges. Opt in, because a
                // read-out says where the *cursor* is, which is a different question from what the
                // curve says there.
                if (options.readout && (plot_item.hovered || plot_item.held) && !options.disabled)
                {
                    vector2_t value = _curve_unproject(drawn, pointer_point);
                    uint32_t decimals = options.decimals;
                    if (!decimals)
                    {
                        scale_t ladder = scale_nice(drawn.x, 5);
                        decimals = scale_label_decimals((ladder.domain_maximum - ladder.domain_minimum) / 5.0);
                    }
                    char x_text[32];
                    char y_text[32];
                    scale_format_value(x_text, sizeof(x_text), value.x, decimals, false);
                    scale_format_value(y_text, sizeof(y_text), value.y, decimals, false);
                    const char *joined = format(builder, "%s, %s", x_text, y_text);
                    pyco::text::paragraph_t paragraph = pyco::text::layout(tokens.text, tokens.style, string(joined), {}, scratch);
                    if (paragraph.lines) // not laid out, and said: no readout this frame, never an empty box
                    {
                        float32_t width = paragraph.size.x / points_scale;
                        float32_t height = paragraph.size.y / points_scale;
                        rectangle_t box = {drawn.area.x + 4.0f, drawn.area.y + 4.0f, width + 8.0f, height + 4.0f};
                        add_rect(buffer, box, {.fill = solid(_fade(tokens.plot_background, 0.85f)), .border = solid(tokens.grid), .border_width = pixels(1), .corner_radius = corners(theme_tokens.corner_radius * 0.6f)});
                        add_text(buffer, paragraph, {box.x + 4.0f, box.y + 2.0f}, solid(tokens.muted));
                    }
                }
            }
            end_box(builder);

            if (event.changed && !editable)
            {
                event.changed = false; // a read-only or disabled editor reports no edit it did not make
            }
            return event;
        }

        // ---- the doors an app drives the editor through -----------------------------------------
        // A reader never creates the entry: the store hands each writer a copy applied at `end`, so
        // a getter that created one would be a second writer and whichever ran first would be
        // thrown away. An editor that has not been declared yet answers with nothing, which is the
        // honest answer about a control nobody has drawn.

        uint32_t curve_editor_selection(builder_t builder, const char *label, uint32_t *out, uint32_t capacity, uint64_t key)
        {
            uint64_t control = id(builder, label, key);
            const _curve_state_t *state = (const _curve_state_t *)pyco::ui::state(builder, control, _curve_state_kind(context(builder)));
            if (!state || !out)
            {
                return 0;
            }
            uint32_t written = 0;
            for (uint32_t entry = 0; entry < state->selection.length && written < capacity; entry++)
            {
                out[written++] = (uint32_t)state->selection.data[entry];
            }
            return written;
        }

        void curve_editor_select(builder_t builder, const char *label, const uint32_t *indices, uint32_t count, uint64_t key)
        {
            uint64_t control = id(builder, label, key);
            _curve_select_request_t *request = (_curve_select_request_t *)write_state(builder, control, _curve_select_kind(context(builder)));
            if (!request)
            {
                return;
            }
            // A **serial** and not a flag: the editor reads this kind and never writes it, so
            // there is exactly one writer however the two calls are ordered in a frame. A flag
            // would need the editor to clear it, which is the second writer this exists to avoid.
            request->serial++;
            request->count = count < CURVE_MAXIMUM_POINTS ? count : CURVE_MAXIMUM_POINTS;
            for (uint32_t entry = 0; entry < request->count; entry++)
            {
                request->indices[entry] = indices ? indices[entry] : 0;
            }
        }

        void curve_editor_set_tangent(builder_t builder, const char *label, curve_t *curve, curve_tangent_t in_mode, curve_tangent_t out_mode, uint64_t key)
        {
            if (!curve)
            {
                return;
            }
            uint64_t control = id(builder, label, key);
            const _curve_state_t *state = (const _curve_state_t *)pyco::ui::state(builder, control, _curve_state_kind(context(builder)));
            if (!state)
            {
                return;
            }
            // The curve is the caller's and is written straight through: this needs the editor's
            // state only to ask what is selected, so it is a reader of that entry and no writer
            // has to be arbitrated with.
            for (uint32_t entry = 0; entry < state->selection.length; entry++)
            {
                uint32_t index = (uint32_t)state->selection.data[entry];
                if (index >= curve->points.length)
                {
                    continue;
                }
                curve_point_t *point = &curve->points.data[index];
                // A side turned into `free` keeps the shape it had, which is what makes "make this
                // one free and drag it" the ordinary gesture rather than a jump to a flat tangent.
                if (in_mode == curve_tangent_t::free && point->in_mode != curve_tangent_t::free)
                {
                    curve_handles(*curve, index, &point->in_handle, nullptr);
                }
                if (out_mode == curve_tangent_t::free && point->out_mode != curve_tangent_t::free)
                {
                    curve_handles(*curve, index, nullptr, &point->out_handle);
                }
                point->in_mode = in_mode;
                point->out_mode = out_mode;
            }
        }

        // ---- the field ---------------------------------------------------------------------------
        // The compact form, and it follows color_field exactly: the leading slot is the door and
        // there is no chevron. A second mark into the same layer only takes width from the value,
        // and what a person aims at is the picture of what is being chosen - which here is a
        // thumbnail of the curve itself.

        struct _curve_thumbnail_t
        {
            const curve_t *curve;
            color_t line, ground;
        };

        static void _curve_thumbnail(render_buffer_t buffer, float32_t size, float32_t alpha, void *user_data)
        {
            const _curve_thumbnail_t *thumbnail = (const _curve_thumbnail_t *)user_data;
            if (!thumbnail || !thumbnail->curve)
            {
                return;
            }
            float32_t minimum_x = 0.0f, maximum_x = 0.0f, minimum_y = 0.0f, maximum_y = 0.0f;
            _curve_domain(*thumbnail->curve, &minimum_x, &maximum_x, &minimum_y, &maximum_y);
            float32_t values[CURVE_THUMBNAIL_SAMPLES];
            vector2_t line[CURVE_THUMBNAIL_SAMPLES];
            curve_bake(*thumbnail->curve, values, CURVE_THUMBNAIL_SAMPLES, minimum_x, maximum_x);
            // The curve's *own* y domain, so a thumbnail of a back ease shows its overshoot
            // leaving the box rather than a flat line pinned at the top.
            scale_t vertical = scale_linear(minimum_y, maximum_y, size, 0.0f);
            for (uint32_t index = 0; index < CURVE_THUMBNAIL_SAMPLES; index++)
            {
                float32_t x = size * (float32_t)index / (float32_t)(CURVE_THUMBNAIL_SAMPLES - 1);
                line[index] = {x, clamp(scale_project(vertical, values[index]), 0.0f, size)};
            }
            add_rect(buffer, {0.0f, 0.0f, size, size}, {.fill = solid(_fade(thumbnail->ground, alpha)), .corner_radius = corners(size * 0.15f)});
            add_stroke(buffer, line, CURVE_THUMBNAIL_SAMPLES, {.width = pixels(1), .cap = shapes::cap_t::butt, .join = shapes::join_t::round, .paint = solid(_fade(thumbnail->line, alpha))});
        }

        field_event_t curve_field(builder_t builder, const char *label, curve_t *curve, const curve_field_options_t &options, source_t source)
        {
            field_event_t event = {};
            if (!curve)
            {
                set_error("ui::curve_field: a curve is required");
                return event;
            }
            // The option, where set, wins - `box_t::source`'s rule: a component passes its caller's
            // place through it, and the call's own is what stands where it passed none. It stood the
            // other way round here, where the option was read by nothing: a call's own place is
            // always there in a debug build.
            source = options.source.file ? options.source : source;
            const theme_t &tokens = theme(builder);
            _curve_thumbnail_t thumbnail = {};
            thumbnail.curve = curve;
            thumbnail.line = options.editor.color.a > 0.0f ? options.editor.color : tokens.accent;
            thumbnail.ground = tokens.chart.plot_background.a > 0.0f ? tokens.chart.plot_background : tokens.background;

            _field_decorations_t decorations = {};
            decorations.leading_draw = _curve_thumbnail;
            decorations.leading_user_data = &thumbnail;
            decorations.leading_opens = !options.no_popup;
            decorations.leading_label = "curve";
            decorations.invalid = options.invalid;
            decorations.read_only = options.read_only;
            decorations.disabled = options.disabled;
            decorations.gesture = _field_gesture_t::acts;

            _label_t named = _label(builder, label, options.id, options.key);
            uint64_t control = id(builder, named.id, named.key);
            uint64_t layer = child_id(control, "editor");
            bool open_now = is_open(builder, layer);

            _field_t field = _field_begin(builder, named, options.width, 0.0f, decorations, source);
            float32_t minimum_x = 0.0f, maximum_x = 0.0f, minimum_y = 0.0f, maximum_y = 0.0f;
            _curve_domain(*curve, &minimum_x, &maximum_x, &minimum_y, &maximum_y);
            char low[24];
            char high[24];
            scale_format_value(low, sizeof(low), minimum_x, 2, false);
            scale_format_value(high, sizeof(high), maximum_x, 2, false);
            // format(), not snprintf: the frame's own arena, and the two numbers went through
            // scale_format_value, which never reads the process locale
            const char *domain_text = format(builder, "%u point%s  %s - %s", curve->points.length, curve->points.length == 1 ? "" : "s", low, high);
            text(builder, domain_text, {.style = {.text = solid(options.disabled ? tokens.text_disabled : tokens.text_muted)}, .id = "value", .source = source}, source);
            _field_result_t trailing = _field_end(builder, field, decorations, source);
            PYCO_UNUSED(trailing);

            if (options.no_popup)
            {
                _authoring_layer_report(builder, control, layer, false, false, &event);
                return event;
            }
            // Read-only opens it too, read-only with it: looking at the shape of a curve one may
            // not edit is exactly what a field one may not edit is still for.
            bool opened = field.leading_disclosed && !open_now;
            bool closed = field.leading_disclosed && open_now;
            if (opened)
            {
                open(builder, layer, {.kind = layer_kind_t::popup, .anchor_id = control, .placement = {.gap = POPUP_GAP}});
            }
            else if (closed)
            {
                close(builder, layer);
            }
            if (begin_floating(builder, layer, _popup_box(builder, popup_kind_t::panel, 0.0f), {}, source))
            {
                // The editor in the layer is the same control, given the popup's own size. It is
                // focusable and it holds the keyboard while it is being used, which is exactly why
                // this layer has no close-on-blur rule of its own: a press *in* a popup never
                // blurs by itself, and Escape reaching the core is what closes it - after the
                // editor has had its chance at it, which it takes only while it has a drag to
                // cancel or a selection to clear.
                curve_editor_options_t editor = options.editor;
                editor.width = options.popup_width > 0.0f ? options.popup_width : CURVE_POPUP_WIDTH;
                editor.height = options.popup_height > 0.0f ? options.popup_height : CURVE_POPUP_HEIGHT;
                editor.read_only = editor.read_only || options.read_only;
                editor.disabled = editor.disabled || options.disabled;
                curve_event_t edited = curve_editor(builder, "##editor", curve, editor, source);
                event.changed = edited.changed;
                event.committed = edited.committed;
                event.cancelled = edited.cancelled;
                end_floating(builder);
            }
            _authoring_layer_report(builder, control, layer, opened, closed, &event);
            return event;
        }

        // ---- the easing doors ------------------------------------------------------------------
        // Every standard ease that IS a cubic comes out **exact**, because they all are cubics in
        // disguise: `in_quad` is x^2, which a unit-square bezier with control points (1/3, 0) and
        // (2/3, 1/3) reproduces term for term, and the same arithmetic gives the cubics and the
        // backs. The three `in_out_*` kinds are two cubics and not one - a polynomial that agrees
        // with 2x^2 on half an interval *is* 2x^2, and the other half is a different quadratic - so
        // they come out as two segments meeting at (0.5, 0.5), which is exact and is what the curve
        // type is for. `fitted` is false for all of them.
        //
        // The control points are derived rather than taken from a table of CSS approximations:
        // easing_evaluate is the definition here, and a curve that drew a *near* version of the
        // motion the library actually plays would be the library disagreeing with itself in a
        // picture.

        struct _easing_cubic_t
        {
            bool known;                  // this kind is one or two exact cubics
            bool split;                  // two segments meeting at the middle of the unit square
            vector2_t first, second;     // the first (or only) segment's control points, unit square
            vector2_t first_2, second_2; // the second segment's
        };

        static _easing_cubic_t _easing_cubic(easing_kind_t kind, vector2_t bezier_first, vector2_t bezier_second)
        {
            constexpr float32_t THIRD = 1.0f / 3.0f;
            constexpr float32_t TWO_THIRDS = 2.0f / 3.0f;
            constexpr float32_t OVERSHOOT = 1.70158f;
            constexpr float32_t OVERSHOOT_IN_OUT = 1.70158f * 1.525f;
            // The halves the three in_out kinds are made of, written once.
            const vector2_t IN_QUAD_FIRST = {THIRD, 0.0f}, IN_QUAD_SECOND = {TWO_THIRDS, THIRD};
            const vector2_t OUT_QUAD_FIRST = {THIRD, TWO_THIRDS}, OUT_QUAD_SECOND = {TWO_THIRDS, 1.0f};
            const vector2_t IN_CUBIC_FIRST = {THIRD, 0.0f}, IN_CUBIC_SECOND = {TWO_THIRDS, 0.0f};
            const vector2_t OUT_CUBIC_FIRST = {THIRD, 1.0f}, OUT_CUBIC_SECOND = {TWO_THIRDS, 1.0f};
            _easing_cubic_t out = {};
            out.known = true;
            switch (kind)
            {
            case easing_kind_t::automatic: // easing_evaluate resolves it to linear before it reads it
            case easing_kind_t::linear:
            {
                out.first = {THIRD, THIRD};
                out.second = {TWO_THIRDS, TWO_THIRDS};
                break;
            }
            case easing_kind_t::in_quad:
            {
                out.first = IN_QUAD_FIRST;
                out.second = IN_QUAD_SECOND;
                break;
            }
            case easing_kind_t::out_quad:
            {
                out.first = OUT_QUAD_FIRST;
                out.second = OUT_QUAD_SECOND;
                break;
            }
            case easing_kind_t::in_out_quad:
            {
                out.split = true;
                out.first = IN_QUAD_FIRST;
                out.second = IN_QUAD_SECOND;
                out.first_2 = OUT_QUAD_FIRST;
                out.second_2 = OUT_QUAD_SECOND;
                break;
            }
            case easing_kind_t::in_cubic:
            {
                out.first = IN_CUBIC_FIRST;
                out.second = IN_CUBIC_SECOND;
                break;
            }
            case easing_kind_t::out_cubic:
            {
                out.first = OUT_CUBIC_FIRST;
                out.second = OUT_CUBIC_SECOND;
                break;
            }
            case easing_kind_t::in_out_cubic:
            {
                out.split = true;
                out.first = IN_CUBIC_FIRST;
                out.second = IN_CUBIC_SECOND;
                out.first_2 = OUT_CUBIC_FIRST;
                out.second_2 = OUT_CUBIC_SECOND;
                break;
            }
            case easing_kind_t::in_back:
            {
                out.first = {THIRD, 0.0f};
                out.second = {TWO_THIRDS, -OVERSHOOT / 3.0f};
                break;
            }
            case easing_kind_t::out_back:
            {
                out.first = {THIRD, (OVERSHOOT + 3.0f) / 3.0f};
                out.second = {TWO_THIRDS, 1.0f};
                break;
            }
            case easing_kind_t::in_out_back:
            {
                // the two halves carry the in_out overshoot, which is a different number from the
                // one the single-sided backs use - easing_evaluate's own, not a rounding of it
                out.split = true;
                out.first = {THIRD, 0.0f};
                out.second = {TWO_THIRDS, -OVERSHOOT_IN_OUT / 3.0f};
                out.first_2 = {THIRD, (OVERSHOOT_IN_OUT + 3.0f) / 3.0f};
                out.second_2 = {TWO_THIRDS, 1.0f};
                break;
            }
            case easing_kind_t::bezier:
            {
                // x is clamped exactly as easing_evaluate clamps it, so the curve is the motion
                out.first = {clamp(bezier_first.x, 0.0f, 1.0f), bezier_first.y};
                out.second = {clamp(bezier_second.x, 0.0f, 1.0f), bezier_second.y};
                break;
            }
            case easing_kind_t::out_elastic:
            case easing_kind_t::out_bounce:
            case easing_kind_t::custom:
            {
                out.known = false; // not a cubic at all: fitted below
                break;
            }
            }
            return out;
        }

        // A segment of the unit square [from_x, to_x] x [from_y, to_y] carrying a unit-square
        // easing's control points. The handles are offsets from their own point, which is the whole
        // of the conversion.
        static void _curve_segment_from_cubic(curve_point_t *first, curve_point_t *second, vector2_t control_first, vector2_t control_second,
                                              float32_t from_x, float32_t to_x, float32_t from_y, float32_t to_y)
        {
            float32_t span = to_x - from_x;
            float32_t rise = to_y - from_y;
            first->out_mode = curve_tangent_t::free;
            first->out_handle = {span * control_first.x, rise * control_first.y};
            second->in_mode = curve_tangent_t::free;
            second->in_handle = {span * (control_second.x - 1.0f), rise * (control_second.y - 1.0f)};
        }

        // What a kind that is not a cubic comes out as. The points are **placed where the curve
        // needs them** rather than spread evenly: a bounce's character is entirely in its cusps,
        // and a uniform seventeen-point fit rounds every one of them off - the peak of the first
        // bounce lands 0.07 low, which is a picture of a different curve. So the two ends are laid
        // down and the next point always goes at the x where the fit is currently worst, which puts
        // one *on* each cusp because that is where the error is. Deterministic, and the same
        // seventeen points every time. **Its room first**: every point it may add reserved before the first, so
        // a refused add can never leave the fit's loop waiting on a count that does not grow. False, said, when refused.
        static bool _curve_fit_easing(curve_t *curve, const easing_t &easing)
        {
            constexpr uint32_t PROBES = 257; // where the error is measured: a fine, fixed ladder
            curve_clear(curve);
            if (!curve->points.allocator)
            {
                curve->points.allocator = curve->allocator ? curve->allocator : allocator_default();
            }
            if (!list_reserve(&curve->points, CURVE_FIT_POINTS))
            {
                set_error("ui: the room for a curve's %u fitted points was refused", CURVE_FIT_POINTS);
                return false;
            }
            curve_point_t point = {};
            point.in_mode = curve_tangent_t::automatic;
            point.out_mode = curve_tangent_t::automatic;
            point.position = {0.0f, easing_evaluate(easing, 0.0f)};
            curve_add(curve, point);
            point.position = {1.0f, easing_evaluate(easing, 1.0f)};
            curve_add(curve, point);
            while (curve->points.length < CURVE_FIT_POINTS)
            {
                float32_t worst_x = 0.0f;
                float32_t worst_error = 0.0f;
                for (uint32_t probe = 1; probe + 1 < PROBES; probe++)
                {
                    float32_t x = (float32_t)probe / (float32_t)(PROBES - 1);
                    float32_t error = fabsf(easing_evaluate(easing, x) - curve_evaluate(*curve, x));
                    if (error > worst_error)
                    {
                        worst_error = error;
                        worst_x = x;
                    }
                }
                if (!(worst_error > 0.0f))
                {
                    break; // already exact on every probe: adding points would say nothing
                }
                point.position = {worst_x, easing_evaluate(easing, worst_x)};
                curve_add(curve, point); // within the room reserved above
            }
            return true;
        }

        static bool _curve_set_easing(curve_t *curve, easing_kind_t kind, const easing_t &easing, bool *fitted)
        {
            if (fitted)
            {
                *fitted = false;
            }
            if (!curve)
            {
                return false;
            }
            if (!curve->points.allocator)
            {
                curve->points.allocator = curve->allocator ? curve->allocator : allocator_default();
            }
            // The standard eases are curves over the unit square, so that is the domain they
            // arrive with. A caller wanting to see a back's overshoot widens minimum_y /
            // maximum_y afterwards - the domain is the editor's extent and never a clamp on what
            // the curve evaluates to.
            curve->minimum_x = 0.0f;
            curve->maximum_x = 1.0f;
            curve->minimum_y = 0.0f;
            curve->maximum_y = 1.0f;
            _easing_cubic_t cubic = _easing_cubic(kind, easing.first, easing.second);
            if (!cubic.known)
            {
                if (!_curve_fit_easing(curve, easing))
                {
                    return false;
                }
                if (fitted)
                {
                    *fitted = true;
                }
                return curve->points.length > 0;
            }
            curve_clear(curve);
            uint32_t count = cubic.split ? 3 : 2;
            curve_point_t blank = {};
            blank.in_mode = curve_tangent_t::free;
            blank.out_mode = curve_tangent_t::free;
            for (uint32_t index = 0; index < count; index++)
            {
                float32_t at = (float32_t)index / (float32_t)(count - 1);
                blank.position = {at, at};
                if (!list_push(&curve->points, blank))
                {
                    return false;
                }
            }
            curve_point_t *points = curve->points.data;
            if (cubic.split)
            {
                _curve_segment_from_cubic(&points[0], &points[1], cubic.first, cubic.second, 0.0f, 0.5f, 0.0f, 0.5f);
                _curve_segment_from_cubic(&points[1], &points[2], cubic.first_2, cubic.second_2, 0.5f, 1.0f, 0.5f, 1.0f);
            }
            else
            {
                _curve_segment_from_cubic(&points[0], &points[1], cubic.first, cubic.second, 0.0f, 1.0f, 0.0f, 1.0f);
            }
            // The two outer sides have no segment to derive from, so they mirror the side they do
            // have - written here rather than left to `curve_handles`, because these points are
            // `free` on both sides and a free side is returned as stored.
            points[0].in_handle = {-points[0].out_handle.x, -points[0].out_handle.y};
            points[count - 1].out_handle = {-points[count - 1].in_handle.x, -points[count - 1].in_handle.y};
            return true;
        }

        bool curve_set_easing(curve_t *curve, easing_kind_t kind, bool *fitted)
        {
            easing_t easing = {};
            easing.kind = kind;
            return _curve_set_easing(curve, kind, easing, fitted);
        }

        bool curve_set_easing(curve_t *curve, const easing_t &easing, bool *fitted)
        {
            return _curve_set_easing(curve, easing.kind, easing, fitted);
        }

        static float32_t _curve_easing_function(void *user_data, float32_t amount)
        {
            const curve_t *curve = (const curve_t *)user_data;
            if (!curve)
            {
                return amount;
            }
            float32_t minimum_x = 0.0f, maximum_x = 0.0f, minimum_y = 0.0f, maximum_y = 0.0f;
            _curve_domain(*curve, &minimum_x, &maximum_x, &minimum_y, &maximum_y);
            return curve_evaluate(*curve, minimum_x + (maximum_x - minimum_x) * amount);
        }

        easing_t curve_easing(const curve_t *curve)
        {
            easing_t easing = {};
            easing.kind = easing_kind_t::custom;
            easing.curve = _curve_easing_function;
            easing.user_data = (void *)curve;
            return easing;
        }

        // ---- the document form -------------------------------------------------------------
        // One attribute holding a block: a header row of the domain and the two extrapolations,
        // then one row per point. Through the document module's own readers and writers, as every
        // custom type is - so a curve inside a scene file carries that file's line numbers in its
        // error messages and needs no parser of its own.

        static const char *const _CURVE_TANGENT_NAMES[] = {"automatic", "free", "linear", "constant"};
        static const char *const _CURVE_EXTRAPOLATION_NAMES[] = {"constant", "linear", "loop", "ping_pong"};

        bool curve_read(document::reader_t *reader, curve_t *curve)
        {
            if (!reader || !curve)
            {
                return false;
            }
            float32_t minimum_x = 0.0f, maximum_x = 0.0f, minimum_y = 0.0f, maximum_y = 0.0f;
            uint32_t before = 0, after = 0;
            if (!document::read_float32(reader, &minimum_x) || !document::read_float32(reader, &maximum_x) ||
                !document::read_float32(reader, &minimum_y) || !document::read_float32(reader, &maximum_y) ||
                !document::read_enum(reader, _CURVE_EXTRAPOLATION_NAMES, PYCO_COUNT_OF(_CURVE_EXTRAPOLATION_NAMES), &before) ||
                !document::read_enum(reader, _CURVE_EXTRAPOLATION_NAMES, PYCO_COUNT_OF(_CURVE_EXTRAPOLATION_NAMES), &after))
            {
                return false;
            }
            // Nothing is written into the caller's curve until the whole of it has read, so a file
            // that fails halfway leaves the value it was going to replace alone.
            curve_t loaded = {};
            loaded.allocator = curve->allocator;
            loaded.points.allocator = curve->allocator ? curve->allocator : allocator_default();
            loaded.minimum_x = minimum_x;
            loaded.maximum_x = maximum_x;
            loaded.minimum_y = minimum_y;
            loaded.maximum_y = maximum_y;
            loaded.before = (curve_extrapolation_t)before;
            loaded.after = (curve_extrapolation_t)after;
            while (!document::at_end(reader))
            {
                curve_point_t point = {};
                uint32_t in_mode = 0, out_mode = 0;
                if (!document::read_vector2(reader, &point.position) ||
                    !document::read_vector2(reader, &point.in_handle) ||
                    !document::read_vector2(reader, &point.out_handle) ||
                    !document::read_enum(reader, _CURVE_TANGENT_NAMES, PYCO_COUNT_OF(_CURVE_TANGENT_NAMES), &in_mode) ||
                    !document::read_enum(reader, _CURVE_TANGENT_NAMES, PYCO_COUNT_OF(_CURVE_TANGENT_NAMES), &out_mode) ||
                    !document::read_bool(reader, &point.broken))
                {
                    curve_free(&loaded);
                    return false;
                }
                point.in_mode = (curve_tangent_t)in_mode;
                point.out_mode = (curve_tangent_t)out_mode;
                // Through curve_add and not list_push: a file may hold its rows in any order and
                // may hold two at one x, and neither is allowed to produce a curve that is not a
                // function of x.
                curve_add(&loaded, point);
            }
            list_free(&curve->points);
            allocator_t *allocator = curve->allocator;
            *curve = loaded;
            curve->allocator = allocator;
            return true;
        }

        void curve_write(document::writer_t *writer, const curve_t &curve)
        {
            if (!writer)
            {
                return;
            }
            document::write_float32(writer, curve.minimum_x);
            document::write_float32(writer, curve.maximum_x);
            document::write_float32(writer, curve.minimum_y);
            document::write_float32(writer, curve.maximum_y);
            document::write_enum(writer, _CURVE_EXTRAPOLATION_NAMES, PYCO_COUNT_OF(_CURVE_EXTRAPOLATION_NAMES), (uint32_t)curve.before);
            document::write_enum(writer, _CURVE_EXTRAPOLATION_NAMES, PYCO_COUNT_OF(_CURVE_EXTRAPOLATION_NAMES), (uint32_t)curve.after);
            for (uint32_t index = 0; index < curve.points.length; index++)
            {
                const curve_point_t &point = curve.points.data[index];
                document::write_line(writer);
                document::write_vector2(writer, point.position);
                document::write_vector2(writer, point.in_handle);
                document::write_vector2(writer, point.out_handle);
                document::write_enum(writer, _CURVE_TANGENT_NAMES, PYCO_COUNT_OF(_CURVE_TANGENT_NAMES), (uint32_t)point.in_mode);
                document::write_enum(writer, _CURVE_TANGENT_NAMES, PYCO_COUNT_OF(_CURVE_TANGENT_NAMES), (uint32_t)point.out_mode);
                document::write_bool(writer, point.broken);
            }
            document::write_end(writer);
        }

    } // namespace ui
} // namespace pyco
