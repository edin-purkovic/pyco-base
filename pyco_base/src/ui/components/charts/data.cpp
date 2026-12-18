// pyco_base/src/ui/components/charts/data.cpp - the app's array, read in place.
//
// pyco base never owns a copy of a series and never allocates one. A channel is a pointer, a stride
// and a type - the vertex-attribute model, chosen for the same reason `graphics` uses it - so an
// app with an array of its own structs passes {&items[0].timestamp, sizeof(item_t), int64} and it
// is read where it lies. No copy, no container of pyco base's in the app's data path, and a
// `document` record's column or a memory-mapped file works unchanged.
//
// int64 is in the type list for one reason: a time axis's domain is epoch nanoseconds, and a
// float64 carries 9.0e15 of integer resolution against a modern epoch of 1.8e18.

#include "internal.h" // the charts' own, which is where the min/max pyramid is declared for the waveform to reach
#include <math.h>

namespace pyco
{
    namespace ui
    {
        static uint32_t _type_size(data_type_t type)
        {
            switch (type)
            {
            case data_type_t::float32:
                return 4;
            case data_type_t::float64:
                return 8;
            case data_type_t::int32:
                return 4;
            case data_type_t::int64:
                return 8;
            case data_type_t::uint32:
                return 4;
            case data_type_t::uint64:
                return 8;
            }
            return 4;
        }

        float64_t series_value(const channel_t &channel, uint32_t index)
        {
            if (!channel.data)
            {
                return 0.0;
            }
            uint32_t stride = channel.stride ? channel.stride : _type_size(channel.type);
            const uint8_t *at = (const uint8_t *)channel.data + (size_t)stride * index;
            switch (channel.type)
            {
            case data_type_t::float32:
                return (float64_t) * (const float32_t *)at;
            case data_type_t::float64:
                return *(const float64_t *)at;
            case data_type_t::int32:
                return (float64_t) * (const int32_t *)at;
            case data_type_t::int64:
                return (float64_t) * (const int64_t *)at;
            case data_type_t::uint32:
                return (float64_t) * (const uint32_t *)at;
            case data_type_t::uint64:
                return (float64_t) * (const uint64_t *)at;
            }
            return 0.0;
        }

        // An int64 channel read without going through a float64 first: a time axis needs the low
        // bits a double would have dropped.
        int64_t _series_time(const channel_t &channel, uint32_t index)
        {
            if (!channel.data)
            {
                return 0;
            }
            uint32_t stride = channel.stride ? channel.stride : _type_size(channel.type);
            const uint8_t *at = (const uint8_t *)channel.data + (size_t)stride * index;
            switch (channel.type)
            {
            case data_type_t::int64:
                return *(const int64_t *)at;
            case data_type_t::uint64:
                return (int64_t)*(const uint64_t *)at;
            case data_type_t::int32:
                return (int64_t)*(const int32_t *)at;
            case data_type_t::uint32:
                return (int64_t)*(const uint32_t *)at;
            default:
                break;
            }
            return (int64_t)series_value(channel, index);
        }

        bool _series_sample(const series_t &series, uint32_t index, chart_sample_t *out)
        {
            if (series.sample)
            {
                return series.sample(series.user_data, index, out);
            }
            out->x = series.x.data ? series_value(series.x, index) : (float64_t)index;
            out->nanoseconds = series.x.data ? _series_time(series.x, index) : (int64_t)index;
            out->y = series_value(series.y, index);
            out->low = series.low.data ? series_value(series.low, index) : 0.0;
            out->high = series.high.data ? series_value(series.high, index) : 0.0;
            out->open = series.open.data ? series_value(series.open, index) : 0.0;
            out->size = series.size.data ? series_value(series.size, index) : 0.0;
            out->color = series.color.data ? series_value(series.color, index) : 0.0;
            return true;
        }

        // Whether a channel is one of the series' own seven, which a sample has a field for - asked by
        // address, so a caller hands the series' own member and not a copy of it.
        static bool _series_owns(const series_t &series, const channel_t &channel)
        {
            return &channel == &series.x || &channel == &series.y || &channel == &series.low || &channel == &series.high || &channel == &series.open ||
                   &channel == &series.size || &channel == &series.color;
        }

        // the field a sample keeps one of its series' channels in
        static float64_t _sample_field(const series_t &series, const channel_t &channel, const chart_sample_t &sample)
        {
            if (&channel == &series.x)
            {
                return sample.x;
            }
            if (&channel == &series.low)
            {
                return sample.low;
            }
            if (&channel == &series.high)
            {
                return sample.high;
            }
            if (&channel == &series.open)
            {
                return sample.open;
            }
            if (&channel == &series.size)
            {
                return sample.size;
            }
            if (&channel == &series.color)
            {
                return sample.color;
            }
            return sample.y;
        }

        bool _series_carries(const series_t &series, const channel_t &channel) { return channel.data || (series.sample && _series_owns(series, channel)); }

        float64_t _series_read(const series_t &series, const channel_t &channel, uint32_t index)
        {
            if (series.sample && _series_owns(series, channel))
            {
                chart_sample_t sample = {};
                return series.sample(series.user_data, index, &sample) ? _sample_field(series, channel, sample) : NAN;
            }
            return series_value(channel, index);
        }

        float64_t _series_x(const series_t &series, uint32_t index)
        {
            if (series.sample || series.x.data)
            {
                return _series_read(series, series.x, index);
            }
            return (float64_t)index;
        }

        // ---- the min/max pyramid -----------------------------------------------------------------
        // Declared in internal.h, where the waveform reaches it too. Building is one pass over the
        // values, O(n); a query descends to the coarsest blocks inside its range. That is the whole
        // promise of the charts: **the cost of drawing a line must not depend on how long it is**
        // - and now a sound's.
        //
        // A pyramid lives in the ui state store under its owner's id with a **release hook** - the
        // rule a field's text::editor_t already follows, because it owns allocations the store cannot
        // see and a while_declared entry that expires without a hook leaks all of it - and its owner
        // keys it on everything it derives from, never invalidating it by hand. That is the rule the
        // highlighter's watermark, the find list's built_key and the fold index all follow: a derived
        // structure states its own freshness rule where the rule lives.

        float64_t _minmax_value(const _minmax_source_t &source, uint32_t index)
        {
            if (source.average <= 1)
            {
                return series_value(source.channel, index);
            }
            // a mixed lane: the entry's values laid one after another, averaged - no copy of the mix
            const channel_t &channel = source.channel;
            uint32_t width = _type_size(channel.type);
            uint32_t stride = channel.stride ? channel.stride : width;
            float64_t sum = 0.0;
            for (uint32_t value = 0; value < source.average; value++)
            {
                channel_t one = channel;
                one.data = (const uint8_t *)channel.data + (size_t)stride * index + (size_t)width * value;
                sum += series_value(one, 0);
            }
            return sum / (float64_t)source.average;
        }

        void _minmax_pyramid_free(_minmax_pyramid_t *pyramid)
        {
            for (uint32_t level = 0; level < pyramid->level_count; level++)
            {
                _minmax_level_t &one = pyramid->levels[level];
                pyco::free(pyramid->allocator, one.minimum, sizeof(uint32_t) * one.length);
                pyco::free(pyramid->allocator, one.maximum, sizeof(uint32_t) * one.length);
                pyco::free(pyramid->allocator, one.squares, sizeof(float64_t) * one.length);
                one = {};
            }
            pyramid->level_count = 0;
            pyramid->root_valid = false;
        }

        size_t _minmax_pyramid_bytes(const _minmax_pyramid_t &pyramid)
        {
            size_t bytes = 0;
            for (uint32_t level = 0; level < pyramid.level_count; level++)
            {
                const _minmax_level_t &one = pyramid.levels[level];
                bytes += (size_t)one.length * (2 * sizeof(uint32_t) + (one.squares ? sizeof(float64_t) : 0));
            }
            return bytes;
        }

        // A non-finite value is not an extreme of anything: it is a gap, and a block of nothing but
        // gaps reports its first index, whose value the reader then finds non-finite and skips.
        // On a tie the earlier index wins, which is what keeps a flat run's order stable.
        static uint32_t _lower_of(const _minmax_source_t &source, uint32_t first, uint32_t second)
        {
            float64_t a = _minmax_value(source, first);
            float64_t b = _minmax_value(source, second);
            if (!isfinite(a))
            {
                return second;
            }
            if (!isfinite(b))
            {
                return first;
            }
            return b < a ? second : first;
        }

        static uint32_t _higher_of(const _minmax_source_t &source, uint32_t first, uint32_t second)
        {
            float64_t a = _minmax_value(source, first);
            float64_t b = _minmax_value(source, second);
            if (!isfinite(a))
            {
                return second;
            }
            if (!isfinite(b))
            {
                return first;
            }
            return b > a ? second : first;
        }

        static float64_t _square_of(float64_t value) { return isfinite(value) ? value * value : 0.0; }

        bool _minmax_pyramid_build(_minmax_pyramid_t *pyramid, const _minmax_source_t &source, uint64_t version, uint32_t base, bool squares, allocator_t *allocator)
        {
            _minmax_pyramid_free(pyramid);
            pyramid->allocator = allocator;
            pyramid->version = version;
            pyramid->count = source.count;
            pyramid->base = base;
            uint32_t block = 1u << base;
            if (source.count < 2 || base == 0 || base > 16)
            {
                return true; // nothing to build: a run this short is read directly
            }
            bool complete = true;
            uint32_t length = (uint32_t)(((uint64_t)source.count + block - 1) / block);
            uint32_t level = 0;
            const _minmax_level_t *previous = nullptr;
            while (level < CHART_PYRAMID_LEVELS)
            {
                uint32_t *minimum = allocate_array<uint32_t>(allocator, length);
                uint32_t *maximum = allocate_array<uint32_t>(allocator, length);
                float64_t *sums = squares ? allocate_array<float64_t>(allocator, length) : nullptr;
                if (!minimum || !maximum || (squares && !sums))
                {
                    pyco::free(allocator, minimum, sizeof(uint32_t) * length);
                    pyco::free(allocator, maximum, sizeof(uint32_t) * length);
                    pyco::free(allocator, sums, sizeof(float64_t) * length);
                    complete = false;
                    break;
                }
                for (uint32_t index = 0; index < length; index++)
                {
                    if (level == 0)
                    {
                        // A block of the values themselves, each read **once**: the running extremes
                        // are kept with their values rather than asked of _lower_of, which reads both
                        // of its values again every time - five reads a value, and a ten-minute stereo
                        // sound is fifty-eight million of them. The answer is _lower_of's exactly,
                        // ties and gaps included: a gap is replaced by whatever follows it, and a
                        // finite value only by a strictly smaller one.
                        uint32_t first = index * block;
                        uint32_t last = first + block < source.count ? first + block : source.count;
                        uint32_t lowest = first;
                        uint32_t highest = first;
                        float64_t lowest_value = _minmax_value(source, first);
                        float64_t highest_value = lowest_value;
                        float64_t sum = _square_of(lowest_value);
                        for (uint32_t at = first + 1; at < last; at++)
                        {
                            float64_t value = _minmax_value(source, at);
                            bool finite = isfinite(value);
                            if (!isfinite(lowest_value) || (finite && value < lowest_value))
                            {
                                lowest = at;
                                lowest_value = value;
                            }
                            if (!isfinite(highest_value) || (finite && value > highest_value))
                            {
                                highest = at;
                                highest_value = value;
                            }
                            sum += _square_of(value);
                        }
                        minimum[index] = lowest;
                        maximum[index] = highest;
                        if (squares)
                        {
                            sums[index] = sum;
                        }
                    }
                    else
                    {
                        // a pair of the level below's blocks
                        uint32_t left = index * 2;
                        uint32_t right = left + 1 < previous->length ? left + 1 : left;
                        minimum[index] = _lower_of(source, previous->minimum[left], previous->minimum[right]);
                        maximum[index] = _higher_of(source, previous->maximum[left], previous->maximum[right]);
                        if (squares)
                        {
                            sums[index] = previous->squares[left] + (right != left ? previous->squares[right] : 0.0);
                        }
                    }
                }
                pyramid->levels[level] = {minimum, maximum, sums, length};
                previous = &pyramid->levels[level];
                pyramid->level_count = level + 1;
                if (length == 1)
                {
                    pyramid->root_minimum = minimum[0];
                    pyramid->root_maximum = maximum[0];
                    pyramid->root_valid = true;
                    break;
                }
                length = (length + 1) / 2;
                level++;
            }
            return complete;
        }

        // The extremes of [first, last) as **indices**, and the sum of the squares when asked, by
        // descending to the coarsest level whose blocks lie wholly inside the range and reading the
        // values at its ragged ends directly.
        bool _minmax_pyramid_query(const _minmax_pyramid_t *pyramid, const _minmax_source_t &source, uint32_t first, uint32_t last, uint32_t *out_minimum, uint32_t *out_maximum,
                                   float64_t *out_squares)
        {
            if (!pyramid || first >= last || last > source.count || pyramid->level_count == 0)
            {
                return false;
            }
            bool with_squares = out_squares && pyramid->levels[0].squares;
            bool any = false;
            uint32_t lowest = first;
            uint32_t highest = first;
            float64_t sum = 0.0;
            uint32_t at = first;
            while (at < last)
            {
                uint32_t chosen = 0;
                uint32_t span = 1;
                for (uint32_t level = 0; level < pyramid->level_count; level++)
                {
                    uint32_t level_span = 1u << (pyramid->base + level);
                    if ((at % level_span) != 0 || (uint64_t)at + level_span > last)
                    {
                        break;
                    }
                    chosen = level + 1;
                    span = level_span;
                }
                uint32_t block_minimum = 0;
                uint32_t block_maximum = 0;
                if (chosen == 0)
                {
                    block_minimum = at;
                    block_maximum = at;
                    if (with_squares)
                    {
                        sum += _square_of(_minmax_value(source, at));
                    }
                    at++;
                }
                else
                {
                    const _minmax_level_t &level = pyramid->levels[chosen - 1];
                    uint32_t block = at / span;
                    if (block >= level.length)
                    {
                        break;
                    }
                    block_minimum = level.minimum[block];
                    block_maximum = level.maximum[block];
                    if (with_squares)
                    {
                        sum += level.squares[block];
                    }
                    at += span;
                }
                if (!isfinite(_minmax_value(source, block_minimum)) && !isfinite(_minmax_value(source, block_maximum)))
                {
                    continue;
                }
                lowest = any ? _lower_of(source, lowest, block_minimum) : block_minimum;
                highest = any ? _higher_of(source, highest, block_maximum) : block_maximum;
                any = true;
            }
            if (!any)
            {
                return false;
            }
            *out_minimum = lowest;
            *out_maximum = highest;
            if (out_squares)
            {
                *out_squares = sum;
            }
            return true;
        }

        // A chart's series as a pyramid's source: its y channel, read in place.
        static _minmax_source_t _chart_source(const series_t &series) { return {series.y, series.count, 1}; }

        // ---- the nearest-sample grid ---------------------------------------------------------
        // A pick on an **unordered** series - a cloud, which has no x ordering to binary-search -
        // is "the nearest in screen space within a small radius", and a uniform grid is what that
        // question is best served by. A k-d tree is merely adequate at it and costs a build.
        //
        // The grid is built in **data** space over the series' own bounding box, not in pixels.
        // That is the decision worth stating: a pixel-space grid would have to be rebuilt on every
        // zoom, every pan and every resize - O(n) each time, which is exactly the cost the pyramid
        // exists to avoid - while a data-space one is built once and the *query* maps the pointer's
        // pixel tolerance into data space instead, which is two divisions.

        constexpr uint32_t GRID_MAXIMUM_SIDE = 96;

        struct _grid_t
        {
            allocator_t *allocator;
            uint64_t version;
            uint32_t count;
            uint32_t side; // cells per axis; 0 = none
            float64_t x_minimum, x_maximum, y_minimum, y_maximum;
            uint32_t *starts;  // side * side + 1, a prefix sum
            uint32_t *indices; // count, bucketed
        };

        static void _grid_free(_grid_t *grid)
        {
            if (grid->starts)
            {
                pyco::free(grid->allocator, grid->starts, sizeof(uint32_t) * (grid->side * grid->side + 1));
            }
            if (grid->indices)
            {
                pyco::free(grid->allocator, grid->indices, sizeof(uint32_t) * grid->count);
            }
            grid->starts = nullptr;
            grid->indices = nullptr;
            grid->side = 0;
        }

        static uint32_t _grid_cell(const _grid_t *grid, float64_t x, float64_t y)
        {
            float64_t span_x = grid->x_maximum - grid->x_minimum;
            float64_t span_y = grid->y_maximum - grid->y_minimum;
            uint32_t column = span_x > 0.0 ? (uint32_t)((x - grid->x_minimum) / span_x * (float64_t)grid->side) : 0;
            uint32_t row = span_y > 0.0 ? (uint32_t)((y - grid->y_minimum) / span_y * (float64_t)grid->side) : 0;
            column = column >= grid->side ? grid->side - 1 : column;
            row = row >= grid->side ? grid->side - 1 : row;
            return row * grid->side + column;
        }

        static void _grid_build(_grid_t *grid, const series_t &series, allocator_t *allocator)
        {
            _grid_free(grid);
            grid->allocator = allocator;
            grid->version = series.version;
            grid->count = series.count;
            if (series.count < CHART_DECIMATION_MINIMUM || series.sample)
            {
                return;
            }
            if (!series_extent(series, series.x, &grid->x_minimum, &grid->x_maximum) ||
                !series_extent(series, series.y, &grid->y_minimum, &grid->y_maximum))
            {
                return;
            }
            // about eight samples a cell, capped either way
            uint32_t side = 1;
            while (side * side * 8 < series.count && side < GRID_MAXIMUM_SIDE)
            {
                side++;
            }
            uint32_t cells = side * side;
            grid->starts = allocate_array<uint32_t>(allocator, cells + 1);
            grid->indices = allocate_array<uint32_t>(allocator, series.count);
            if (!grid->starts || !grid->indices)
            {
                _grid_free(grid);
                return;
            }
            grid->side = side;
            // counting sort into the buckets: one pass to count, one to place
            for (uint32_t index = 0; index < series.count; index++)
            {
                float64_t x = series.x.data ? series_value(series.x, index) : (float64_t)index;
                float64_t y = series_value(series.y, index);
                if (!isfinite(x) || !isfinite(y))
                {
                    continue;
                }
                grid->starts[_grid_cell(grid, x, y) + 1]++;
            }
            for (uint32_t cell = 0; cell < cells; cell++)
            {
                grid->starts[cell + 1] += grid->starts[cell];
            }
            uint32_t *cursor = allocate_array<uint32_t>(allocator_temporary(), cells);
            if (!cursor)
            {
                _grid_free(grid);
                return;
            }
            for (uint32_t index = 0; index < series.count; index++)
            {
                float64_t x = series.x.data ? series_value(series.x, index) : (float64_t)index;
                float64_t y = series_value(series.y, index);
                if (!isfinite(x) || !isfinite(y))
                {
                    continue;
                }
                uint32_t cell = _grid_cell(grid, x, y);
                grid->indices[grid->starts[cell] + cursor[cell]] = index;
                cursor[cell]++;
            }
        }

        // The samples within `radius` of (x, y) in data space, as cell index ranges. The caller
        // measures the actual distance in pixels, which is the space the question was asked in.
        bool _chart_grid_near(const void *grid_pointer, float64_t x, float64_t y, float64_t radius_x, float64_t radius_y,
                              const uint32_t **indices, uint32_t *first, uint32_t *last, uint32_t *cell_cursor)
        {
            const _grid_t *grid = (const _grid_t *)grid_pointer;
            if (!grid || grid->side == 0)
            {
                return false;
            }
            float64_t span_x = grid->x_maximum - grid->x_minimum;
            float64_t span_y = grid->y_maximum - grid->y_minimum;
            int32_t low_column = span_x > 0.0 ? (int32_t)((x - radius_x - grid->x_minimum) / span_x * (float64_t)grid->side) : 0;
            int32_t high_column = span_x > 0.0 ? (int32_t)((x + radius_x - grid->x_minimum) / span_x * (float64_t)grid->side) : 0;
            int32_t low_row = span_y > 0.0 ? (int32_t)((y - radius_y - grid->y_minimum) / span_y * (float64_t)grid->side) : 0;
            int32_t high_row = span_y > 0.0 ? (int32_t)((y + radius_y - grid->y_minimum) / span_y * (float64_t)grid->side) : 0;
            low_column = low_column < 0 ? 0 : low_column;
            low_row = low_row < 0 ? 0 : low_row;
            high_column = high_column >= (int32_t)grid->side ? (int32_t)grid->side - 1 : high_column;
            high_row = high_row >= (int32_t)grid->side ? (int32_t)grid->side - 1 : high_row;
            if (low_column > high_column || low_row > high_row)
            {
                return false;
            }
            // one cell at a time, driven by the caller's cursor: a flat iteration over a rectangle
            // of cells, with no allocation and nothing to free
            uint32_t width = (uint32_t)(high_column - low_column + 1);
            uint32_t height = (uint32_t)(high_row - low_row + 1);
            if (*cell_cursor >= width * height)
            {
                return false;
            }
            uint32_t cell = (uint32_t)(low_row + (int32_t)(*cell_cursor / width)) * grid->side + (uint32_t)(low_column + (int32_t)(*cell_cursor % width));
            (*cell_cursor)++;
            *indices = grid->indices;
            *first = grid->starts[cell];
            *last = grid->starts[cell + 1];
            return true;
        }

        // ---- where the pyramids live -------------------------------------------------------------
        // **One entry per chart, under the chart element's own id**, holding an array with a slot
        // per mark - not one entry per mark under a derived id. Two rules force that shape and each
        // of them is a documented trap:
        //
        //   a `while_declared` entry outlives only an id that was **declared as an element** that
        //   frame, and a derived id has no element - so a per-mark entry is swept every frame and
        //   rebuilt every frame, which is exactly what it did: the pyramid took as long to build as
        //   the whole frame took to draw, and a million-point line stayed linear after its drawing
        //   had already been made logarithmic;
        //
        //   and one writer per entry per frame, or one of them is thrown away - so the set is
        //   written **once**, in end_chart, rather than once per mark.
        //
        // Writing it in end_chart is also where it belongs: the fit reads the roots, and the fit is
        // part of the draw phase. `persistent` would solve the sweeping and leak instead, since a
        // chart that stops being drawn would keep its pyramids until the context died.

        struct _pyramid_set_t
        {
            allocator_t *allocator;
            _minmax_pyramid_t *pyramids;
            _grid_t *grids; // one per slot, for the marks whose pick is a cloud's
            uint32_t length;
        };

        static void _pyramid_set_release(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data);
            _pyramid_set_t *set = (_pyramid_set_t *)value;
            if (!set || (!set->pyramids && !set->grids))
            {
                return;
            }
            for (uint32_t index = 0; index < set->length; index++)
            {
                _minmax_pyramid_free(&set->pyramids[index]);
                if (set->grids)
                {
                    _grid_free(&set->grids[index]);
                }
            }
            pyco::free(set->allocator, set->pyramids, sizeof(_minmax_pyramid_t) * set->length);
            pyco::free(set->allocator, set->grids, sizeof(_grid_t) * set->length);
            set->pyramids = nullptr;
            set->grids = nullptr;
            set->length = 0;
        }

        // Called once per frame by end_chart, with every mark already recorded. Returns the set so
        // the caller can hand each mark its own; a mark that does not qualify gets null and takes
        // the direct path, which is what CHART_DECIMATION_MINIMUM is for.
        void *_chart_pyramids(builder_t builder, uint64_t chart_id, const series_t *series, uint32_t count, const void **out)
        {
            state_kind_t kind = register_state(context(builder), "chart.pyramids", sizeof(_pyramid_set_t), alignof(_pyramid_set_t),
                                               state_lifetime_t::while_declared, _pyramid_set_release, nullptr);
            _pyramid_set_t *set = (_pyramid_set_t *)write_state(builder, chart_id, kind);
            if (!set)
            {
                for (uint32_t index = 0; index < count; index++)
                {
                    out[index] = nullptr;
                }
                return nullptr;
            }
            allocator_t *store_allocator = allocator(context(builder));
            if (set->length < count)
            {
                _minmax_pyramid_t *grown = allocate_array<_minmax_pyramid_t>(store_allocator, count);
                _grid_t *grown_grids = allocate_array<_grid_t>(store_allocator, count);
                if (!grown || !grown_grids)
                {
                    for (uint32_t index = 0; index < count; index++)
                    {
                        out[index] = nullptr;
                    }
                    return nullptr;
                }
                for (uint32_t index = 0; index < set->length; index++)
                {
                    grown[index] = set->pyramids[index];
                    grown_grids[index] = set->grids[index];
                }
                pyco::free(store_allocator, set->pyramids, sizeof(_minmax_pyramid_t) * set->length);
                pyco::free(store_allocator, set->grids, sizeof(_grid_t) * set->length);
                set->pyramids = grown;
                set->grids = grown_grids;
                set->length = count;
            }
            set->allocator = store_allocator;
            for (uint32_t index = 0; index < count; index++)
            {
                const series_t &one = series[index];
                _minmax_pyramid_t *pyramid = &set->pyramids[index];
                if (one.count < CHART_DECIMATION_MINIMUM || one.sample || !one.y.data)
                {
                    // a pyramid over a few hundred points costs more to build than the walk it
                    // would replace; a slot that held one for a series that has shrunk gives it back
                    if (pyramid->level_count)
                    {
                        _minmax_pyramid_free(pyramid);
                    }
                    out[index] = nullptr;
                    continue;
                }
                // Keyed on **both** things it derives from, and never invalidated by hand - the rule
                // the highlighter's watermark, the find list's built_key and the fold index follow.
                if (pyramid->level_count == 0 || pyramid->version != one.version || pyramid->count != one.count)
                {
                    _minmax_pyramid_build(pyramid, _chart_source(one), one.version, 1, false, store_allocator);
                }
                out[index] = pyramid;
            }
            return set;
        }

        // The grid for one mark, built on the same key and given back by the same release hook. A
        // mark asks for one only when its series is unordered and large: an ordered series
        // binary-searches, and a small one is walked outright.
        const void *_chart_grid_for(void *set_pointer, uint32_t index, const series_t &series)
        {
            _pyramid_set_t *set = (_pyramid_set_t *)set_pointer;
            if (!set || !set->grids || index >= set->length)
            {
                return nullptr;
            }
            _grid_t *grid = &set->grids[index];
            if (series.count < CHART_DECIMATION_MINIMUM || series.sample || series.ordered || !series.y.data)
            {
                if (grid->side)
                {
                    _grid_free(grid);
                }
                return nullptr;
            }
            if (grid->side == 0 || grid->version != series.version || grid->count != series.count)
            {
                _grid_build(grid, series, set->allocator);
            }
            return grid->side ? grid : nullptr;
        }

        bool _chart_pyramid_extent(const void *pyramid, const series_t &series, float64_t *minimum, float64_t *maximum)
        {
            const _minmax_pyramid_t *built = (const _minmax_pyramid_t *)pyramid;
            if (!built || !built->root_valid)
            {
                return false;
            }
            *minimum = series_value(series.y, built->root_minimum);
            *maximum = series_value(series.y, built->root_maximum);
            return isfinite(*minimum) && isfinite(*maximum);
        }

        bool _chart_pyramid_column(const void *pyramid, const series_t &series, uint32_t first, uint32_t last, uint32_t *minimum_index, uint32_t *maximum_index)
        {
            if (!pyramid)
            {
                return false;
            }
            return _minmax_pyramid_query((const _minmax_pyramid_t *)pyramid, _chart_source(series), first, last, minimum_index, maximum_index, nullptr);
        }

        // For tests/core: build a throwaway pyramid over a series and query one range through it.
        // The pyramid's correctness claim is that the indices it returns are the true argmin and
        // argmax of the range - the *indices*, because that is what preserves the order the two
        // occurred in, and emitting the minimum before the maximum unconditionally makes a peak
        // read as a notch. Asserting it against a brute-force scan is the only way to say so.
        bool _chart_pyramid_probe(const series_t &series, uint32_t first, uint32_t last, uint32_t *minimum_index, uint32_t *maximum_index, allocator_t *allocator)
        {
            _minmax_pyramid_t pyramid = {};
            _minmax_pyramid_build(&pyramid, _chart_source(series), series.version, 1, false, allocator);
            bool found = _minmax_pyramid_query(&pyramid, _chart_source(series), first, last, minimum_index, maximum_index, nullptr);
            _minmax_pyramid_free(&pyramid);
            return found;
        }

        // The extent of one channel. Non-finite values are skipped rather than poisoning the fit:
        // a NaN in a series is a gap (line_options_t::gaps), not an axis that cannot be drawn. A
        // callback series answers for its own channels from the sample's field for each - it answered
        // x's for x and y's for every other, so a callback series' low, high, open, size and color
        // were all fitted to its y: a gantt's dates, a floating bar's ends, a candle's open and a
        // scatter's two channels.
        bool series_extent(const series_t &series, const channel_t &channel, float64_t *minimum, float64_t *maximum)
        {
            if (!minimum || !maximum || series.count == 0)
            {
                return false;
            }
            bool any = false;
            float64_t low = 0.0;
            float64_t high = 0.0;
            if (series.sample && _series_owns(series, channel))
            {
                for (uint32_t index = 0; index < series.count; index++)
                {
                    chart_sample_t sample = {};
                    if (!series.sample(series.user_data, index, &sample))
                    {
                        continue;
                    }
                    float64_t value = _sample_field(series, channel, sample);
                    if (!isfinite(value))
                    {
                        continue;
                    }
                    low = !any || value < low ? value : low;
                    high = !any || value > high ? value : high;
                    any = true;
                }
            }
            else if (!channel.data)
            {
                // an absent x channel is the sample index, whose extent is known without a pass
                if (&channel == &series.x)
                {
                    *minimum = 0.0;
                    *maximum = (float64_t)(series.count - 1);
                    return true;
                }
                return false;
            }
            else if (&channel == &series.x && series.ordered)
            {
                // An ordered series' x extent is its two ends, and saying so is the difference
                // between a fit that is O(1) and one that is a pass over the whole series every
                // frame - which is what kept a million-point line linear after the pyramid had
                // already made its *drawing* logarithmic.
                float64_t first_value = series_value(channel, 0);
                float64_t last_value = series_value(channel, series.count - 1);
                if (isfinite(first_value) && isfinite(last_value))
                {
                    *minimum = first_value < last_value ? first_value : last_value;
                    *maximum = first_value < last_value ? last_value : first_value;
                    return true;
                }
            }
            else
            {
                for (uint32_t index = 0; index < series.count; index++)
                {
                    float64_t value = series_value(channel, index);
                    if (!isfinite(value))
                    {
                        continue;
                    }
                    low = !any || value < low ? value : low;
                    high = !any || value > high ? value : high;
                    any = true;
                }
            }
            if (!any)
            {
                return false;
            }
            *minimum = low;
            *maximum = high;
            return true;
        }
    } // namespace ui
} // namespace pyco
