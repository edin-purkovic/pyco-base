// shapes.cpp - 2D paths, stroking and anti-aliased rasterising.
//
// The vector layer under the icon runtime and anything else that has to look right at a
// size only known at run time. Three stages, each usable on its own:
//
//   build     path_t: move / line / quadratic / cubic / close, arcs folded into cubics
//   stroke    stroke_to_path: the outline that covers a stroked path, filled with nonzero
//   fill      a scanline rasteriser into an 8-bit coverage mask
//
// Nothing here knows about color, textures or a GPU: a mask is a CPU buffer.

#include "internal.h"
#include <math.h>

namespace pyco
{
    namespace shapes
    {
        // _TOLERANCE_PIXELS, the flattening error, is in ../internal.h: the ui's border ring cuts
        // a box's corners by it too.

        // Sub-scanlines per pixel row. Horizontal coverage is exact (the crossings are
        // solved for, not sampled), so this is the resolution of the vertical axis alone:
        // 16 puts a near-horizontal edge well inside a color step at icon sizes.
        constexpr uint32_t _SUBSAMPLES = 16;

        // Recursion limit for curve subdivision. A cubic needs ~10 levels at the worst
        // tolerance an icon asks for; the cap only exists so a degenerate control polygon
        // (infinities, NaN) cannot spin.
        constexpr uint32_t _MAXIMUM_SUBDIVISION_DEPTH = 20;

        // ============================================================================
        // paths
        // ============================================================================

        void path_init(path_t *path, allocator_t *allocator)
        {
            PYCO_ASSERT(path);
            *path = {};
            list_init(&path->commands, allocator);
            list_init(&path->points, allocator);
        }

        void path_free(path_t *path)
        {
            PYCO_ASSERT(path);
            list_free(&path->commands);
            list_free(&path->points);
        }

        void path_clear(path_t *path)
        {
            PYCO_ASSERT(path);
            list_clear(&path->commands);
            list_clear(&path->points);
            path->refused = false;
        }

        bool is_empty(const path_t &path)
        {
            return path.commands.length == 0;
        }

        vector2_t current_point(const path_t &path)
        {
            // Every command but `close` ends at its last point, and `close` returns to the
            // subpath's `move`. Walking back is cheap next to remembering it in the struct,
            // which a caller building a path by hand would have to keep correct.
            if (path.commands.length == 0)
            {
                return {0, 0};
            }
            if ((command_t)path.commands.data[path.commands.length - 1] != command_t::close)
            {
                return path.points.data[path.points.length - 1];
            }
            uint32_t point_index = path.points.length;
            for (uint32_t command_index = path.commands.length; command_index > 0;)
            {
                command_index--;
                command_t command = (command_t)path.commands.data[command_index];
                if (command == command_t::move)
                {
                    return path.points.data[point_index - 1];
                }
                switch (command)
                {
                case command_t::line:
                    point_index -= 1;
                    break;
                case command_t::quadratic:
                    point_index -= 2;
                    break;
                case command_t::cubic:
                    point_index -= 3;
                    break;
                default:
                    break;
                }
            }
            return {0, 0};
        }

        // **One command, whole or not at all**: the command's room and all its points' had first,
        // so the two lists stay in step - a reader walks the commands and takes their points with no check of its own.
        // A refusal is noted on the path, and a path that has met one takes nothing more: what it holds is a prefix.
        static bool _command_room(path_t *path, uint32_t points)
        {
            if (path->refused)
            {
                return false;
            }
            if (!list_reserve_more(&path->commands, 1) || !list_reserve_more(&path->points, points))
            {
                path->refused = true;
                return false;
            }
            return true;
        }

        void move_to(path_t *path, vector2_t point)
        {
            PYCO_ASSERT(path);
            if (!_command_room(path, 1))
            {
                return;
            }
            list_push_reserved(&path->commands) = (uint8_t)command_t::move;
            list_push_reserved(&path->points) = point;
        }

        void line_to(path_t *path, vector2_t point)
        {
            PYCO_ASSERT(path);
            if (!_command_room(path, 1))
            {
                return;
            }
            list_push_reserved(&path->commands) = (uint8_t)command_t::line;
            list_push_reserved(&path->points) = point;
        }

        void quadratic_to(path_t *path, vector2_t control, vector2_t end)
        {
            PYCO_ASSERT(path);
            if (!_command_room(path, 2))
            {
                return;
            }
            list_push_reserved(&path->commands) = (uint8_t)command_t::quadratic;
            list_push_reserved(&path->points) = control;
            list_push_reserved(&path->points) = end;
        }

        void cubic_to(path_t *path, vector2_t first_control, vector2_t second_control, vector2_t end)
        {
            PYCO_ASSERT(path);
            if (!_command_room(path, 3))
            {
                return;
            }
            list_push_reserved(&path->commands) = (uint8_t)command_t::cubic;
            list_push_reserved(&path->points) = first_control;
            list_push_reserved(&path->points) = second_control;
            list_push_reserved(&path->points) = end;
        }

        void close(path_t *path)
        {
            PYCO_ASSERT(path);
            if (path->commands.length == 0)
            {
                return;
            }
            if ((command_t)path->commands.data[path->commands.length - 1] == command_t::close)
            {
                return;
            }
            if (!_command_room(path, 0))
            {
                return;
            }
            list_push_reserved(&path->commands) = (uint8_t)command_t::close;
        }

        // ---- arcs ------------------------------------------------------------------
        // SVG gives an arc by where it ends (F.6.5); everything downstream wants cubics.
        // The conversion is done here, once, so flattening, stroking and the baked format
        // never carry the centre-parameterisation maths.

        void arc_to(path_t *path, vector2_t radii, float32_t rotation_radians, bool large_arc, bool sweep, vector2_t end)
        {
            PYCO_ASSERT(path);
            vector2_t start = current_point(*path);
            float32_t radius_x = fabsf(radii.x);
            float32_t radius_y = fabsf(radii.y);
            if (radius_x <= 0.0f || radius_y <= 0.0f || (start.x == end.x && start.y == end.y))
            {
                // Degenerate radii make the arc a straight line; coincident endpoints make
                // it nothing at all. Both are what SVG asks for, not error cases.
                if (start.x != end.x || start.y != end.y)
                {
                    line_to(path, end);
                }
                return;
            }

            float32_t cosine = cosf(rotation_radians);
            float32_t sine = sinf(rotation_radians);

            // Into the ellipse's own frame, halfway between the endpoints.
            float32_t half_x = (start.x - end.x) * 0.5f;
            float32_t half_y = (start.y - end.y) * 0.5f;
            float32_t primed_x = cosine * half_x + sine * half_y;
            float32_t primed_y = -sine * half_x + cosine * half_y;

            // Radii too small to reach across are scaled up until they exactly do.
            float32_t lambda = (primed_x * primed_x) / (radius_x * radius_x) + (primed_y * primed_y) / (radius_y * radius_y);
            if (lambda > 1.0f)
            {
                float32_t stretch = sqrtf(lambda);
                radius_x *= stretch;
                radius_y *= stretch;
            }

            float32_t radius_x_squared = radius_x * radius_x;
            float32_t radius_y_squared = radius_y * radius_y;
            float32_t denominator = radius_x_squared * primed_y * primed_y + radius_y_squared * primed_x * primed_x;
            float32_t numerator = radius_x_squared * radius_y_squared - denominator;
            if (numerator < 0.0f)
            {
                numerator = 0.0f; // only rounding can get here, the scaling above guarantees it
            }
            float32_t factor = denominator > 0.0f ? sqrtf(numerator / denominator) : 0.0f;
            if (large_arc == sweep)
            {
                factor = -factor;
            }
            float32_t center_primed_x = factor * (radius_x * primed_y / radius_y);
            float32_t center_primed_y = factor * -(radius_y * primed_x / radius_x);
            float32_t center_x = cosine * center_primed_x - sine * center_primed_y + (start.x + end.x) * 0.5f;
            float32_t center_y = sine * center_primed_x + cosine * center_primed_y + (start.y + end.y) * 0.5f;

            float32_t start_x = (primed_x - center_primed_x) / radius_x;
            float32_t start_y = (primed_y - center_primed_y) / radius_y;
            float32_t finish_x = (-primed_x - center_primed_x) / radius_x;
            float32_t finish_y = (-primed_y - center_primed_y) / radius_y;
            float32_t start_angle = atan2f(start_y, start_x);
            float32_t sweep_angle = atan2f(finish_y, finish_x) - start_angle;
            if (!sweep && sweep_angle > 0.0f)
            {
                sweep_angle -= 2.0f * PI;
            }
            else if (sweep && sweep_angle < 0.0f)
            {
                sweep_angle += 2.0f * PI;
            }

            // A cubic tracks a circular arc to within a ten-thousandth of the radius up to
            // a quarter turn and degrades fast past it, so the sweep is cut into quarters.
            // Through the pixel boundary: a sweep is a difference of two atan2 angles folded once, so a
            // finite one is within a full turn - four quarters at most - and one that is no number is no quarter.
            uint32_t segment_count = _bounded_count((float64_t)ceilf(fabsf(sweep_angle) / (PI * 0.5f)), 0, 4);
            if (segment_count == 0)
            {
                segment_count = 1;
            }
            float32_t segment_angle = sweep_angle / (float32_t)segment_count;
            float32_t handle = 4.0f / 3.0f * tanf(segment_angle * 0.25f);
            float32_t angle = start_angle;
            for (uint32_t segment = 0; segment < segment_count; ++segment)
            {
                float32_t angle_end = angle + segment_angle;
                float32_t cosine_start = cosf(angle);
                float32_t sine_start = sinf(angle);
                float32_t cosine_end = cosf(angle_end);
                float32_t sine_end = sinf(angle_end);

                // On the unit circle, then through the ellipse's scale and rotation.
                vector2_t unit_first_control = {cosine_start - handle * sine_start, sine_start + handle * cosine_start};
                vector2_t unit_second_control = {cosine_end + handle * sine_end, sine_end - handle * cosine_end};
                vector2_t unit_end = {cosine_end, sine_end};

                vector2_t first_control = {
                    center_x + cosine * radius_x * unit_first_control.x - sine * radius_y * unit_first_control.y,
                    center_y + sine * radius_x * unit_first_control.x + cosine * radius_y * unit_first_control.y};
                vector2_t second_control = {
                    center_x + cosine * radius_x * unit_second_control.x - sine * radius_y * unit_second_control.y,
                    center_y + sine * radius_x * unit_second_control.x + cosine * radius_y * unit_second_control.y};
                vector2_t point_end = {
                    center_x + cosine * radius_x * unit_end.x - sine * radius_y * unit_end.y,
                    center_y + sine * radius_x * unit_end.x + cosine * radius_y * unit_end.y};

                // The last segment lands on the caller's endpoint exactly rather than on
                // what the trigonometry produces; an icon closed by an arc must close.
                if (segment + 1 == segment_count)
                {
                    point_end = end;
                }
                cubic_to(path, first_control, second_control, point_end);
                angle = angle_end;
            }
        }

        // ---- primitives ---------------------------------------------------------------

        void add_rectangle(path_t *path, vector2_t minimum, vector2_t maximum)
        {
            move_to(path, minimum);
            line_to(path, {maximum.x, minimum.y});
            line_to(path, maximum);
            line_to(path, {minimum.x, maximum.y});
            close(path);
        }

        void add_rounded_rectangle(path_t *path, vector2_t minimum, vector2_t maximum, float32_t radius)
        {
            float32_t half_width = (maximum.x - minimum.x) * 0.5f;
            float32_t half_height = (maximum.y - minimum.y) * 0.5f;
            if (radius > half_width)
            {
                radius = half_width;
            }
            if (radius > half_height)
            {
                radius = half_height;
            }
            if (radius <= 0.0f)
            {
                add_rectangle(path, minimum, maximum);
                return;
            }
            move_to(path, {minimum.x + radius, minimum.y});
            line_to(path, {maximum.x - radius, minimum.y});
            arc_to(path, {radius, radius}, 0.0f, false, true, {maximum.x, minimum.y + radius});
            line_to(path, {maximum.x, maximum.y - radius});
            arc_to(path, {radius, radius}, 0.0f, false, true, {maximum.x - radius, maximum.y});
            line_to(path, {minimum.x + radius, maximum.y});
            arc_to(path, {radius, radius}, 0.0f, false, true, {minimum.x, maximum.y - radius});
            line_to(path, {minimum.x, minimum.y + radius});
            arc_to(path, {radius, radius}, 0.0f, false, true, {minimum.x + radius, minimum.y});
            close(path);
        }

        void add_ellipse(path_t *path, vector2_t center, vector2_t radii)
        {
            if (radii.x == 0.0f || radii.y == 0.0f)
            {
                return;
            }
            // Two half turns: one arc cannot express a full ellipse, its endpoints coincide.
            move_to(path, {center.x - radii.x, center.y});
            arc_to(path, radii, 0.0f, false, true, {center.x + radii.x, center.y});
            arc_to(path, radii, 0.0f, false, true, {center.x - radii.x, center.y});
            close(path);
        }

        void add_circle(path_t *path, vector2_t center, float32_t radius)
        {
            add_ellipse(path, center, {radius, radius});
        }

        // ---- bounds ---------------------------------------------------------------------

        static void _extend(bounds_t *box, vector2_t point)
        {
            if (point.x < box->minimum.x)
            {
                box->minimum.x = point.x;
            }
            if (point.y < box->minimum.y)
            {
                box->minimum.y = point.y;
            }
            if (point.x > box->maximum.x)
            {
                box->maximum.x = point.x;
            }
            if (point.y > box->maximum.y)
            {
                box->maximum.y = point.y;
            }
        }

        static float32_t _cubic_at(float32_t a, float32_t b, float32_t c, float32_t d, float32_t t)
        {
            float32_t inverse = 1.0f - t;
            return inverse * inverse * inverse * a + 3.0f * inverse * inverse * t * b + 3.0f * inverse * t * t * c + t * t * t * d;
        }

        // The extrema of one axis of a cubic: where its derivative, a quadratic, is zero.
        // Including them is what makes the box the ink and not the control hull.
        static void _extend_cubic_axis(float32_t *minimum, float32_t *maximum, float32_t a, float32_t b, float32_t c, float32_t d)
        {
            float32_t quadratic_a = -a + 3.0f * b - 3.0f * c + d;
            float32_t quadratic_b = 2.0f * (a - 2.0f * b + c);
            float32_t quadratic_c = -a + b;
            float32_t roots[2];
            uint32_t root_count = 0;
            if (fabsf(quadratic_a) < 1e-9f)
            {
                if (fabsf(quadratic_b) > 1e-9f)
                {
                    roots[root_count++] = -quadratic_c / quadratic_b;
                }
            }
            else
            {
                float32_t discriminant = quadratic_b * quadratic_b - 4.0f * quadratic_a * quadratic_c;
                if (discriminant >= 0.0f)
                {
                    float32_t root = sqrtf(discriminant);
                    roots[root_count++] = (-quadratic_b + root) / (2.0f * quadratic_a);
                    roots[root_count++] = (-quadratic_b - root) / (2.0f * quadratic_a);
                }
            }
            for (uint32_t index = 0; index < root_count; ++index)
            {
                if (roots[index] <= 0.0f || roots[index] >= 1.0f)
                {
                    continue; // the endpoints are already in the box
                }
                float32_t value = _cubic_at(a, b, c, d, roots[index]);
                if (value < *minimum)
                {
                    *minimum = value;
                }
                if (value > *maximum)
                {
                    *maximum = value;
                }
            }
        }

        bounds_t bounds(const path_t &path)
        {
            bounds_t box = {{1e30f, 1e30f}, {-1e30f, -1e30f}};
            uint32_t point_index = 0;
            vector2_t start = {0, 0};
            for (uint32_t command_index = 0; command_index < path.commands.length; ++command_index)
            {
                switch ((command_t)path.commands.data[command_index])
                {
                case command_t::move:
                case command_t::line:
                {
                    start = path.points.data[point_index++];
                    _extend(&box, start);
                    break;
                }
                case command_t::quadratic:
                {
                    vector2_t control = path.points.data[point_index++];
                    vector2_t end = path.points.data[point_index++];
                    // As a cubic, so one extrema solver covers both curve kinds.
                    vector2_t first_control = start + (control - start) * (2.0f / 3.0f);
                    vector2_t second_control = end + (control - end) * (2.0f / 3.0f);
                    _extend(&box, end);
                    _extend_cubic_axis(&box.minimum.x, &box.maximum.x, start.x, first_control.x, second_control.x, end.x);
                    _extend_cubic_axis(&box.minimum.y, &box.maximum.y, start.y, first_control.y, second_control.y, end.y);
                    start = end;
                    break;
                }
                case command_t::cubic:
                {
                    vector2_t first_control = path.points.data[point_index++];
                    vector2_t second_control = path.points.data[point_index++];
                    vector2_t end = path.points.data[point_index++];
                    _extend(&box, end);
                    _extend_cubic_axis(&box.minimum.x, &box.maximum.x, start.x, first_control.x, second_control.x, end.x);
                    _extend_cubic_axis(&box.minimum.y, &box.maximum.y, start.y, first_control.y, second_control.y, end.y);
                    start = end;
                    break;
                }
                case command_t::close:
                default:
                {
                    break;
                }
                }
            }
            return box;
        }

        // ============================================================================
        // transforms
        // ============================================================================

        transform_t transform_translate(vector2_t translation)
        {
            return {1, 0, 0, 1, translation.x, translation.y};
        }

        transform_t transform_scale(vector2_t scale)
        {
            return {scale.x, 0, 0, scale.y, 0, 0};
        }

        transform_t transform_rotate(float32_t radians)
        {
            float32_t cosine = cosf(radians);
            float32_t sine = sinf(radians);
            return {cosine, sine, -sine, cosine, 0, 0};
        }

        transform_t transform_multiply(const transform_t &first, const transform_t &second)
        {
            return {
                first.a * second.a + first.b * second.c,
                first.a * second.b + first.b * second.d,
                first.c * second.a + first.d * second.c,
                first.c * second.b + first.d * second.d,
                first.e * second.a + first.f * second.c + second.e,
                first.e * second.b + first.f * second.d + second.f};
        }

        vector2_t transform_point(const transform_t &transform, vector2_t point)
        {
            return {transform.a * point.x + transform.c * point.y + transform.e,
                    transform.b * point.x + transform.d * point.y + transform.f};
        }

        void transform_path(path_t *path, const transform_t &transform)
        {
            PYCO_ASSERT(path);
            for (uint32_t index = 0; index < path->points.length; ++index)
            {
                path->points.data[index] = transform_point(transform, path->points.data[index]);
            }
        }

        vector2_t transform_direction(const transform_t &transform, vector2_t direction)
        {
            return {transform.a * direction.x + transform.c * direction.y,
                    transform.b * direction.x + transform.d * direction.y};
        }

        float32_t transform_magnitude(const transform_t &transform)
        {
            float32_t determinant = fabsf(transform.a * transform.d - transform.b * transform.c);
            return sqrtf(determinant);
        }

        // ============================================================================
        // flattening
        // ============================================================================
        // Curves become line segments; everything after this point sees polylines only.

        struct _subpath_t
        {
            uint32_t first;
            uint32_t count;
            bool closed;
        };

        // **The mask a fill or a stroke draws into, as the window outside which it may simplify**, so
        // that what a tile costs is about what it shows, never the whole figure's size. `to_mask` maps the points a test
        // is given into the mask's pixels: the identity for a fill's flattening, whose points are already there, and
        // the stroke's own transform for the stroker, whose points are the path's. `reach` (mask pixels) is what the
        // stroker adds beyond its centre line (`_stroke_reach`), 0 for a fill. `stretch` is the most `to_mask` lengthens
        // a length (its largest singular value, in float64), `shrink` the least (its smallest, |det| / stretch).
        // `covered`: a piece of the stroke's outline holds the whole window, so nothing more of
        // this outline can change the mask.
        struct _window_t
        {
            transform_t to_mask;
            float32_t width, height;
            float32_t reach;
            float32_t stretch, shrink;
            bool cull;    // false: nothing simplified, only counted - the reference a case compares a tile against
            bool probing; // the stroker's first pass: a piece is asked only whether it holds the window, and made only if so
            bool covered;
            _shape_counts_t *counts; // may be null
        };

        static _window_t _window_of(const mask_t &mask, const transform_t &to_mask, _shape_counts_t *counts, bool cull)
        {
            _window_t window = {};
            window.to_mask = to_mask;
            window.width = (float32_t)mask.width;
            window.height = (float32_t)mask.height;
            float64_t sum = (float64_t)to_mask.a * to_mask.a + (float64_t)to_mask.b * to_mask.b + (float64_t)to_mask.c * to_mask.c + (float64_t)to_mask.d * to_mask.d;
            float64_t determinant = fabs((float64_t)to_mask.a * to_mask.d - (float64_t)to_mask.b * to_mask.c);
            float64_t largest = sqrt(0.5 * (sum + sqrt(fmax(sum * sum - 4.0 * determinant * determinant, 0.0))));
            window.stretch = (float32_t)largest;
            window.shrink = largest > 0.0 ? (float32_t)(determinant / largest) : 0.0f;
            window.cull = cull;
            window.counts = counts;
            return window;
        }

        // A point into the mask, and how far float32's rounding may have put it from where it is: four ulps of the
        // terms each coordinate is summed from. At a figure's size those terms cancel across billions of pixels (a
        // 4e9-pixel icon's x times its scale, less its window), so the slack is the terms', never the result's; it
        // holds the rounding of a point the stroker made in the path's units too, whose ulp the scale carries into
        // these terms.
        static vector2_t _window_point(const _window_t &window, vector2_t point, float32_t *slack)
        {
            const transform_t &to = window.to_mask;
            float32_t terms_x = fabsf(to.a * point.x) + fabsf(to.c * point.y) + fabsf(to.e);
            float32_t terms_y = fabsf(to.b * point.x) + fabsf(to.d * point.y) + fabsf(to.f);
            float32_t terms = terms_x > terms_y ? terms_x : terms_y;
            *slack = 4.0f * (nextafterf(terms, INFINITY) - terms);
            return transform_point(to, point);
        }

        // Every point past one same side of the window by `extent` (mask pixels) and its slack: a sub-curve's hull, or a
        // piece drawn about them, has nothing in the window. Each test is written so a value that is no number never
        // says "outside": a figure that is no number is drawn as it always was, and `encode` (and a path's own room)
        // keeps such points out of a figure in the first place.
        static bool _window_misses(const _window_t &window, const vector2_t *points, uint32_t count, float32_t extent)
        {
            bool left = true;
            bool right = true;
            bool above = true;
            bool below = true;
            for (uint32_t index = 0; index < count; ++index)
            {
                float32_t slack = 0.0f;
                vector2_t point = _window_point(window, points[index], &slack);
                float32_t clear = extent + slack;
                left = left && point.x + clear < 0.0f;
                right = right && point.x - clear > window.width;
                above = above && point.y + clear < 0.0f;
                below = below && point.y - clear > window.height;
            }
            return left || right || above || below;
        }

        static bool _flatten_cubic(list_t<vector2_t> *output, vector2_t start, vector2_t first_control, vector2_t second_control,
                                   vector2_t end, float32_t tolerance_squared, uint32_t depth, const _window_t *window)
        {
            // **A sub-curve the window cannot see is its chord**, tested at every level, so a curve that
            // crosses the window sheds its outside halves at once and one wholly outside costs its chord alone. Exact:
            // the region between a curve and its chord - and between the chord and any polyline the curve flattens to,
            // whose points are its own splits' and lie in its control points' box, since a float midpoint never leaves
            // its interval - lies in that box, so no point outside it changes its winding. A fill's rasterizer reads
            // nothing past the window but a crossing's direction (`_accumulate_span` clips a span to it, and a row past
            // it is never sampled), so its box needs no margin; a stroke's grows by the reach of what the stroker draws
            // about each point.
            if (window && window->cull)
            {
                const vector2_t hull[4] = {start, first_control, second_control, end};
                if (_window_misses(*window, hull, 4, window->reach))
                {
                    return list_push(output, end) != nullptr;
                }
            }
            // The classic control-polygon deviation test: how far the two control points sit
            // from the chord, which bounds the curve's own deviation from it.
            float32_t deviation_first_x = 3.0f * first_control.x - 2.0f * start.x - end.x;
            float32_t deviation_first_y = 3.0f * first_control.y - 2.0f * start.y - end.y;
            float32_t deviation_second_x = 3.0f * second_control.x - start.x - 2.0f * end.x;
            float32_t deviation_second_y = 3.0f * second_control.y - start.y - 2.0f * end.y;
            deviation_first_x *= deviation_first_x;
            deviation_first_y *= deviation_first_y;
            deviation_second_x *= deviation_second_x;
            deviation_second_y *= deviation_second_y;
            if (deviation_second_x > deviation_first_x)
            {
                deviation_first_x = deviation_second_x;
            }
            if (deviation_second_y > deviation_first_y)
            {
                deviation_first_y = deviation_second_y;
            }
            if (depth >= _MAXIMUM_SUBDIVISION_DEPTH || deviation_first_x + deviation_first_y <= 16.0f * tolerance_squared)
            {
                return list_push(output, end) != nullptr;
            }
            // de Casteljau at the midpoint.
            vector2_t start_first = (start + first_control) * 0.5f;
            vector2_t middle = (first_control + second_control) * 0.5f;
            vector2_t second_end = (second_control + end) * 0.5f;
            vector2_t left = (start_first + middle) * 0.5f;
            vector2_t right = (middle + second_end) * 0.5f;
            vector2_t split = (left + right) * 0.5f;
            return _flatten_cubic(output, start, start_first, left, split, tolerance_squared, depth + 1, window) &&
                   _flatten_cubic(output, split, right, second_end, end, tolerance_squared, depth + 1, window);
        }

        // Walks a path, applies `transform` and appends one polyline per subpath. Points that repeat are dropped: a
        // zero-length segment has no normal, which would put a NaN through the stroker. **Every point and subpath
        // asked**: a refusal stops it and answers false - never a subpath whose first point was
        // not had, which a close reads back.
        static bool _flatten(list_t<vector2_t> *points, list_t<_subpath_t> *subpaths, const path_t &path,
                             const transform_t &transform, float32_t tolerance, const _window_t *window)
        {
            uint32_t first_point = points->length;
            float32_t tolerance_squared = tolerance * tolerance;
            uint32_t point_index = 0;
            _subpath_t current = {};
            bool open = false;
            // A path that draws before it moves starts at the origin - the transformed
            // origin, like every other point here, not the raw one.
            vector2_t position = transform_point(transform, {0, 0});

            for (uint32_t command_index = 0; command_index < path.commands.length; ++command_index)
            {
                command_t command = (command_t)path.commands.data[command_index];
                if (command == command_t::move)
                {
                    if (open)
                    {
                        current.count = points->length - current.first;
                        if (!list_push(subpaths, current))
                        {
                            return false;
                        }
                    }
                    position = transform_point(transform, path.points.data[point_index++]);
                    current = {};
                    current.first = points->length;
                    if (!list_push(points, position))
                    {
                        return false;
                    }
                    open = true;
                    continue;
                }
                if (!open)
                {
                    // A path that draws before it moves starts at the origin, as SVG does.
                    current = {};
                    current.first = points->length;
                    if (!list_push(points, position))
                    {
                        return false;
                    }
                    open = true;
                }
                switch (command)
                {
                case command_t::line:
                {
                    position = transform_point(transform, path.points.data[point_index++]);
                    if (!list_push(points, position))
                    {
                        return false;
                    }
                    break;
                }
                case command_t::quadratic:
                {
                    vector2_t control = transform_point(transform, path.points.data[point_index++]);
                    vector2_t end = transform_point(transform, path.points.data[point_index++]);
                    vector2_t first_control = position + (control - position) * (2.0f / 3.0f);
                    vector2_t second_control = end + (control - end) * (2.0f / 3.0f);
                    if (!_flatten_cubic(points, position, first_control, second_control, end, tolerance_squared, 0, window))
                    {
                        return false;
                    }
                    position = end;
                    break;
                }
                case command_t::cubic:
                {
                    vector2_t first_control = transform_point(transform, path.points.data[point_index++]);
                    vector2_t second_control = transform_point(transform, path.points.data[point_index++]);
                    vector2_t end = transform_point(transform, path.points.data[point_index++]);
                    if (!_flatten_cubic(points, position, first_control, second_control, end, tolerance_squared, 0, window))
                    {
                        return false;
                    }
                    position = end;
                    break;
                }
                case command_t::close:
                {
                    current.count = points->length - current.first;
                    current.closed = true;
                    position = points->data[current.first];
                    if (!list_push(subpaths, current))
                    {
                        return false;
                    }
                    current = {};
                    // No subpath is opened here. Starting one eagerly left a trailing
                    // single point on every closed path, which fills as nothing but
                    // strokes as a dot - a visible square at the start of any closed
                    // path drawn with a square cap. The branch above opens one if a
                    // drawing command does follow, from this same position.
                    open = false;
                    break;
                }
                default:
                {
                    break;
                }
                }
            }
            if (open)
            {
                current.count = points->length - current.first;
                if (!list_push(subpaths, current))
                {
                    return false;
                }
            }

            // Drop repeats inside each subpath, in place, keeping the subpath ranges valid.
            uint32_t write_index = 0;
            for (uint32_t subpath_index = 0; subpath_index < subpaths->length; ++subpath_index)
            {
                _subpath_t *subpath = &subpaths->data[subpath_index];
                uint32_t read_first = subpath->first;
                uint32_t read_count = subpath->count;
                subpath->first = write_index;
                uint32_t kept = 0;
                for (uint32_t index = 0; index < read_count; ++index)
                {
                    vector2_t point = points->data[read_first + index];
                    if (kept > 0)
                    {
                        vector2_t previous = points->data[write_index - 1];
                        if (fabsf(point.x - previous.x) < 1e-6f && fabsf(point.y - previous.y) < 1e-6f)
                        {
                            continue;
                        }
                    }
                    points->data[write_index++] = point;
                    kept++;
                }
                // A closed subpath whose last point repeats its first carries a duplicate
                // the closing segment would otherwise make into a zero-length one.
                if (subpath->closed && kept > 1)
                {
                    vector2_t first = points->data[subpath->first];
                    vector2_t last = points->data[write_index - 1];
                    if (fabsf(first.x - last.x) < 1e-6f && fabsf(first.y - last.y) < 1e-6f)
                    {
                        write_index--;
                        kept--;
                    }
                }
                subpath->count = kept;
            }
            points->length = write_index;
            if (window && window->counts)
            {
                window->counts->flattened += points->length - first_point;
            }
            return true;
        }

        // ============================================================================
        // stroking
        // ============================================================================
        // The outline is not one offset curve but a pile of overlapping pieces - a quad per
        // segment, a wedge or a disc per join, a cap per end - all wound the same way and
        // filled with nonzero, which unions them. Offsetting a path as a single outline
        // means solving its self-intersections; this does not, and an icon's stroke crosses
        // itself all the time.

        static float32_t _signed_area(const vector2_t *points, uint32_t count)
        {
            float32_t total = 0.0f;
            for (uint32_t index = 0; index < count; ++index)
            {
                vector2_t current = points[index];
                vector2_t next = points[(index + 1) % count];
                total += current.x * next.y - next.x * current.y;
            }
            return total * 0.5f;
        }

        // Appends a closed polygon wound negative, whichever way the caller listed it.
        static void _emit_polygon(path_t *outline, const vector2_t *points, uint32_t count)
        {
            if (count < 3)
            {
                return;
            }
            if (_signed_area(points, count) <= 0.0f)
            {
                move_to(outline, points[0]);
                for (uint32_t index = 1; index < count; ++index)
                {
                    line_to(outline, points[index]);
                }
            }
            else
            {
                move_to(outline, points[count - 1]);
                for (uint32_t index = count - 1; index > 0;) // count is at least 3: fewer returned above
                {
                    index--;
                    line_to(outline, points[index]);
                }
            }
            close(outline);
        }

        // **A piece of a stroke's outline, tested against the window before it is made**. Every piece the
        // stroker emits is convex - a segment's quad, a bevel's triangle, a miter's kite (the vertex, its two offset
        // points and the tip beyond them on the bisector), a square cap's or a square dot's square, and a disc's regular
        // polygon - so: a piece whose corners are all past one side of the window draws nothing in it and is not made,
        // exact since a piece's winding is 0 outside itself; and a piece holding the window's four corners holds the
        // whole window, whose coverage is then whole under the nonzero rule whatever else is drawn. So the stroker asks
        // every piece first, making none (`probing`): one that holds the window is made alone and ends the outline
        // (`covered`); only where none does is a second pass made of the pieces the window can see. Each piece is asked
        // by its few corners, or a disc by its centre and radius, before any of its points are made. The stroker's
        // flattening is paid by then; what the passes save is the pieces, their edges and the rasterizer's rows.
        static bool _covers_polygon(const _window_t &window, const vector2_t *points, uint32_t count)
        {
            vector2_t mapped[4];
            float32_t margin = 0.0f;
            for (uint32_t index = 0; index < count; ++index)
            {
                float32_t slack = 0.0f;
                mapped[index] = _window_point(window, points[index], &slack);
                margin = slack > margin ? slack : margin;
            }
            float32_t area = 0.0f;
            for (uint32_t index = 0; index < count; ++index)
            {
                vector2_t from = mapped[index];
                vector2_t to = mapped[(index + 1) % count];
                area += from.x * to.y - to.x * from.y;
            }
            if (!(fabsf(area) > 0.0f))
            {
                return false;
            }
            float32_t side = area > 0.0f ? 1.0f : -1.0f;
            const vector2_t corners[4] = {{0.0f, 0.0f}, {window.width, 0.0f}, {window.width, window.height}, {0.0f, window.height}};
            for (uint32_t index = 0; index < count; ++index)
            {
                vector2_t from = mapped[index];
                vector2_t edge = mapped[(index + 1) % count] - from;
                float32_t length = sqrtf(edge.x * edge.x + edge.y * edge.y);
                if (length == 0.0f)
                {
                    continue; // a corner repeated: no side of its own
                }
                for (uint32_t corner = 0; corner < 4; ++corner)
                {
                    float32_t inside = side * (edge.x * (corners[corner].y - from.y) - edge.y * (corners[corner].x - from.x));
                    if (!(inside >= margin * length))
                    {
                        return false;
                    }
                }
            }
            return true;
        }

        // A disc's polygon holds the window where the circle inscribed in it - `inscribed`, the points' units - does,
        // shrunk by the least the transform shrinks a length, less the centre's slack: conservative toward "not covered".
        static bool _covers_disc(const _window_t &window, vector2_t center, float32_t inscribed)
        {
            float32_t slack = 0.0f;
            vector2_t mapped = _window_point(window, center, &slack);
            float32_t inner = inscribed * window.shrink - slack;
            if (!(inner > 0.0f))
            {
                return false;
            }
            const vector2_t corners[4] = {{0.0f, 0.0f}, {window.width, 0.0f}, {window.width, window.height}, {0.0f, window.height}};
            for (uint32_t corner = 0; corner < 4; ++corner)
            {
                float32_t across = corners[corner].x - mapped.x;
                float32_t down = corners[corner].y - mapped.y;
                if (!(across * across + down * down <= inner * inner))
                {
                    return false;
                }
            }
            return true;
        }

        // A disc of `radius` (mask pixels, at least its own) about `center` draws nothing in the window: the window's point
        // nearest its centre lies farther than the radius and the centre's slack. Tested as a disc, never by its box,
        // whose corners would keep every disc near the window.
        static bool _disc_misses(const _window_t &window, vector2_t center, float32_t radius)
        {
            float32_t slack = 0.0f;
            vector2_t mapped = _window_point(window, center, &slack);
            float32_t nearest_x = mapped.x < 0.0f ? 0.0f : (mapped.x > window.width ? window.width : mapped.x);
            float32_t nearest_y = mapped.y < 0.0f ? 0.0f : (mapped.y > window.height ? window.height : mapped.y);
            float32_t across = mapped.x - nearest_x;
            float32_t down = mapped.y - nearest_y;
            float32_t clear = radius + slack;
            return across * across + down * down > clear * clear;
        }

        // A convex piece draws nothing in the window: its corners all past one side of the window, or the window's four
        // corners all outside one of its edges by the corners' slack - the two families of separating axes a convex
        // polygon and a rectangle have, so a piece that misses is always found, never only one whose box misses.
        static bool _polygon_misses(const _window_t &window, const vector2_t *points, uint32_t count)
        {
            if (_window_misses(window, points, count, 0.0f))
            {
                return true;
            }
            vector2_t mapped[4];
            float32_t margin = 0.0f;
            float32_t area = 0.0f;
            for (uint32_t index = 0; index < count; ++index)
            {
                float32_t slack = 0.0f;
                mapped[index] = _window_point(window, points[index], &slack);
                margin = slack > margin ? slack : margin;
            }
            for (uint32_t index = 0; index < count; ++index)
            {
                area += mapped[index].x * mapped[(index + 1) % count].y - mapped[(index + 1) % count].x * mapped[index].y;
            }
            if (!(fabsf(area) > 0.0f))
            {
                return false;
            }
            float32_t side = area > 0.0f ? 1.0f : -1.0f;
            const vector2_t corners[4] = {{0.0f, 0.0f}, {window.width, 0.0f}, {window.width, window.height}, {0.0f, window.height}};
            for (uint32_t index = 0; index < count; ++index)
            {
                vector2_t from = mapped[index];
                vector2_t edge = mapped[(index + 1) % count] - from;
                float32_t length = sqrtf(edge.x * edge.x + edge.y * edge.y);
                bool separates = length > 0.0f;
                for (uint32_t corner = 0; corner < 4 && separates; ++corner)
                {
                    float32_t inside = side * (edge.x * (corners[corner].y - from.y) - edge.y * (corners[corner].x - from.x));
                    separates = inside < -margin * length;
                }
                if (separates)
                {
                    return true;
                }
            }
            return false;
        }

        static void _emit_piece(path_t *outline, _window_t *window, const vector2_t *points, uint32_t count)
        {
            if (window && window->cull)
            {
                if (window->covered)
                {
                    return;
                }
                if (window->probing)
                {
                    window->covered = _covers_polygon(*window, points, count);
                    if (window->covered)
                    {
                        _emit_polygon(outline, points, count);
                    }
                    return;
                }
                if (_polygon_misses(*window, points, count))
                {
                    return;
                }
            }
            _emit_polygon(outline, points, count);
        }

        // A full disc, not the wedge a round join strictly needs: the rest of it is already
        // covered by the segments either side, and one primitive then serves round joins,
        // round caps and the dot a zero-length subpath renders as.
        static void _emit_disc(path_t *outline, vector2_t center, float32_t radius, float32_t tolerance, _window_t *window)
        {
            if (radius <= 0.0f)
            {
                return;
            }
            uint32_t segment_count = DISC_SEGMENTS_MINIMUM;
            if (tolerance > 0.0f && tolerance < radius)
            {
                // Through the pixel boundary, held to the disc's segments at least and at most.
                float32_t step = acosf(1.0f - tolerance / radius);
                segment_count = step > 1e-4f ? _bounded_count((float64_t)ceilf(PI / step), DISC_SEGMENTS_MINIMUM, DISC_SEGMENTS_MAXIMUM) : DISC_SEGMENTS_MAXIMUM;
            }
            // Vertices pushed out to where the polygon straddles the circle instead of
            // sitting inside it: the corners now bulge out by as much as the edge midpoints
            // cut in. An inscribed ring is short on area by two thirds of its perimeter
            // times the deviation, one-sided, and round joins and caps are on almost every
            // stroked icon - the dot at the end of a 2 pixel stroke came out a tenth small.
            float32_t vertex_radius = 2.0f * radius / (1.0f + cosf(PI / (float32_t)segment_count));
            if (window && window->cull)
            {
                // asked by its centre and its vertex radius, before its points are made
                if (window->covered)
                {
                    return;
                }
                if (window->probing)
                {
                    window->covered = _covers_disc(*window, center, vertex_radius * cosf(PI / (float32_t)segment_count));
                    if (!window->covered)
                    {
                        return;
                    }
                }
                else if (_disc_misses(*window, center, vertex_radius * window->stretch))
                {
                    return;
                }
            }
            // Decreasing angle, so the ring comes out negative like every other piece.
            move_to(outline, {center.x + vertex_radius, center.y});
            for (uint32_t index = 1; index < segment_count; ++index)
            {
                float32_t angle = -2.0f * PI * (float32_t)index / (float32_t)segment_count;
                line_to(outline, {center.x + vertex_radius * cosf(angle), center.y + vertex_radius * sinf(angle)});
            }
            close(outline);
        }

        static void _emit_segment(path_t *outline, vector2_t from, vector2_t to, float32_t half_width, _window_t *window)
        {
            vector2_t direction = to - from;
            float32_t length = sqrtf(direction.x * direction.x + direction.y * direction.y);
            if (length <= 0.0f)
            {
                return;
            }
            vector2_t normal = {-direction.y / length * half_width, direction.x / length * half_width};
            vector2_t quad[4] = {from + normal, to + normal, to - normal, from - normal};
            _emit_piece(outline, window, quad, 4);
        }

        static void _emit_join(path_t *outline, vector2_t vertex, vector2_t incoming, vector2_t outgoing,
                               float32_t half_width, const stroke_t &stroke, float32_t tolerance, _window_t *window)
        {
            if (stroke.join == join_t::round)
            {
                _emit_disc(outline, vertex, half_width, tolerance, window);
                return;
            }
            // Which side the turn opens on decides which pair of offset points the wedge
            // spans; the inner side is already covered by the two segment quads.
            float32_t cross = incoming.x * outgoing.y - incoming.y * outgoing.x;
            if (fabsf(cross) < 1e-9f)
            {
                return; // straight through, or a full reversal, where a wedge has no area
            }
            float32_t side = cross > 0.0f ? -1.0f : 1.0f;
            vector2_t incoming_normal = {-incoming.y * side * half_width, incoming.x * side * half_width};
            vector2_t outgoing_normal = {-outgoing.y * side * half_width, outgoing.x * side * half_width};
            vector2_t from = vertex + incoming_normal;
            vector2_t to = vertex + outgoing_normal;

            if (stroke.join == join_t::miter)
            {
                // The miter runs along the bisector; its length over the half width is what
                // the limit is measured in, and SVG falls back to a bevel past it.
                vector2_t bisector = {incoming_normal.x + outgoing_normal.x, incoming_normal.y + outgoing_normal.y};
                float32_t bisector_length = sqrtf(bisector.x * bisector.x + bisector.y * bisector.y);
                if (bisector_length > 1e-9f)
                {
                    float32_t cosine_half = bisector_length / (2.0f * half_width);
                    if (cosine_half > 1e-6f)
                    {
                        float32_t miter_ratio = 1.0f / cosine_half;
                        float32_t limit = stroke.miter_limit > 0.0f ? stroke.miter_limit : _MITER_LIMIT_DEFAULT;
                        if (miter_ratio <= limit)
                        {
                            vector2_t tip = vertex + bisector * (half_width * miter_ratio / bisector_length);
                            vector2_t wedge[4] = {vertex, from, tip, to};
                            _emit_piece(outline, window, wedge, 4);
                            return;
                        }
                    }
                }
            }
            vector2_t wedge[3] = {vertex, from, to};
            _emit_piece(outline, window, wedge, 3);
        }

        static void _emit_cap(path_t *outline, vector2_t point, vector2_t direction, float32_t half_width,
                              cap_t cap, float32_t tolerance, _window_t *window)
        {
            if (cap == cap_t::round)
            {
                _emit_disc(outline, point, half_width, tolerance, window);
                return;
            }
            if (cap != cap_t::square)
            {
                return;
            }
            vector2_t normal = {-direction.y * half_width, direction.x * half_width};
            vector2_t extension = direction * half_width;
            vector2_t quad[4] = {point + normal, point + normal + extension, point - normal + extension, point - normal};
            _emit_piece(outline, window, quad, 4);
        }

        static void _stroke_polyline(path_t *outline, const vector2_t *points, uint32_t count, bool closed,
                                     const stroke_t &stroke, float32_t half_width, float32_t tolerance, _window_t *window)
        {
            if (count == 0)
            {
                return;
            }
            if (count == 1)
            {
                // SVG renders a zero-length subpath as a dot under a round or square cap and
                // as nothing at all under a butt cap.
                if (stroke.cap == cap_t::round)
                {
                    _emit_disc(outline, points[0], half_width, tolerance, window);
                }
                else if (stroke.cap == cap_t::square)
                {
                    vector2_t quad[4] = {{points[0].x - half_width, points[0].y - half_width},
                                         {points[0].x + half_width, points[0].y - half_width},
                                         {points[0].x + half_width, points[0].y + half_width},
                                         {points[0].x - half_width, points[0].y + half_width}};
                    _emit_piece(outline, window, quad, 4);
                }
                return;
            }

            uint32_t segment_count = closed ? count : count - 1;
            for (uint32_t index = 0; index < segment_count; ++index)
            {
                _emit_segment(outline, points[index], points[(index + 1) % count], half_width, window);
            }

            // A join at every vertex two segments meet at: the interior ones always, and the
            // first one as well when the subpath is closed.
            uint32_t first_join = closed ? 0 : 1;
            uint32_t last_join = closed ? count : count - 1;
            for (uint32_t index = first_join; index < last_join; ++index)
            {
                vector2_t previous = points[(index + count - 1) % count];
                vector2_t vertex = points[index];
                vector2_t next = points[(index + 1) % count];
                vector2_t incoming = vertex - previous;
                vector2_t outgoing = next - vertex;
                float32_t incoming_length = sqrtf(incoming.x * incoming.x + incoming.y * incoming.y);
                float32_t outgoing_length = sqrtf(outgoing.x * outgoing.x + outgoing.y * outgoing.y);
                if (incoming_length <= 0.0f || outgoing_length <= 0.0f)
                {
                    continue;
                }
                incoming = incoming / incoming_length;
                outgoing = outgoing / outgoing_length;
                _emit_join(outline, vertex, incoming, outgoing, half_width, stroke, tolerance, window);
            }

            if (!closed)
            {
                vector2_t start_direction = points[0] - points[1];
                float32_t start_length = sqrtf(start_direction.x * start_direction.x + start_direction.y * start_direction.y);
                if (start_length > 0.0f)
                {
                    _emit_cap(outline, points[0], start_direction / start_length, half_width, stroke.cap, tolerance, window);
                }
                vector2_t end_direction = points[count - 1] - points[count - 2];
                float32_t end_length = sqrtf(end_direction.x * end_direction.x + end_direction.y * end_direction.y);
                if (end_length > 0.0f)
                {
                    _emit_cap(outline, points[count - 1], end_direction / end_length, half_width, stroke.cap, tolerance, window);
                }
            }
        }

        // What the stroker draws beyond its centre line at most, in the path's units: a segment's quad and
        // a bevel half the width; a disc - a round join, a round cap, a round dot - its polygon's vertex radius, at most
        // 2 / (1 + cos(pi / DISC_SEGMENTS_MINIMUM)) of half the width; a square cap's or a square dot's corner half the
        // width times sqrt 2; a miter half the width times its limit (past the limit, a bevel).
        static float32_t _stroke_reach(const stroke_t &stroke, float32_t half_width)
        {
            float32_t factor = 1.0f;
            if (stroke.join == join_t::round || stroke.cap == cap_t::round)
            {
                factor = maximum(factor, 2.0f / (1.0f + cosf(PI / (float32_t)DISC_SEGMENTS_MINIMUM)));
            }
            if (stroke.cap == cap_t::square)
            {
                factor = maximum(factor, sqrtf(2.0f));
            }
            if (stroke.join == join_t::miter)
            {
                factor = maximum(factor, stroke.miter_limit > 0.0f ? stroke.miter_limit : _MITER_LIMIT_DEFAULT); // _emit_join's own limit
            }
            return half_width * factor;
        }

        // The outline, made only where `window` (may be null: all of it) can see it - the stroke's flattening and its
        // pieces both tested.
        static void _stroke_outline(path_t *outline, const path_t &path, const stroke_t &stroke, float32_t tolerance, _window_t *window)
        {
            PYCO_ASSERT(outline);
            float32_t width = stroke.width > 0.0f ? stroke.width : 1.0f;
            float32_t half_width = width * 0.5f;
            if (tolerance <= 0.0f)
            {
                tolerance = _TOLERANCE_PIXELS;
            }
            if (window)
            {
                window->reach = _stroke_reach(stroke, half_width) * window->stretch;
            }
            uint32_t first_point = outline->points.length;

            // The outline's own allocator, not allocator_temporary(): a caller who hands
            // stroke() a scratch allocator gets it used all the way down, and the call works
            // on a thread that has no temporary arena.
            allocator_t *scratch = outline->commands.allocator;
            list_t<vector2_t> points = {};
            list_t<_subpath_t> subpaths = {};
            list_init(&points, scratch, 256);
            list_init(&subpaths, scratch, 16);
            if (path.refused || !_flatten(&points, &subpaths, path, transform_identity(), tolerance, window))
            {
                outline->refused = true; // a stroke of a short path, or one flattened short, is no stroke of it
                list_free(&points);
                list_free(&subpaths);
                return;
            }

            // a first pass asking each piece whether it holds the window (`_emit_piece`), then, where none does, the pieces
            uint32_t passes = window && window->cull ? 2 : 1;
            for (uint32_t pass = 0; pass < passes && !(window && window->covered); ++pass)
            {
                if (window)
                {
                    window->probing = pass + 1 < passes;
                }
                for (uint32_t index = 0; index < subpaths.length; ++index)
                {
                    const _subpath_t &subpath = subpaths.data[index];
                    _stroke_polyline(outline, &points.data[subpath.first], subpath.count, subpath.closed, stroke, half_width, tolerance, window);
                }
            }
            list_free(&points);
            list_free(&subpaths);
            if (window && window->counts)
            {
                window->counts->emitted += outline->points.length - first_point;
            }
        }

        void stroke_to_path(path_t *outline, const path_t &path, const stroke_t &stroke, float32_t tolerance)
        {
            _stroke_outline(outline, path, stroke, tolerance, nullptr);
        }

        // ============================================================================
        // rasterising
        // ============================================================================

        bool mask_init(mask_t *mask, allocator_t *allocator, uint32_t width, uint32_t height)
        {
            PYCO_ASSERT(mask);
            *mask = {};
            if (width == 0 || height == 0)
            {
                set_error("shapes::mask_init: size must not be zero (%u x %u)", width, height);
                return false;
            }
            if (!allocator)
            {
                allocator = allocator_default();
            }
            size_t size = (size_t)width * (size_t)height;
            mask->coverage = (uint8_t *)allocate(allocator, size, DEFAULT_ALIGNMENT);
            if (!mask->coverage)
            {
                set_error("shapes::mask_init: out of memory for %u x %u", width, height);
                return false;
            }
            memset(mask->coverage, 0, size);
            mask->width = width;
            mask->height = height;
            mask->allocator = allocator;
            return true;
        }

        void mask_clear(mask_t *mask)
        {
            PYCO_ASSERT(mask);
            if (mask->coverage)
            {
                memset(mask->coverage, 0, (size_t)mask->width * (size_t)mask->height);
            }
        }

        void mask_free(mask_t *mask)
        {
            PYCO_ASSERT(mask);
            if (mask->coverage)
            {
                free(mask->allocator, mask->coverage, (size_t)mask->width * (size_t)mask->height);
            }
            *mask = {};
        }

        struct _edge_t
        {
            float32_t x;         // where the edge crosses y_minimum
            float32_t x_step;    // dx per unit y
            float32_t y_minimum; //
            float32_t y_maximum; //
            int32_t direction;   // +1 downwards, -1 upwards: the winding this edge carries
        };

        struct _crossing_t
        {
            float32_t x;
            int32_t direction;
        };

        static void _add_edge(list_t<_edge_t> *edges, vector2_t from, vector2_t to) // into room had (_edges_from_path)
        {
            if (from.y == to.y)
            {
                return; // horizontal edges cross no scanline
            }
            _edge_t edge = {};
            if (from.y < to.y)
            {
                edge.direction = 1;
            }
            else
            {
                edge.direction = -1;
                vector2_t swap = from;
                from = to;
                to = swap;
            }
            edge.y_minimum = from.y;
            edge.y_maximum = to.y;
            edge.x = from.x;
            edge.x_step = (to.x - from.x) / (to.y - from.y);
            list_push_reserved(edges) = edge;
        }

        static void _accumulate_span(float32_t *row, uint32_t width, float32_t from, float32_t to, float32_t weight)
        {
            if (from < 0.0f)
            {
                from = 0.0f;
            }
            if (to > (float32_t)width)
            {
                to = (float32_t)width;
            }
            if (to <= from)
            {
                return;
            }
            // The columns through the pixel boundary: an end that is no number passes every test above, and
            // is no span. `width` is at least 1 here: a width of 0 made `to` 0, and `to <= from` returned.
            int64_t first_column = 0;
            int64_t last_column = 0;
            if (!float_to_integer((float64_t)from, 0, (int64_t)width - 1, &first_column) || !float_to_integer((float64_t)to, 0, (int64_t)width - 1, &last_column))
            {
                return;
            }
            uint32_t first = (uint32_t)first_column;
            uint32_t last = (uint32_t)last_column;
            if (first == last)
            {
                row[first] += (to - from) * weight;
                return;
            }
            row[first] += ((float32_t)(first + 1) - from) * weight;
            for (uint32_t column = first + 1; column < last; ++column)
            {
                row[column] += weight;
            }
            row[last] += (to - (float32_t)last) * weight;
        }

        // The shared back end of fill() and stroke(): edges to coverage. Everything above
        // has already flattened and transformed; this only ever sees line segments.
        static bool _rasterize_edges(mask_t *mask, list_t<_edge_t> *edges, fill_rule_t rule, allocator_t *scratch)
        {
            if (edges->length == 0)
            {
                return true;
            }

            // Edges bucketed by the pixel row they start in, as a linked list per row, so a
            // scanline only ever touches the edges that reach it.
            list_t<int32_t> row_heads = {};
            list_t<int32_t> next_edge = {};
            list_t<uint32_t> active = {};
            list_t<_crossing_t> crossings = {};
            list_t<float32_t> row = {};
            list_init(&row_heads, scratch);
            list_init(&next_edge, scratch);
            list_init(&active, scratch);
            list_init(&crossings, scratch);
            list_init(&row, scratch);
            // **Every room had before the first write**, each by its one ask - no hint before it,
            // which would be a second try at the same room and leave this one a branch no refusal reaches. Refused,
            // false, the mask as it was. `active` and `crossings` are had to `edges->length`: each edge enters `active`
            // once, at the row it starts in, and a sub-scanline's crossings are cleared before it and at most one an
            // active edge, so neither ever grows past the edges.
            if (!list_resize(&row_heads, mask->height) || !list_resize(&next_edge, edges->length) || !list_resize(&row, mask->width) || !list_reserve(&active, edges->length) ||
                !list_reserve(&crossings, edges->length))
            {
                list_free(&row_heads);
                list_free(&next_edge);
                list_free(&active);
                list_free(&crossings);
                list_free(&row);
                set_error("shapes: the room to rasterise %u edge(s) into %u x %u was refused: the mask is as it was", edges->length, mask->width, mask->height);
                return false;
            }
            for (uint32_t index = 0; index < mask->height; ++index)
            {
                row_heads.data[index] = -1;
            }

            uint32_t first_row = mask->height;
            uint32_t last_row = 0;
            for (uint32_t index = 0; index < edges->length; ++index)
            {
                const _edge_t &edge = edges->data[index];
                if (edge.y_maximum <= 0.0f || edge.y_minimum >= (float32_t)mask->height)
                {
                    next_edge.data[index] = -1;
                    continue;
                }
                // The edge's rows through the pixel boundary, both before it is put in a row's list: a y past
                // 2^31 is the mask's edge, and an edge whose y is no number crosses no row - skipped as one outside the mask
                // is, since the scanline's own test (`sample_y < y_minimum`) is false for a NaN and would let it through.
                int64_t start_pixel = 0;
                int64_t end_pixel = 0;
                if (!float_to_integer(floor((float64_t)edge.y_minimum), 0, (int64_t)mask->height, &start_pixel) || !float_to_integer(ceil((float64_t)edge.y_maximum), 0, (int64_t)mask->height, &end_pixel) ||
                    start_pixel >= (int64_t)mask->height)
                {
                    next_edge.data[index] = -1;
                    continue;
                }
                int32_t start_row = (int32_t)start_pixel;
                next_edge.data[index] = row_heads.data[start_row];
                row_heads.data[start_row] = (int32_t)index;
                if ((uint32_t)start_row < first_row)
                {
                    first_row = (uint32_t)start_row;
                }
                int32_t end_row = (int32_t)end_pixel;
                if (end_row > 0 && (uint32_t)(end_row - 1) > last_row)
                {
                    last_row = (uint32_t)(end_row - 1);
                }
            }
            bool clipped_away = first_row > last_row;

            const float32_t weight = 1.0f / (float32_t)_SUBSAMPLES;
            for (uint32_t pixel_row = first_row; !clipped_away && pixel_row <= last_row; ++pixel_row)
            {
                for (int32_t index = row_heads.data[pixel_row]; index >= 0; index = next_edge.data[index])
                {
                    list_push_reserved(&active) = (uint32_t)index;
                }
                if (active.length == 0)
                {
                    continue;
                }
                memset(row.data, 0, (size_t)mask->width * sizeof(float32_t));

                for (uint32_t subsample = 0; subsample < _SUBSAMPLES; ++subsample)
                {
                    float32_t sample_y = (float32_t)pixel_row + ((float32_t)subsample + 0.5f) * weight;
                    list_clear(&crossings);
                    for (uint32_t slot = 0; slot < active.length; ++slot)
                    {
                        const _edge_t &edge = edges->data[active.data[slot]];
                        if (sample_y < edge.y_minimum || sample_y >= edge.y_maximum)
                        {
                            continue;
                        }
                        _crossing_t crossing = {edge.x + (sample_y - edge.y_minimum) * edge.x_step, edge.direction};
                        // Insertion sort: a scanline of an icon crosses a handful of edges,
                        // and they arrive nearly in order from one sub-scanline to the next.
                        uint32_t position = crossings.length;
                        list_push_reserved(&crossings) = crossing;
                        while (position > 0 && crossings.data[position - 1].x > crossing.x)
                        {
                            crossings.data[position] = crossings.data[position - 1];
                            position--;
                        }
                        crossings.data[position] = crossing;
                    }
                    if (crossings.length < 2)
                    {
                        continue;
                    }

                    if (rule == fill_rule_t::nonzero)
                    {
                        int32_t winding = 0;
                        float32_t span_start = 0.0f;
                        for (uint32_t index = 0; index < crossings.length; ++index)
                        {
                            int32_t previous = winding;
                            winding += crossings.data[index].direction;
                            if (previous == 0 && winding != 0)
                            {
                                span_start = crossings.data[index].x;
                            }
                            else if (previous != 0 && winding == 0)
                            {
                                _accumulate_span(row.data, mask->width, span_start, crossings.data[index].x, weight);
                            }
                        }
                    }
                    else
                    {
                        for (uint32_t index = 0; index + 1 < crossings.length; index += 2)
                        {
                            _accumulate_span(row.data, mask->width, crossings.data[index].x, crossings.data[index + 1].x, weight);
                        }
                    }
                }

                uint8_t *destination = &mask->coverage[(size_t)pixel_row * mask->width];
                for (uint32_t column = 0; column < mask->width; ++column)
                {
                    float32_t coverage = row.data[column];
                    if (coverage <= 0.0f)
                    {
                        continue;
                    }
                    int64_t covered = 0; // through the pixel boundary: a coverage that is no number covers nothing
                    if (!float_to_integer((float64_t)(coverage * 255.0f + 0.5f), 0, 255, &covered))
                    {
                        continue;
                    }
                    uint8_t value = (uint8_t)covered;
                    if (value > destination[column])
                    {
                        destination[column] = value;
                    }
                }

                // Retire the edges that do not reach the next row.
                float32_t next_top = (float32_t)(pixel_row + 1);
                uint32_t kept = 0;
                for (uint32_t slot = 0; slot < active.length; ++slot)
                {
                    if (edges->data[active.data[slot]].y_maximum > next_top)
                    {
                        active.data[kept++] = active.data[slot];
                    }
                }
                active.length = kept;
            }

            // Freed rather than left to the arena, so `scratch` may be any allocator: on
            // allocator_temporary() these are no-ops, on a real one they are the difference
            // between a working call and a leak.
            list_free(&row_heads);
            list_free(&next_edge);
            list_free(&active);
            list_free(&crossings);
            list_free(&row);
            return true;
        }

        // **Every edge's room had first**: a subpath of n points makes at most n edges, so the
        // flattened points' count bounds them. False on a refusal - the path's own, its flattening's or the edges' - so
        // a coverage is never drawn from a path with an edge dropped.
        static bool _edges_from_path(list_t<_edge_t> *edges, const path_t &path, const transform_t &transform,
                                     float32_t tolerance, allocator_t *scratch, const _window_t *window)
        {
            if (path.refused)
            {
                return false;
            }
            list_t<vector2_t> points = {};
            list_t<_subpath_t> subpaths = {};
            list_init(&points, scratch, 256);
            list_init(&subpaths, scratch, 16);
            if (!_flatten(&points, &subpaths, path, transform, tolerance, window) || !list_reserve_more(edges, points.length))
            {
                list_free(&points);
                list_free(&subpaths);
                return false;
            }
            for (uint32_t index = 0; index < subpaths.length; ++index)
            {
                const _subpath_t &subpath = subpaths.data[index];
                if (subpath.count < 2)
                {
                    continue;
                }
                const vector2_t *subpath_points = &points.data[subpath.first];
                for (uint32_t point_index = 0; point_index + 1 < subpath.count; ++point_index)
                {
                    _add_edge(edges, subpath_points[point_index], subpath_points[point_index + 1]);
                }
                // Filling always closes: an unclosed subpath is filled as if it were closed,
                // which is what SVG asks for and what makes the winding well defined.
                _add_edge(edges, subpath_points[subpath.count - 1], subpath_points[0]);
            }
            list_free(&points);
            list_free(&subpaths);
            return true;
        }

        bool fill(mask_t *mask, const path_t &path, const transform_t &transform, fill_rule_t rule, allocator_t *scratch)
        {
            return _fill_window(mask, path, transform, rule, scratch, nullptr, true);
        }

        bool _fill_window(mask_t *mask, const path_t &path, const transform_t &transform, fill_rule_t rule, allocator_t *scratch, _shape_counts_t *counts, bool cull)
        {
            PYCO_ASSERT(mask);
            if (!mask->coverage)
            {
                set_error("shapes::fill: mask has no storage");
                return false;
            }
            if (!scratch)
            {
                scratch = allocator_temporary();
            }
            float32_t magnitude = transform_magnitude(transform);
            float32_t tolerance = magnitude > 1e-6f ? _TOLERANCE_PIXELS / magnitude : _TOLERANCE_PIXELS;
            list_t<_edge_t> edges = {};
            list_init(&edges, scratch, 256);
            _window_t window = _window_of(*mask, transform_identity(), counts, cull); // the points are the mask's once flattened
            if (!_edges_from_path(&edges, path, transform, tolerance, scratch, &window))
            {
                list_free(&edges);
                set_error("shapes::fill: %s: the mask is as it was", path.refused ? "the path was refused a room" : "the room to flatten the path was refused");
                return false;
            }
            bool result = _rasterize_edges(mask, &edges, rule, scratch);
            list_free(&edges);
            return result;
        }

        bool stroke(mask_t *mask, const path_t &path, const transform_t &transform, const stroke_t &style, allocator_t *scratch)
        {
            return _stroke_window(mask, path, transform, style, scratch, nullptr, true);
        }

        bool _stroke_window(mask_t *mask, const path_t &path, const transform_t &transform, const stroke_t &style, allocator_t *scratch, _shape_counts_t *counts, bool cull)
        {
            PYCO_ASSERT(mask);
            if (!mask->coverage)
            {
                set_error("shapes::stroke: mask has no storage");
                return false;
            }
            if (!scratch)
            {
                scratch = allocator_temporary();
            }
            // The outline is built in the path's own units and transformed on the way into
            // the mask, so the stroke width follows the transform like the geometry does.
            float32_t magnitude = transform_magnitude(transform);
            float32_t tolerance = magnitude > 1e-6f ? _TOLERANCE_PIXELS / magnitude : _TOLERANCE_PIXELS;
            path_t outline = {};
            path_init(&outline, scratch);
            _window_t window = _window_of(*mask, transform, counts, cull); // the stroker's points are the path's
            _stroke_outline(&outline, path, style, tolerance, &window);
            list_t<_edge_t> edges = {};
            list_init(&edges, scratch, 256);
            _window_t outline_window = _window_of(*mask, transform_identity(), counts, cull);
            if (!_edges_from_path(&edges, outline, transform, tolerance, scratch, &outline_window))
            {
                list_free(&edges);
                path_free(&outline);
                set_error("shapes::stroke: the room to stroke the path was refused: the mask is as it was");
                return false;
            }
            bool result = _rasterize_edges(mask, &edges, fill_rule_t::nonzero, scratch);
            list_free(&edges);
            path_free(&outline);
            return result;
        }

        // ============================================================================
        // figures
        // ============================================================================

        void figure_init(figure_t *figure, allocator_t *allocator)
        {
            PYCO_ASSERT(figure);
            *figure = {};
            figure->allocator = allocator ? allocator : allocator_default();
            list_init(&figure->paths, figure->allocator);
            list_init(&figure->path_paints, figure->allocator);
            list_init(&figure->paints, figure->allocator);
        }

        void figure_free(figure_t *figure)
        {
            PYCO_ASSERT(figure);
            for (uint32_t index = 0; index < figure->paths.length; ++index)
            {
                path_free(&figure->paths.data[index]);
            }
            list_free(&figure->paths);
            list_free(&figure->path_paints);
            list_free(&figure->paints);
            allocator_t *allocator = figure->allocator;
            *figure = {};
            figure->allocator = allocator;
        }

        void figure_clear(figure_t *figure)
        {
            PYCO_ASSERT(figure);
            for (uint32_t index = 0; index < figure->paths.length; ++index)
            {
                path_free(&figure->paths.data[index]);
            }
            list_clear(&figure->paths);
            list_clear(&figure->path_paints);
            list_clear(&figure->paints);
            figure->size = {};
        }

        static bool _paint_equals(const paint_t &first, const paint_t &second)
        {
            return first.kind == second.kind && first.rule == second.rule &&
                   first.stroke.width == second.stroke.width && first.stroke.cap == second.stroke.cap &&
                   first.stroke.join == second.stroke.join && first.stroke.miter_limit == second.stroke.miter_limit &&
                   first.current_color == second.current_color &&
                   first.color.r == second.color.r && first.color.g == second.color.g &&
                   first.color.b == second.color.b && first.color.a == second.color.a;
        }

        path_t *figure_add(figure_t *figure, const paint_t &paint)
        {
            PYCO_ASSERT(figure);
            if (!figure->allocator)
            {
                figure_init(figure, allocator_default());
            }
            uint32_t paint_index = figure->paints.length;
            for (uint32_t index = 0; index < figure->paints.length; ++index)
            {
                if (_paint_equals(figure->paints.data[index], paint))
                {
                    paint_index = index;
                    break;
                }
            }
            if (paint_index == figure->paints.length && figure->paints.length >= MAXIMUM_FIGURE_PAINTS)
            {
                set_error("shapes::figure_add: a figure holds at most %u paints", MAXIMUM_FIGURE_PAINTS);
                return nullptr;
            }
            // the three lists' room had first: a path and its paint in step, or nothing
            if (!list_reserve_more(&figure->paints, 1) || !list_reserve_more(&figure->path_paints, 1) || !list_reserve_more(&figure->paths, 1))
            {
                set_error("shapes::figure_add: the room for a path was refused: nothing is added");
                return nullptr;
            }
            if (paint_index == figure->paints.length)
            {
                list_push_reserved(&figure->paints) = paint;
            }
            list_push_reserved(&figure->path_paints) = (uint8_t)paint_index;
            path_t *path = &list_push_reserved(&figure->paths);
            path_init(path, figure->allocator);
            return path;
        }

        transform_t fit(const figure_t &figure, uint32_t width, uint32_t height)
        {
            if (figure.size.x <= 0.0f || figure.size.y <= 0.0f)
            {
                return transform_identity();
            }
            float32_t scale_x = (float32_t)width / figure.size.x;
            float32_t scale_y = (float32_t)height / figure.size.y;
            float32_t scale = scale_x < scale_y ? scale_x : scale_y;
            vector2_t offset = {((float32_t)width - figure.size.x * scale) * 0.5f,
                                ((float32_t)height - figure.size.y * scale) * 0.5f};
            return transform_multiply(transform_scale({scale, scale}), transform_translate(offset));
        }

        // The paint path `index` of a figure is drawn in, or null - with set_error, `caller` named -
        // for one naming a paint the figure does not have.
        static const paint_t *_path_paint(const figure_t &figure, uint32_t index, const char *caller)
        {
            uint8_t paint_index = index < figure.path_paints.length ? figure.path_paints.data[index] : 0;
            if (paint_index >= figure.paints.length)
            {
                set_error("shapes::%s: path %u names paint %u of %u", caller, index, paint_index, figure.paints.length);
                return nullptr;
            }
            return &figure.paints.data[paint_index];
        }

        // One path of a figure into a mask, filled or stroked as its paint says.
        static bool _cover_path(mask_t *mask, const figure_t &figure, uint32_t index, const paint_t &paint, const transform_t &transform, allocator_t *scratch, _shape_counts_t *counts,
                                bool cull)
        {
            return paint.kind == paint_kind_t::stroke
                       ? _stroke_window(mask, figure.paths.data[index], transform, paint.stroke, scratch, counts, cull)
                       : _fill_window(mask, figure.paths.data[index], transform, paint.rule, scratch, counts, cull);
        }

        bool rasterize(mask_t *mask, const figure_t &figure, const transform_t &transform, allocator_t *scratch)
        {
            return _rasterize_window(mask, figure, transform, scratch, nullptr, true);
        }

        bool _rasterize_window(mask_t *mask, const figure_t &figure, const transform_t &transform, allocator_t *scratch, _shape_counts_t *counts, bool cull)
        {
            PYCO_ASSERT(mask);
            if (!scratch)
            {
                scratch = allocator_temporary();
            }
            for (uint32_t index = 0; index < figure.paths.length; ++index)
            {
                const paint_t *paint = _path_paint(figure, index, "rasterize");
                if (!paint || !_cover_path(mask, figure, index, *paint, transform, scratch, counts, cull))
                {
                    return false;
                }
            }
            return true;
        }

        // ============================================================================
        // the baked format
        // ============================================================================
        // Little-endian throughout and written byte at a time, so a header baked on one
        // machine decodes on any other. Counts are varints because a figure holds anything
        // from one path to hundreds and a fixed width would either overflow or waste more
        // than the geometry costs across a set of thousands.

        // The writers write into the room `encode` had first: past it, `list_push_reserved`
        // stops.
        static void _write_uint8(list_t<uint8_t> *bytes, uint8_t value)
        {
            list_push_reserved(bytes) = value;
        }

        static void _write_uint16(list_t<uint8_t> *bytes, uint16_t value)
        {
            list_push_reserved(bytes) = (uint8_t)(value & 0xFF);
            list_push_reserved(bytes) = (uint8_t)(value >> 8);
        }

        static void _write_uint32(list_t<uint8_t> *bytes, uint32_t value)
        {
            list_push_reserved(bytes) = (uint8_t)(value & 0xFF);
            list_push_reserved(bytes) = (uint8_t)((value >> 8) & 0xFF);
            list_push_reserved(bytes) = (uint8_t)((value >> 16) & 0xFF);
            list_push_reserved(bytes) = (uint8_t)((value >> 24) & 0xFF);
        }

        static void _write_float(list_t<uint8_t> *bytes, float32_t value)
        {
            uint32_t pattern = 0;
            memcpy(&pattern, &value, sizeof(pattern));
            _write_uint32(bytes, pattern);
        }

        static void _write_varint(list_t<uint8_t> *bytes, uint32_t value)
        {
            while (value >= 0x80)
            {
                list_push_reserved(bytes) = (uint8_t)(value | 0x80);
                value >>= 7;
            }
            list_push_reserved(bytes) = (uint8_t)value;
        }

        struct _reader_t
        {
            const uint8_t *bytes;
            size_t size;
            size_t offset;
            bool failed;
        };

        static uint8_t _read_uint8(_reader_t *reader)
        {
            if (reader->offset + 1 > reader->size)
            {
                reader->failed = true;
                return 0;
            }
            return reader->bytes[reader->offset++];
        }

        static uint16_t _read_uint16(_reader_t *reader)
        {
            uint16_t low = _read_uint8(reader);
            uint16_t high = _read_uint8(reader);
            return (uint16_t)(low | (high << 8));
        }

        static uint32_t _read_uint32(_reader_t *reader)
        {
            uint32_t byte0 = _read_uint8(reader);
            uint32_t byte1 = _read_uint8(reader);
            uint32_t byte2 = _read_uint8(reader);
            uint32_t byte3 = _read_uint8(reader);
            return byte0 | (byte1 << 8) | (byte2 << 16) | (byte3 << 24);
        }

        static float32_t _read_float(_reader_t *reader)
        {
            uint32_t pattern = _read_uint32(reader);
            float32_t value = 0.0f;
            memcpy(&value, &pattern, sizeof(value));
            return value;
        }

        static uint32_t _read_varint(_reader_t *reader)
        {
            uint32_t value = 0;
            uint32_t shift = 0;
            for (uint32_t index = 0; index < 5; ++index)
            {
                uint8_t byte = _read_uint8(reader);
                if (reader->failed)
                {
                    return 0;
                }
                value |= (uint32_t)(byte & 0x7F) << shift;
                if ((byte & 0x80) == 0)
                {
                    return value;
                }
                shift += 7;
            }
            reader->failed = true;
            return 0;
        }

        // Coordinates go to 16-bit over a scale picked from the figure itself, so precision
        // follows the source's units instead of assuming a 24-unit icon box: a 24-unit
        // figure resolves to under a thousandth of a unit, a 1000-unit one to a fortieth.
        constexpr float32_t _FIXED_RANGE = 32000.0f;

        bool encode(list_t<uint8_t> *bytes, const figure_t &figure)
        {
            PYCO_ASSERT(bytes);
            if (figure.paths.length != figure.path_paints.length)
            {
                set_error("shapes::encode: %u paths but %u paint indices", figure.paths.length, figure.path_paints.length);
                return false;
            }
            if (figure.paints.length > MAXIMUM_FIGURE_PAINTS)
            {
                set_error("shapes::encode: %u paints, at most %u fit the one-byte index", figure.paints.length, MAXIMUM_FIGURE_PAINTS);
                return false;
            }

            float32_t largest = 0.0f;
            for (uint32_t index = 0; index < figure.paths.length; ++index)
            {
                const path_t &path = figure.paths.data[index];
                for (uint32_t point_index = 0; point_index < path.points.length; ++point_index)
                {
                    // **A point that is no number is no figure**: refused whole, before a byte is written. An
                    // infinity with it - it would make the scale infinite and every point 0.
                    if (!isfinite(path.points.data[point_index].x) || !isfinite(path.points.data[point_index].y))
                    {
                        set_error("shapes::encode: path %u's point %u is not a finite number: nothing is written", index, point_index);
                        return false;
                    }
                    float32_t x = fabsf(path.points.data[point_index].x);
                    float32_t y = fabsf(path.points.data[point_index].y);
                    if (x > largest)
                    {
                        largest = x;
                    }
                    if (y > largest)
                    {
                        largest = y;
                    }
                }
            }
            float32_t scale = largest > 0.0f ? largest / _FIXED_RANGE : 1.0f;

            // **Its whole room had before the first byte**: a bound of what it writes - a varint
            // is at most five bytes - so no write below is refused, and `bytes` is never left holding a figure cut
            // short. A path that met a refusal while it was built is short of what was asked, and is refused too. The
            // bound's terms follow the writes below one for one: a change to what is written changes its term here. The
            // version, the size and the scale, the paints' count; each paint's five bytes and six floats; the paths'
            // count.
            size_t bound = 1 + 3 * 4 + 5 + (size_t)figure.paints.length * (5 + 6 * 4) + 5;
            for (uint32_t index = 0; index < figure.paths.length; ++index)
            {
                const path_t &path = figure.paths.data[index];
                if (path.refused)
                {
                    set_error("shapes::encode: path %u was refused a room while it was built: nothing is written", index);
                    return false;
                }
                // Its paint, its two counts, a byte a command and two 16-bit coordinates a point.
                bound += 1 + 5 + 5 + path.commands.length + (size_t)path.points.length * 4;
            }
            // A list's length is 32 bits: a bound past what is left of them is refused, never clamped into a room short
            // of it.
            if (bound > (size_t)UINT32_MAX - bytes->length || !list_reserve_more(bytes, (uint32_t)bound))
            {
                set_error("shapes::encode: the room for %zu byte(s) was refused: nothing is written", bound);
                return false;
            }

            _write_uint8(bytes, FIGURE_FORMAT_VERSION);
            _write_float(bytes, figure.size.x);
            _write_float(bytes, figure.size.y);
            _write_float(bytes, scale);
            _write_varint(bytes, figure.paints.length);
            for (uint32_t index = 0; index < figure.paints.length; ++index)
            {
                const paint_t &paint = figure.paints.data[index];
                _write_uint8(bytes, (uint8_t)paint.kind);
                _write_uint8(bytes, (uint8_t)paint.rule);
                _write_uint8(bytes, (uint8_t)paint.stroke.cap);
                _write_uint8(bytes, (uint8_t)paint.stroke.join);
                _write_uint8(bytes, paint.current_color ? 1 : 0);
                _write_float(bytes, paint.stroke.width);
                _write_float(bytes, paint.stroke.miter_limit);
                _write_float(bytes, paint.color.r);
                _write_float(bytes, paint.color.g);
                _write_float(bytes, paint.color.b);
                _write_float(bytes, paint.color.a);
            }
            _write_varint(bytes, figure.paths.length);
            for (uint32_t index = 0; index < figure.paths.length; ++index)
            {
                const path_t &path = figure.paths.data[index];
                _write_uint8(bytes, figure.path_paints.data[index]);
                _write_varint(bytes, path.commands.length);
                _write_varint(bytes, path.points.length);
                for (uint32_t command_index = 0; command_index < path.commands.length; ++command_index)
                {
                    _write_uint8(bytes, path.commands.data[command_index]);
                }
                for (uint32_t point_index = 0; point_index < path.points.length; ++point_index)
                {
                    vector2_t point = path.points.data[point_index];
                    float32_t raw_x = point.x / scale;
                    float32_t raw_y = point.y / scale;
                    // Rounded half away from zero and held to the 16-bit range, through the pixel boundary;
                    // every point is finite here, refused above.
                    int64_t fixed_x = 0;
                    int64_t fixed_y = 0;
                    float_to_integer((float64_t)(raw_x < 0.0f ? raw_x - 0.5f : raw_x + 0.5f), -32767, 32767, &fixed_x);
                    float_to_integer((float64_t)(raw_y < 0.0f ? raw_y - 0.5f : raw_y + 0.5f), -32767, 32767, &fixed_y);
                    _write_uint16(bytes, (uint16_t)(int16_t)fixed_x);
                    _write_uint16(bytes, (uint16_t)(int16_t)fixed_y);
                }
            }
            return true;
        }

        bool decode(figure_t *figure, const uint8_t *bytes, size_t size)
        {
            PYCO_ASSERT(figure);
            if (!figure->allocator)
            {
                figure_init(figure, allocator_default());
            }
            else
            {
                figure_clear(figure);
            }
            if (!bytes || size == 0)
            {
                set_error("shapes::decode: no data");
                return false;
            }

            _reader_t reader = {bytes, size, 0, false};
            uint8_t version = _read_uint8(&reader);
            if (version != FIGURE_FORMAT_VERSION)
            {
                set_error("shapes::decode: format version %u, this build reads %u", version, FIGURE_FORMAT_VERSION);
                return false;
            }
            figure->size.x = _read_float(&reader);
            figure->size.y = _read_float(&reader);
            float32_t scale = _read_float(&reader);
            uint32_t paint_count = _read_varint(&reader);
            if (reader.failed || paint_count > MAXIMUM_FIGURE_PAINTS)
            {
                set_error("shapes::decode: truncated, or %u paints past the %u limit", paint_count, MAXIMUM_FIGURE_PAINTS);
                return false;
            }
            // Every list's room before what goes in it: a refusal is a decode that failed, as a truncated one is.
            if (!list_reserve_more(&figure->paints, paint_count))
            {
                set_error("shapes::decode: the room for %u paints was refused", paint_count);
                return false;
            }
            for (uint32_t index = 0; index < paint_count; ++index)
            {
                paint_t paint = {};
                paint.kind = (paint_kind_t)_read_uint8(&reader);
                paint.rule = (fill_rule_t)_read_uint8(&reader);
                paint.stroke.cap = (cap_t)_read_uint8(&reader);
                paint.stroke.join = (join_t)_read_uint8(&reader);
                paint.current_color = _read_uint8(&reader) != 0;
                paint.stroke.width = _read_float(&reader);
                paint.stroke.miter_limit = _read_float(&reader);
                paint.color.r = _read_float(&reader);
                paint.color.g = _read_float(&reader);
                paint.color.b = _read_float(&reader);
                paint.color.a = _read_float(&reader);
                if (reader.failed)
                {
                    set_error("shapes::decode: truncated inside paint %u", index);
                    return false;
                }
                list_push_reserved(&figure->paints) = paint;
            }

            uint32_t path_count = _read_varint(&reader);
            if (reader.failed)
            {
                set_error("shapes::decode: truncated before the path count");
                return false;
            }
            for (uint32_t index = 0; index < path_count; ++index)
            {
                uint8_t paint_index = _read_uint8(&reader);
                uint32_t command_count = _read_varint(&reader);
                uint32_t point_count = _read_varint(&reader);
                if (reader.failed || paint_index >= paint_count)
                {
                    set_error("shapes::decode: path %u names paint %u of %u", index, paint_index, paint_count);
                    return false;
                }
                // Bounds-check against what is actually left before reserving: a corrupt
                // count must not turn into a huge allocation.
                if (reader.offset + (size_t)command_count + (size_t)point_count * 4 > reader.size)
                {
                    set_error("shapes::decode: path %u claims %u commands and %u points, past the end of %zu bytes",
                              index, command_count, point_count, size);
                    return false;
                }
                if (!list_reserve_more(&figure->path_paints, 1) || !list_reserve_more(&figure->paths, 1))
                {
                    set_error("shapes::decode: the room for path %u was refused", index);
                    return false;
                }
                list_push_reserved(&figure->path_paints) = paint_index;
                path_t *path = &list_push_reserved(&figure->paths);
                path_init(path, figure->allocator);
                if (!list_reserve(&path->commands, command_count) || !list_reserve(&path->points, point_count))
                {
                    set_error("shapes::decode: the room for path %u's %u commands and %u points was refused", index, command_count, point_count);
                    return false;
                }
                uint32_t expected_points = 0;
                for (uint32_t command_index = 0; command_index < command_count; ++command_index)
                {
                    uint8_t command = _read_uint8(&reader);
                    switch ((command_t)command)
                    {
                    case command_t::move:
                    case command_t::line:
                        expected_points += 1;
                        break;
                    case command_t::quadratic:
                        expected_points += 2;
                        break;
                    case command_t::cubic:
                        expected_points += 3;
                        break;
                    case command_t::close:
                        break;
                    default:
                    {
                        set_error("shapes::decode: path %u has unknown command %u at %u", index, command, command_index);
                        return false;
                    }
                    }
                    list_push_reserved(&path->commands) = command;
                }
                if (expected_points != point_count)
                {
                    set_error("shapes::decode: path %u carries %u points, its commands consume %u", index, point_count, expected_points);
                    return false;
                }
                for (uint32_t point_index = 0; point_index < point_count; ++point_index)
                {
                    int16_t raw_x = (int16_t)_read_uint16(&reader);
                    int16_t raw_y = (int16_t)_read_uint16(&reader);
                    list_push_reserved(&path->points) = vector2_t{(float32_t)raw_x * scale, (float32_t)raw_y * scale};
                }
            }
            if (reader.failed)
            {
                set_error("shapes::decode: truncated after %zu of %zu bytes", reader.offset, size);
                return false;
            }
            return true;
        }

        // ---- sets ------------------------------------------------------------------------

        bool decode(figure_t *figure, const figure_set_t &set, uint32_t index)
        {
            if (index >= set.count || !set.data || !set.offsets)
            {
                set_error("shapes::decode: figure %u of a set of %u", index, set.count);
                return false;
            }
            uint32_t start = set.offsets[index];
            uint32_t stop = set.offsets[index + 1];
            if (stop < start || (size_t)stop > set.size)
            {
                set_error("shapes::decode: figure %u spans %u..%u of %zu bytes", index, start, stop, set.size);
                return false;
            }
            return decode(figure, set.data + start, (size_t)(stop - start));
        }

        bool figure_size(const figure_set_t &set, uint32_t index, vector2_t *size)
        {
            PYCO_ASSERT(size);
            *size = {};
            if (index >= set.count || !set.data || !set.offsets)
            {
                set_error("shapes::figure_size: figure %u of a set of %u", index, set.count);
                return false;
            }
            uint32_t start = set.offsets[index];
            uint32_t stop = set.offsets[index + 1];
            if (stop < start || (size_t)stop > set.size)
            {
                set_error("shapes::figure_size: figure %u spans %u..%u of %zu bytes", index, start, stop, set.size);
                return false;
            }
            // the head decode reads first - the version, then the box - and nothing past the figure's own bytes
            _reader_t reader = {set.data + start, (size_t)(stop - start), 0, false};
            uint8_t version = _read_uint8(&reader);
            vector2_t box = {};
            box.x = _read_float(&reader);
            box.y = _read_float(&reader);
            if (reader.failed || version != FIGURE_FORMAT_VERSION)
            {
                set_error("shapes::figure_size: figure %u is truncated, or format version %u where this build reads %u", index, version, FIGURE_FORMAT_VERSION);
                return false;
            }
            *size = box;
            return true;
        }

        bool find(const figure_set_t &set, const char *name, uint32_t *index)
        {
            if (!name || !set.names || set.count == 0)
            {
                return false;
            }
            uint32_t low = 0;
            uint32_t high = set.count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                int order = strcmp(name, set.names[middle]);
                if (order == 0)
                {
                    if (index)
                    {
                        *index = middle;
                    }
                    return true;
                }
                if (order < 0)
                {
                    high = middle;
                }
                else
                {
                    low = middle + 1;
                }
            }
            return false;
        }

        const char *name(const figure_set_t &set, uint32_t index)
        {
            return index < set.count && set.names ? set.names[index] : nullptr;
        }

        // ---- surfaces --------------------------------------------------------------------
        // RGBA8 with straight alpha. Source over, per pixel in floating point: the alpha of
        // what is drawn is its color's alpha times the coverage, and the result is written
        // back rounded. Nothing here converts between color spaces.

        bool surface_init(surface_t *surface, allocator_t *allocator, uint32_t width, uint32_t height)
        {
            *surface = {};
            surface->allocator = allocator ? allocator : allocator_default();
            surface->width = width;
            surface->height = height;
            if (width && height)
            {
                surface->pixels = (uint8_t *)allocate_zeroed(surface->allocator, (size_t)width * height * 4);
                if (!surface->pixels)
                {
                    set_error("shapes: surface_init: out of memory for %u x %u", width, height);
                    *surface = {};
                    return false;
                }
            }
            return true;
        }

        static uint8_t _channel(float32_t value)
        {
            int64_t byte = 0; // through the pixel boundary: a channel that is no number is 0, as clamp's low
            float_to_integer((float64_t)(value * 255.0f + 0.5f), 0, 255, &byte);
            return (uint8_t)byte;
        }

        void surface_clear(surface_t *surface, color_t color)
        {
            if (!surface->pixels)
            {
                return;
            }
            uint8_t value[4] = {_channel(color.r), _channel(color.g), _channel(color.b), _channel(color.a)};
            size_t count = (size_t)surface->width * surface->height;
            for (size_t pixel_index = 0; pixel_index < count; pixel_index++)
            {
                memcpy(surface->pixels + pixel_index * 4, value, 4);
            }
        }

        void surface_free(surface_t *surface)
        {
            if (surface->pixels)
            {
                free(surface->allocator, surface->pixels, (size_t)surface->width * surface->height * 4);
            }
            *surface = {};
        }

        // Source over onto one pixel; `alpha` already includes the coverage.
        static void _blend(uint8_t *pixel, float32_t red, float32_t green, float32_t blue, float32_t alpha)
        {
            if (alpha <= 0.0f)
            {
                return;
            }
            if (alpha >= 1.0f)
            {
                pixel[0] = _channel(red);
                pixel[1] = _channel(green);
                pixel[2] = _channel(blue);
                pixel[3] = 255;
                return;
            }
            float32_t destination_alpha = (float32_t)pixel[3] / 255.0f;
            float32_t keep = destination_alpha * (1.0f - alpha);
            float32_t out_alpha = alpha + keep;
            if (out_alpha <= 0.0f)
            {
                pixel[0] = pixel[1] = pixel[2] = pixel[3] = 0;
                return;
            }
            float32_t inverse = 1.0f / out_alpha;
            pixel[0] = _channel((red * alpha + (float32_t)pixel[0] / 255.0f * keep) * inverse);
            pixel[1] = _channel((green * alpha + (float32_t)pixel[1] / 255.0f * keep) * inverse);
            pixel[2] = _channel((blue * alpha + (float32_t)pixel[2] / 255.0f * keep) * inverse);
            pixel[3] = _channel(out_alpha);
        }

        // The rows and columns of a mask placed at `origin` that land inside the surface.
        struct _mask_span_t
        {
            int32_t origin_x, origin_y;
            uint32_t first_column, first_row; // in the mask
            uint32_t column_count, row_count;
        };

        static bool _mask_span(const surface_t *surface, const mask_t &mask, vector2_t origin, _mask_span_t *span)
        {
            if (!surface->pixels || !mask.coverage)
            {
                return false;
            }
            // The origin through the pixel boundary, held to [-the mask's side, the surface's side]: past
            // either end nothing overlaps, so the held origin answers the same "no span" exactly, and `-origin` and
            // `origin + width` below cannot overflow. An origin that is no number is no span.
            int64_t origin_column = 0;
            int64_t origin_row = 0;
            if (!float_to_integer(floor((float64_t)origin.x), -(int64_t)mask.width, (int64_t)surface->width, &origin_column) ||
                !float_to_integer(floor((float64_t)origin.y), -(int64_t)mask.height, (int64_t)surface->height, &origin_row))
            {
                return false;
            }
            span->origin_x = (int32_t)origin_column;
            span->origin_y = (int32_t)origin_row;
            int32_t left = span->origin_x < 0 ? -span->origin_x : 0;
            int32_t top = span->origin_y < 0 ? -span->origin_y : 0;
            int32_t right = (int32_t)mask.width;
            int32_t bottom = (int32_t)mask.height;
            if (span->origin_x + right > (int32_t)surface->width)
            {
                right = (int32_t)surface->width - span->origin_x;
            }
            if (span->origin_y + bottom > (int32_t)surface->height)
            {
                bottom = (int32_t)surface->height - span->origin_y;
            }
            if (right <= left || bottom <= top)
            {
                return false;
            }
            span->first_column = (uint32_t)left;
            span->first_row = (uint32_t)top;
            span->column_count = (uint32_t)(right - left);
            span->row_count = (uint32_t)(bottom - top);
            return true;
        }

        void composite(surface_t *surface, const mask_t &mask, color_t color, vector2_t origin)
        {
            _mask_span_t span = {};
            if (!_mask_span(surface, mask, origin, &span) || color.a <= 0.0f)
            {
                return;
            }
            for (uint32_t row = 0; row < span.row_count; row++)
            {
                uint32_t mask_row = span.first_row + row;
                const uint8_t *coverage = mask.coverage + (size_t)mask_row * mask.width + span.first_column;
                uint8_t *pixels = surface->pixels + ((size_t)(span.origin_y + (int32_t)mask_row) * surface->width + (size_t)(span.origin_x + (int32_t)span.first_column)) * 4;
                for (uint32_t column = 0; column < span.column_count; column++)
                {
                    if (coverage[column])
                    {
                        _blend(pixels + (size_t)column * 4, color.r, color.g, color.b, color.a * (float32_t)coverage[column] / 255.0f);
                    }
                }
            }
        }

        void composite_gradient(surface_t *surface, const mask_t &mask, const gradient_t &gradient, gradient_kind_t kind, vector2_t start, vector2_t end, vector2_t origin)
        {
            _mask_span_t span = {};
            if (!_mask_span(surface, mask, origin, &span))
            {
                return;
            }
            for (uint32_t row = 0; row < span.row_count; row++)
            {
                uint32_t mask_row = span.first_row + row;
                const uint8_t *coverage = mask.coverage + (size_t)mask_row * mask.width + span.first_column;
                int32_t surface_y = span.origin_y + (int32_t)mask_row;
                uint8_t *pixels = surface->pixels + ((size_t)surface_y * surface->width + (size_t)(span.origin_x + (int32_t)span.first_column)) * 4;
                for (uint32_t column = 0; column < span.column_count; column++)
                {
                    if (!coverage[column])
                    {
                        continue;
                    }
                    int32_t surface_x = span.origin_x + (int32_t)(span.first_column + column);
                    float32_t t = gradient_position(kind, start, end, {(float32_t)surface_x + 0.5f, (float32_t)surface_y + 0.5f});
                    color_t color = gradient_evaluate(gradient, t);
                    _blend(pixels + (size_t)column * 4, color.r, color.g, color.b, color.a * (float32_t)coverage[column] / 255.0f);
                }
            }
        }

        void composite_gradient(surface_t *surface, const mask_t &mask, color_t from, color_t to, vector2_t start, vector2_t end, vector2_t origin)
        {
            composite_gradient(surface, mask, gradient_two(from, to), gradient_kind_t::linear, start, end, origin);
        }

        // The inverse of an affine; a singular one maps everything to the origin, which draws nothing useful but never divides by zero.
        static transform_t _invert(const transform_t &transform)
        {
            float32_t determinant = transform.a * transform.d - transform.b * transform.c;
            if (fabsf(determinant) < 1.0e-12f)
            {
                return {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
            }
            float32_t inverse = 1.0f / determinant;
            transform_t result = {};
            result.a = transform.d * inverse;
            result.b = -transform.b * inverse;
            result.c = -transform.c * inverse;
            result.d = transform.a * inverse;
            result.e = -(result.a * transform.e + result.c * transform.f);
            result.f = -(result.b * transform.e + result.d * transform.f);
            return result;
        }

        // One bilinear tap of straight-alpha pixels, interpolated premultiplied so a transparent
        // neighbour does not darken the edge; the taps are clamped into the region, never outside.
        // `nearest` snaps to the pixel under the point instead.
        static void _sample(const surface_t &source, rectangle_t region, float32_t x, float32_t y, bool nearest, bool premultiplied, float32_t out[4])
        {
            float32_t minimum_x = region.x;
            float32_t minimum_y = region.y;
            float32_t maximum_x = region.x + region.width - 1.0f;
            float32_t maximum_y = region.y + region.height - 1.0f;
            float32_t sample_x = nearest ? floorf(x) : x - 0.5f;
            float32_t sample_y = nearest ? floorf(y) : y - 0.5f;
            sample_x = sample_x < minimum_x ? minimum_x : (sample_x > maximum_x ? maximum_x : sample_x);
            sample_y = sample_y < minimum_y ? minimum_y : (sample_y > maximum_y ? maximum_y : sample_y);
            float32_t floor_x = floorf(sample_x);
            float32_t floor_y = floorf(sample_y);
            float32_t fraction_x = nearest ? 0.0f : sample_x - floor_x;
            float32_t fraction_y = nearest ? 0.0f : sample_y - floor_y;
            // The taps through the pixel boundary, held to [-2, the source's side]: a tap outside the source is
            // skipped below either way, and the low end is -2, one below the last tap that can pair with a pixel, so a
            // first tap left of the source keeps its second (`column0 + 1`) outside it too, as it always was - held to -1,
            // the second would be column 0, a tap never taken. A point or a region that is no number samples nothing.
            int64_t last_x = 0;
            int64_t last_y = 0;
            int64_t column0 = 0;
            int64_t row0 = 0;
            if (!float_to_integer((float64_t)maximum_x, -2, (int64_t)source.width, &last_x) || !float_to_integer((float64_t)maximum_y, -2, (int64_t)source.height, &last_y) ||
                !float_to_integer((float64_t)floor_x, -2, (int64_t)source.width, &column0) || !float_to_integer((float64_t)floor_y, -2, (int64_t)source.height, &row0))
            {
                out[0] = out[1] = out[2] = out[3] = 0.0f;
                return;
            }
            int64_t column1 = column0 + 1 > last_x ? column0 : column0 + 1;
            int64_t row1 = row0 + 1 > last_y ? row0 : row0 + 1;
            const int64_t columns[2] = {column0, column1};
            const int64_t rows[2] = {row0, row1};
            const float32_t weights[2][2] = {{(1.0f - fraction_x) * (1.0f - fraction_y), fraction_x * (1.0f - fraction_y)}, {(1.0f - fraction_x) * fraction_y, fraction_x * fraction_y}};
            out[0] = out[1] = out[2] = out[3] = 0.0f;
            for (uint32_t tap_row = 0; tap_row < 2; tap_row++)
            {
                for (uint32_t tap_column = 0; tap_column < 2; tap_column++)
                {
                    int64_t column = columns[tap_column];
                    int64_t row = rows[tap_row];
                    if (column < 0 || row < 0 || column >= (int64_t)source.width || row >= (int64_t)source.height)
                    {
                        continue;
                    }
                    const uint8_t *pixel = source.pixels + ((size_t)row * source.width + (size_t)column) * 4;
                    float32_t alpha = (float32_t)pixel[3] / 255.0f;
                    float32_t weight = weights[tap_row][tap_column];
                    float32_t carried = premultiplied ? 1.0f : alpha; // a premultiplied pixel's color already carries its alpha
                    out[0] += (float32_t)pixel[0] / 255.0f * carried * weight;
                    out[1] += (float32_t)pixel[1] / 255.0f * carried * weight;
                    out[2] += (float32_t)pixel[2] / 255.0f * carried * weight;
                    out[3] += alpha * weight;
                }
            }
            if (out[3] > 0.0f)
            {
                out[0] /= out[3];
                out[1] /= out[3];
                out[2] /= out[3];
            }
        }

        void blit(surface_t *surface, const surface_t &source, rectangle_t source_rectangle, rectangle_t destination, const blit_options_t &options)
        {
            if (!surface->pixels || !source.pixels || destination.width <= 0.0f || destination.height <= 0.0f)
            {
                return;
            }
            if (source_rectangle.width <= 0.0f || source_rectangle.height <= 0.0f)
            {
                source_rectangle = {0.0f, 0.0f, (float32_t)source.width, (float32_t)source.height};
            }
            color_t tint = options.tint.a > 0.0f ? options.tint : color_t{1.0f, 1.0f, 1.0f, 1.0f};
            transform_t forward = options.transform ? *options.transform : transform_identity();
            transform_t inverse = _invert(forward);

            // the destination's extent on the surface: the transformed corners' box
            vector2_t corners[4] = {{destination.x, destination.y}, {destination.x + destination.width, destination.y}, {destination.x, destination.y + destination.height}, {destination.x + destination.width, destination.y + destination.height}};
            float32_t left = 1.0e30f;
            float32_t top = 1.0e30f;
            float32_t right = -1.0e30f;
            float32_t bottom = -1.0e30f;
            for (uint32_t corner_index = 0; corner_index < 4; corner_index++)
            {
                vector2_t corner = transform_point(forward, corners[corner_index]);
                left = minimum(left, corner.x);
                top = minimum(top, corner.y);
                right = maximum(right, corner.x);
                bottom = maximum(bottom, corner.y);
            }
            // The extent and the coverage mask's origin through the pixel boundary: a corner past 2^31 is the
            // surface's edge, one that is no number no extent; the origin is held to [-the mask's side, the surface's side],
            // past which nothing overlaps either way, and one that is no number draws nothing.
            int32_t first_column = 0;
            int32_t end_column = 0;
            int32_t first_row = 0;
            int32_t end_row = 0;
            if (!_pixel_span(left, right, (int32_t)surface->width, &first_column, &end_column) || !_pixel_span(top, bottom, (int32_t)surface->height, &first_row, &end_row))
            {
                return;
            }
            int64_t coverage_column = 0;
            int64_t coverage_row = 0;
            if (options.coverage && (!float_to_integer(floor((float64_t)options.coverage_origin.x), -(int64_t)options.coverage->width, (int64_t)surface->width, &coverage_column) ||
                                     !float_to_integer(floor((float64_t)options.coverage_origin.y), -(int64_t)options.coverage->height, (int64_t)surface->height, &coverage_row)))
            {
                return;
            }

            for (int32_t row = first_row; row < end_row; row++)
            {
                for (int32_t column = first_column; column < end_column; column++)
                {
                    vector2_t pixel_center = {(float32_t)column + 0.5f, (float32_t)row + 0.5f};
                    vector2_t local = transform_point(inverse, pixel_center);
                    float32_t coverage = 1.0f;
                    if (options.coverage)
                    {
                        int64_t mask_column = (int64_t)column - coverage_column;
                        int64_t mask_row = (int64_t)row - coverage_row;
                        if (mask_column < 0 || mask_row < 0 || mask_column >= (int64_t)options.coverage->width || mask_row >= (int64_t)options.coverage->height)
                        {
                            continue;
                        }
                        coverage = (float32_t)options.coverage->coverage[(size_t)mask_row * options.coverage->width + (size_t)mask_column] / 255.0f;
                    }
                    else
                    {
                        // the destination rectangle's own edge, feathered over one pixel of its space
                        float32_t distance_x = maximum(destination.x - local.x, local.x - (destination.x + destination.width));
                        float32_t distance_y = maximum(destination.y - local.y, local.y - (destination.y + destination.height));
                        float32_t distance = maximum(distance_x, distance_y);
                        coverage = clamp(0.5f - distance, 0.0f, 1.0f);
                    }
                    if (coverage <= 0.0f)
                    {
                        continue;
                    }
                    float32_t u = (local.x - destination.x) / destination.width;
                    float32_t v = (local.y - destination.y) / destination.height;
                    if (options.tile)
                    {
                        u *= options.repeat.x > 0.0f ? options.repeat.x : 1.0f;
                        v *= options.repeat.y > 0.0f ? options.repeat.y : 1.0f;
                        u -= floorf(u);
                        v -= floorf(v);
                    }
                    // **The rotation is a permutation of the unit coordinate, not a rotated copy
                    // of the source.** A quarter turn clockwise puts the source's bottom-left
                    // texel under the destination's top-left, so the drawn (u, v) reads the
                    // source at (v, 1 - u); the destination keeps its axes and the sampling, the
                    // tiling and the nearest clamp are untouched. It is applied *after* the tile
                    // wrap, because what repeats across the destination is the rotated source.
                    switch (options.rotation)
                    {
                    case rotation_t::quarter:
                    {
                        float32_t turned = u;
                        u = v;
                        v = 1.0f - turned;
                        break;
                    }
                    case rotation_t::half:
                        u = 1.0f - u;
                        v = 1.0f - v;
                        break;
                    case rotation_t::three_quarters:
                    {
                        float32_t turned = u;
                        u = 1.0f - v;
                        v = turned;
                        break;
                    }
                    case rotation_t::none:
                    default:
                        break;
                    }
                    // bilinear taps stay half a pixel in from the region's edges, so the edge pixel is never blended with a neighbour; nearest picks the pixel under the point
                    float32_t sample_x = options.nearest ? source_rectangle.x + u * source_rectangle.width : source_rectangle.x + 0.5f + u * (source_rectangle.width - 1.0f);
                    float32_t sample_y = options.nearest ? source_rectangle.y + v * source_rectangle.height : source_rectangle.y + 0.5f + v * (source_rectangle.height - 1.0f);
                    float32_t sample[4];
                    _sample(source, source_rectangle, sample_x, sample_y, options.nearest, options.premultiplied, sample);
                    _blend(surface->pixels + ((size_t)row * surface->width + (size_t)column) * 4, sample[0] * tint.r, sample[1] * tint.g, sample[2] * tint.b, sample[3] * tint.a * coverage);
                }
            }
        }

        // ---- a figure in its own paints ---------------------------------------
        // One mask the surface's size, a path covered into it and composited, then cleared for
        // the next: each path is its own layer, so a mark over its tile is drawn over it and not
        // unioned with it.

        bool draw(surface_t *surface, const figure_t &figure, const transform_t &transform, color_t current_color, allocator_t *scratch)
        {
            PYCO_ASSERT(surface);
            if (!surface->pixels)
            {
                set_error("shapes::draw: surface has no storage");
                return false;
            }
            if (!scratch)
            {
                scratch = allocator_temporary();
            }
            mask_t mask = {};
            if (!mask_init(&mask, scratch, surface->width, surface->height))
            {
                return false;
            }
            bool ok = true;
            for (uint32_t index = 0; index < figure.paths.length && ok; ++index)
            {
                const paint_t *paint = _path_paint(figure, index, "draw");
                ok = paint && _cover_path(&mask, figure, index, *paint, transform, scratch, nullptr, true); // the surface's mask is the window
                if (ok)
                {
                    color_t color = paint->current_color ? color_t{current_color.r, current_color.g, current_color.b, current_color.a * paint->color.a} : paint->color;
                    composite(surface, mask, color, {0.0f, 0.0f});
                    mask_clear(&mask);
                }
            }
            mask_free(&mask);
            return ok;
        }
    } // namespace shapes
} // namespace pyco
