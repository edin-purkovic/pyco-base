// pyco_base/src/ui/components/charts/series3.cpp - the five marks in space.
//
// The order each one needs is different, and that is the substance of this file:
//
//   surface, bar  a **traversal** order over the lattice, exact by construction and O(n). The
//                 camera's azimuth picks one of four quadrants and the grid is walked with each
//                 direction reversed or not according to it, so every cell is drawn after
//                 everything behind it. A centroid sort here is not merely slower, it is wrong:
//                 two adjacent quads of very different slope can sort the wrong way round, which
//                 shows as a tear along a ridge.
//   scatter, line a depth sort, which is exact for them: points have no extent to interpenetrate.
//   mesh          a centroid sort, with the limitation documented: two triangles that pass through
//                 each other have no correct order at all.

#include "internal.h"
#include <math.h>
#include <string.h>

namespace pyco
{
    namespace ui
    {
        vector2_t _chart3_project_with(const void *basis, vector3_t point);
        float32_t _chart3_depth_with(const void *basis, vector3_t point);
        color_t _chart3_shade(color_t base, vector3_t normal, bool enabled);

        // An edge over a face, in a tone of that face pushed away from it: darker on a light face and
        // lighter on a dark one, by the face's perceived lightness - the rule a pie's label ink is
        // chosen by. The series' color vanished over faces shaded from it, and the plot's ground
        // over the dark end of a ramp; only the face itself is the same contrast on every face. The
        // push is small - 30 % of the way to black, a quarter of the way to white - because a dense
        // surface is mostly edges: pushed 45 % they were the surface, and a ramp's dark end read as
        // grey.
        static color_t _edge_over(color_t face)
        {
            float32_t lightness = 0.2126f * face.r + 0.7152f * face.g + 0.0722f * face.b;
            if (lightness > 0.45f)
            {
                return {face.r * 0.7f, face.g * 0.7f, face.b * 0.7f, 1.0f};
            }
            return {face.r + (1.0f - face.r) * 0.25f, face.g + (1.0f - face.g) * 0.25f, face.b + (1.0f - face.b) * 0.25f, 1.0f};
        }
        vector3_t _chart3_eye(const void *basis);
        _chart_mark_t *_chart3_record(builder_t builder, chart3_t *chart, _mark_kind_t kind, const series_t &series, const char *label, color_t color);

        // ---- recording -------------------------------------------------------------------------
        // A mark in space fits three axes, so it records a z extent as well. `derived_low` and
        // `derived_high` carry it: the mark struct is shared with the plane and a third pair of
        // extent fields for the one case that needs them would be carried by every mark.

        static void _record3_extent(_chart_mark_t *mark, uint32_t columns, uint32_t rows)
        {
            const series_t &series = mark->series;
            mark->has_extent = true;
            mark->x_minimum = 0.0;
            mark->x_maximum = (float64_t)(columns ? columns - 1 : 1);
            mark->y_minimum = 0.0;
            mark->y_maximum = (float64_t)(rows ? rows - 1 : 1);
            float64_t low = 0.0;
            float64_t high = 1.0;
            series_extent(series, series.y, &low, &high);
            mark->derived_low = low;
            mark->derived_high = high;
        }

        void chart3_surface(builder_t builder, chart3_t *chart, const series_t &series, const surface3_options_t &options)
        {
            _chart_mark_t *mark = _chart3_record(builder, chart, _mark_kind_t::line, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            mark->options.line = {};
            memcpy(&mark->options, &options, sizeof(options) < sizeof(_mark_options_t) ? sizeof(options) : sizeof(_mark_options_t));
            mark->kind = _mark_kind_t::surface3;
            _record3_extent(mark, options.columns, options.rows);
        }

        void chart3_scatter(builder_t builder, chart3_t *chart, const series_t &series, const scatter3_options_t &options)
        {
            _chart_mark_t *mark = _chart3_record(builder, chart, _mark_kind_t::scatter3, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            memcpy(&mark->options, &options, sizeof(options) < sizeof(_mark_options_t) ? sizeof(options) : sizeof(_mark_options_t));
            mark->has_extent = true;
            float64_t low = 0.0;
            float64_t high = 1.0;
            if (!series_extent(series, series.x, &low, &high))
            {
                low = 0.0;
                high = (float64_t)(series.count ? series.count - 1 : 1);
            }
            mark->x_minimum = low;
            mark->x_maximum = high;
            series_extent(series, series.y, &low, &high);
            mark->y_minimum = low;
            mark->y_maximum = high;
            if (series_extent(series, series.high, &low, &high)) // z travels in `high` for a point cloud
            {
                mark->derived_low = low;
                mark->derived_high = high;
            }
        }

        void chart3_bar(builder_t builder, chart3_t *chart, const series_t &series, const bar3_options_t &options)
        {
            _chart_mark_t *mark = _chart3_record(builder, chart, _mark_kind_t::bar3, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            memcpy(&mark->options, &options, sizeof(options) < sizeof(_mark_options_t) ? sizeof(options) : sizeof(_mark_options_t));
            _record3_extent(mark, options.columns, options.rows);
            mark->derived_low = mark->derived_low > 0.0 ? 0.0 : mark->derived_low; // a bar's length is its value
        }

        void chart3_line(builder_t builder, chart3_t *chart, const series_t &series, const line3_options_t &options)
        {
            _chart_mark_t *mark = _chart3_record(builder, chart, _mark_kind_t::line3, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            memcpy(&mark->options, &options, sizeof(options) < sizeof(_mark_options_t) ? sizeof(options) : sizeof(_mark_options_t));
            mark->has_extent = true;
            float64_t low = 0.0;
            float64_t high = 1.0;
            series_extent(series, series.x, &low, &high);
            mark->x_minimum = low;
            mark->x_maximum = high;
            series_extent(series, series.y, &low, &high);
            mark->y_minimum = low;
            mark->y_maximum = high;
            if (series_extent(series, series.high, &low, &high))
            {
                mark->derived_low = low;
                mark->derived_high = high;
            }
        }

        void chart3_mesh(builder_t builder, chart3_t *chart, const series_t &series, const mesh3_options_t &options)
        {
            _chart_mark_t *mark = _chart3_record(builder, chart, _mark_kind_t::mesh3, series, options.style.label, options.style.color);
            if (!mark)
            {
                return;
            }
            memcpy(&mark->options, &options, sizeof(options) < sizeof(_mark_options_t) ? sizeof(options) : sizeof(_mark_options_t));
            mark->has_extent = true;
            float64_t low = 0.0;
            float64_t high = 1.0;
            series_extent(series, series.x, &low, &high);
            mark->x_minimum = low;
            mark->x_maximum = high;
            series_extent(series, series.y, &low, &high);
            mark->y_minimum = low;
            mark->y_maximum = high;
            if (series_extent(series, options.z_channel, &low, &high))
            {
                mark->derived_low = low;
                mark->derived_high = high;
            }
        }

        // ---- the lattice's traversal order -------------------------------------------------------
        // The camera's azimuth decides which corner of the grid is furthest away, and the walk
        // starts there. Every cell is then drawn after everything behind it, by construction.

        // Exposed to the tests (charts/internal.h) rather than kept static: the claim this makes
        // is exactness, and exactness is a property to be asserted rather than looked at. The
        // golden image checks that the picture has no tear; this checks the rule that prevents one.
        _lattice_walk_t _chart3_lattice_walk(vector3_t eye)
        {
            _lattice_walk_t walk = {};
            // x grows with the column and z with the row, so a HIGHER index is nearer the eye when
            // the eye is on the positive side of that axis - and the walk has to start at the far
            // end and finish at the near one. The reversal therefore keys on the eye being
            // **negative**, which is the opposite of what it reads like: with eye.x < 0 the low
            // columns are nearest, so the walk counts down from the high ones.
            walk.reverse_columns = eye.x < 0.0f;
            walk.reverse_rows = eye.z < 0.0f;
            walk.columns_outer = fabsf(eye.x) > fabsf(eye.z);
            return walk;
        }

        static _lattice_walk_t _lattice_walk(const void *basis) { return _chart3_lattice_walk(_chart3_eye(basis)); }

        static vector3_t _lattice_point(const chart3_t &chart, const series_t &series, uint32_t column, uint32_t row, uint32_t columns)
        {
            uint32_t index = row * columns + column;
            float64_t height = index < series.count ? _series_read(series, series.y, index) : 0.0;
            return {scale_project(chart.x, (float64_t)column), scale_project(chart.z, height), scale_project(chart.y, (float64_t)row)};
        }

        static void _draw_surface3(builder_t builder, chart3_t *chart, _chart_mark_t *mark, render_buffer_t buffer, const void *basis)
        {
            const surface3_options_t options = *(const surface3_options_t *)&mark->options;
            const series_t &series = mark->series;
            if (options.columns < 2 || options.rows < 2)
            {
                return;
            }
            _lattice_walk_t walk = _lattice_walk(basis);
            bool shading = !chart->_frame.options.no_shading;
            uint32_t outer_count = walk.columns_outer ? options.columns - 1 : options.rows - 1;
            uint32_t inner_count = walk.columns_outer ? options.rows - 1 : options.columns - 1;
            for (uint32_t outer = 0; outer < outer_count; outer++)
            {
                for (uint32_t inner = 0; inner < inner_count; inner++)
                {
                    uint32_t column_step = walk.columns_outer ? outer : inner;
                    uint32_t row_step = walk.columns_outer ? inner : outer;
                    uint32_t column = walk.reverse_columns ? options.columns - 2 - column_step : column_step;
                    uint32_t row = walk.reverse_rows ? options.rows - 2 - row_step : row_step;
                    vector3_t a = _lattice_point(*chart, series, column, row, options.columns);
                    vector3_t b = _lattice_point(*chart, series, column + 1, row, options.columns);
                    vector3_t c = _lattice_point(*chart, series, column + 1, row + 1, options.columns);
                    vector3_t d = _lattice_point(*chart, series, column, row + 1, options.columns);
                    vector2_t quad[4] = {_chart3_project_with(basis, a), _chart3_project_with(basis, b), _chart3_project_with(basis, c),
                                         _chart3_project_with(basis, d)};
                    color_t base = mark->color;
                    if (options.color_channel)
                    {
                        // the cell's height, as a value of z: a scene height is the domain mapped onto -0.5..0.5
                        float64_t height = (a.y + b.y + c.y + d.y) * 0.25 + 0.5;
                        float64_t value = chart->z.domain_minimum + height * (chart->z.domain_maximum - chart->z.domain_minimum);
                        base = _chart_channel_color(context(builder), options.diverging, value, chart->z.domain_minimum, chart->z.domain_maximum);
                    }
                    color_t face = base;
                    if (!options.no_fill)
                    {
                        vector3_t normal = vector3_cross(b - a, d - a);
                        face = _chart3_shade(base, normal, shading);
                        // a quad of four free corners is convex here for any reasonable lattice;
                        // add_convex fans it and leaves its interior edge hard, which is what keeps
                        // a dense surface from showing a seam through every cell
                        add_convex(buffer, quad, 4, solid(face));
                    }
                    if (options.wireframe || options.no_fill)
                    {
                        // Over a face, a tone of it. With no faces the edges are the mark, in its
                        // color - the channel's where it has one, which they ignored: a height-colored
                        // mesh of edges alone was drawn in one color.
                        vector2_t loop[5] = {quad[0], quad[1], quad[2], quad[3], quad[0]};
                        add_stroke(buffer, loop, 5, {.width = pixels(1), .paint = solid(options.no_fill ? base : _edge_over(face))});
                    }
                }
            }
        }

        static void _draw_bar3(builder_t builder, chart3_t *chart, _chart_mark_t *mark, render_buffer_t buffer, const void *basis)
        {
            const bar3_options_t options = *(const bar3_options_t *)&mark->options;
            const series_t &series = mark->series;
            if (!options.columns || !options.rows)
            {
                return;
            }
            _lattice_walk_t walk = _lattice_walk(basis);
            bool shading = !chart->_frame.options.no_shading;
            float32_t fraction = options.width > 0.0f ? options.width : 0.8f;
            float32_t half_x = 1.0f / (float32_t)options.columns * fraction * 0.5f;
            float32_t half_z = 1.0f / (float32_t)options.rows * fraction * 0.5f;
            float32_t base_y = scale_project(chart->z, chart->z.domain_minimum);
            uint32_t outer_count = walk.columns_outer ? options.columns : options.rows;
            uint32_t inner_count = walk.columns_outer ? options.rows : options.columns;
            for (uint32_t outer = 0; outer < outer_count; outer++)
            {
                for (uint32_t inner = 0; inner < inner_count; inner++)
                {
                    uint32_t column_step = walk.columns_outer ? outer : inner;
                    uint32_t row_step = walk.columns_outer ? inner : outer;
                    uint32_t column = walk.reverse_columns ? options.columns - 1 - column_step : column_step;
                    uint32_t row = walk.reverse_rows ? options.rows - 1 - row_step : row_step;
                    uint32_t index = row * options.columns + column;
                    if (index >= series.count)
                    {
                        continue;
                    }
                    float64_t value = _series_read(series, series.y, index);
                    if (!isfinite(value))
                    {
                        continue;
                    }
                    float32_t centre_x = scale_project(chart->x, (float64_t)column);
                    float32_t centre_z = scale_project(chart->y, (float64_t)row);
                    float32_t top = scale_project(chart->z, value);
                    color_t base = mark->color;
                    if (options.color_channel)
                    {
                        base = _chart_channel_color(context(builder), options.diverging, value, chart->z.domain_minimum, chart->z.domain_maximum);
                    }
                    // the three faces a box shows from any one octant: the top and the two sides
                    // facing the eye. Drawing all six would be the same picture at three times the
                    // cost, since the other three are always behind them.
                    vector3_t eye = _chart3_eye(basis);
                    float32_t side_x = eye.x > 0.0f ? 1.0f : -1.0f;
                    float32_t side_z = eye.z > 0.0f ? 1.0f : -1.0f;
                    vector3_t corners[4] = {{centre_x - half_x, top, centre_z - half_z},
                                            {centre_x + half_x, top, centre_z - half_z},
                                            {centre_x + half_x, top, centre_z + half_z},
                                            {centre_x - half_x, top, centre_z + half_z}};
                    vector2_t face[4] = {_chart3_project_with(basis, corners[0]), _chart3_project_with(basis, corners[1]),
                                         _chart3_project_with(basis, corners[2]), _chart3_project_with(basis, corners[3])};
                    // the x-facing side
                    vector3_t sx[4] = {{centre_x + half_x * side_x, top, centre_z - half_z},
                                       {centre_x + half_x * side_x, top, centre_z + half_z},
                                       {centre_x + half_x * side_x, base_y, centre_z + half_z},
                                       {centre_x + half_x * side_x, base_y, centre_z - half_z}};
                    vector2_t sxq[4] = {_chart3_project_with(basis, sx[0]), _chart3_project_with(basis, sx[1]), _chart3_project_with(basis, sx[2]),
                                        _chart3_project_with(basis, sx[3])};
                    vector3_t sz[4] = {{centre_x - half_x, top, centre_z + half_z * side_z},
                                       {centre_x + half_x, top, centre_z + half_z * side_z},
                                       {centre_x + half_x, base_y, centre_z + half_z * side_z},
                                       {centre_x - half_x, base_y, centre_z + half_z * side_z}};
                    vector2_t szq[4] = {_chart3_project_with(basis, sz[0]), _chart3_project_with(basis, sz[1]), _chart3_project_with(basis, sz[2]),
                                        _chart3_project_with(basis, sz[3])};
                    add_convex(buffer, sxq, 4, solid(_chart3_shade(base, {side_x, 0.0f, 0.0f}, shading)));
                    add_convex(buffer, szq, 4, solid(_chart3_shade(base, {0.0f, 0.0f, side_z}, shading)));
                    add_convex(buffer, face, 4, solid(_chart3_shade(base, {0.0f, 1.0f, 0.0f}, shading)));
                }
            }
        }

        // A depth-sorted index list, shared by the point cloud, the path and the mesh. Sorted by
        // an insertion pass over a shell gap sequence: no allocation beyond the index array, and
        // the sizes here are thousands rather than millions.
        static void _sort_by_depth(uint32_t *order, float32_t *depth, uint32_t count)
        {
            for (uint32_t gap = count / 2; gap > 0; gap /= 2)
            {
                for (uint32_t index = gap; index < count; index++)
                {
                    uint32_t which = order[index];
                    float32_t key = depth[which];
                    uint32_t at = index;
                    while (at >= gap && depth[order[at - gap]] < key) // far first
                    {
                        order[at] = order[at - gap];
                        at -= gap;
                    }
                    order[at] = which;
                }
            }
        }

        static void _draw_scatter3(builder_t builder, chart3_t *chart, _chart_mark_t *mark, render_buffer_t buffer, const void *basis)
        {
            const scatter3_options_t options = *(const scatter3_options_t *)&mark->options;
            const series_t &series = mark->series;
            if (series.count == 0)
            {
                return;
            }
            allocator_t *scratch = allocator_temporary();
            uint32_t *order = allocate_array<uint32_t>(scratch, series.count);
            float32_t *depth = allocate_array<float32_t>(scratch, series.count);
            vector2_t *screen = allocate_array<vector2_t>(scratch, series.count);
            if (!order || !depth || !screen)
            {
                return;
            }
            float64_t size_low = 0.0;
            float64_t size_high = 1.0;
            if (options.size_channel)
            {
                series_extent(series, series.size, &size_low, &size_high);
            }
            for (uint32_t index = 0; index < series.count; index++)
            {
                chart_sample_t sample = {};
                _series_sample(series, index, &sample);
                vector3_t at = {scale_project(chart->x, sample.x), scale_project(chart->z, sample.high), scale_project(chart->y, sample.y)};
                screen[index] = _chart3_project_with(basis, at);
                depth[index] = _chart3_depth_with(basis, at);
                order[index] = index;
            }
            _sort_by_depth(order, depth, series.count);
            float32_t base_size = options.size > 0.0f ? options.size : 6.0f;
            float32_t minimum_size = options.minimum_size > 0.0f ? options.minimum_size : 4.0f;
            float32_t maximum_size = options.maximum_size > 0.0f ? options.maximum_size : 18.0f;
            for (uint32_t step = 0; step < series.count; step++)
            {
                uint32_t index = order[step];
                chart_sample_t sample = {};
                _series_sample(series, index, &sample);
                float32_t size = base_size;
                if (options.size_channel && size_high > size_low)
                {
                    float64_t t = (sample.size - size_low) / (size_high - size_low);
                    t = t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t);
                    // area, never radius, exactly as in the plane
                    size = (float32_t)sqrt((float64_t)minimum_size * minimum_size + t * ((float64_t)maximum_size * maximum_size - (float64_t)minimum_size * minimum_size));
                }
                color_t color = mark->color;
                if (options.color_channel)
                {
                    color = _chart_channel_color(context(builder), options.diverging, sample.high, chart->z.domain_minimum, chart->z.domain_maximum);
                }
                _draw_marker(buffer, options.shape, screen[index], size, color, 0.0f, {});
            }
        }

        static void _draw_line3(chart3_t *chart, _chart_mark_t *mark, render_buffer_t buffer, const void *basis)
        {
            const line3_options_t options = *(const line3_options_t *)&mark->options;
            const series_t &series = mark->series;
            if (series.count < 2)
            {
                return;
            }
            allocator_t *scratch = allocator_temporary();
            vector2_t *screen = allocate_array<vector2_t>(scratch, series.count);
            if (!screen)
            {
                return;
            }
            for (uint32_t index = 0; index < series.count; index++)
            {
                chart_sample_t sample = {};
                _series_sample(series, index, &sample);
                vector3_t at = {scale_project(chart->x, sample.x), scale_project(chart->z, sample.high), scale_project(chart->y, sample.y)};
                screen[index] = _chart3_project_with(basis, at);
            }
            add_stroke(buffer, screen, series.count,
                       {.width = points(options.width > 0.0f ? options.width : 1.5f), .cap = shapes::cap_t::round, .join = shapes::join_t::round, .paint = solid(mark->color)});
            if (options.markers)
            {
                for (uint32_t index = 0; index < series.count; index++)
                {
                    _draw_marker(buffer, marker_shape_t::circle, screen[index], 4.0f, mark->color, 0.0f, {});
                }
            }
        }

        static void _draw_mesh3(chart3_t *chart, _chart_mark_t *mark, render_buffer_t buffer, const void *basis)
        {
            const mesh3_options_t options = *(const mesh3_options_t *)&mark->options;
            const series_t &series = mark->series;
            uint32_t faces = series.count / 3;
            if (!faces)
            {
                return;
            }
            allocator_t *scratch = allocator_temporary();
            uint32_t *order = allocate_array<uint32_t>(scratch, faces);
            float32_t *depth = allocate_array<float32_t>(scratch, faces);
            if (!order || !depth)
            {
                return;
            }
            bool shading = !chart->_frame.options.no_shading;
            for (uint32_t face = 0; face < faces; face++)
            {
                float32_t sum = 0.0f;
                for (uint32_t corner = 0; corner < 3; corner++)
                {
                    uint32_t index = face * 3 + corner;
                    vector3_t at = {scale_project(chart->x, _series_read(series, series.x, index)), scale_project(chart->z, series_value(options.z_channel, index)),
                                    scale_project(chart->y, _series_read(series, series.y, index))};
                    sum += _chart3_depth_with(basis, at);
                }
                depth[face] = sum / 3.0f;
                order[face] = face;
            }
            _sort_by_depth(order, depth, faces);
            for (uint32_t step = 0; step < faces; step++)
            {
                uint32_t face = order[step];
                vector3_t corners[3];
                vector2_t screen[3];
                for (uint32_t corner = 0; corner < 3; corner++)
                {
                    uint32_t index = face * 3 + corner;
                    corners[corner] = {scale_project(chart->x, _series_read(series, series.x, index)), scale_project(chart->z, series_value(options.z_channel, index)),
                                       scale_project(chart->y, _series_read(series, series.y, index))};
                    screen[corner] = _chart3_project_with(basis, corners[corner]);
                }
                color_t shade = mark->color;
                if (!options.no_fill)
                {
                    vector3_t normal = vector3_cross(corners[1] - corners[0], corners[2] - corners[0]);
                    shade = _chart3_shade(mark->color, normal, shading);
                    add_convex(buffer, screen, 3, solid(shade));
                }
                if (options.wireframe || options.no_fill)
                {
                    vector2_t loop[4] = {screen[0], screen[1], screen[2], screen[0]};
                    add_stroke(buffer, loop, 4, {.width = pixels(1), .paint = solid(options.no_fill ? mark->color : _edge_over(shade))});
                }
            }
        }

        void _chart3_draw_mark(builder_t builder, chart3_t *chart, _chart_mark_t *mark, render_buffer_t buffer, const void *basis)
        {
            switch (mark->kind)
            {
            case _mark_kind_t::surface3:
                _draw_surface3(builder, chart, mark, buffer, basis);
                break;
            case _mark_kind_t::scatter3:
                _draw_scatter3(builder, chart, mark, buffer, basis);
                break;
            case _mark_kind_t::bar3:
                _draw_bar3(builder, chart, mark, buffer, basis);
                break;
            case _mark_kind_t::line3:
                _draw_line3(chart, mark, buffer, basis);
                break;
            case _mark_kind_t::mesh3:
                _draw_mesh3(chart, mark, buffer, basis);
                break;
            default:
                break;
            }
        }
    } // namespace ui
} // namespace pyco
