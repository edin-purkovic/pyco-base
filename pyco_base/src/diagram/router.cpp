// pyco_base/src/diagram/router.cpp - right-angle routes round the nodes.
//
// **Three passes, in the shape libavoid made the standard** (Wybrow, Marriott and Stuckey,
// "Orthogonal Connector Routing", 2009). **Route**: each connector by A* on length plus a penalty
// a bend over an orthogonal visibility graph that is never built whole - the lines through every
// obstacle's grown edges and the connector's own ends, an edge between two neighbouring lines
// asked whether an obstacle's inside lies on it as the search reaches it. **Nudge**: where routes
// of different nets run on one line over a stretch they are ordered across it to cross least, by
// where their paths go either side, and spread apart by one VPSC solve per axis.
// **Mark**: a hop where two nets cross, a dot where one net's wires part.
//
// **Exact where a tie can be decided**: a cost is length and bends in a fixed point of 1/256 of a
// unit - every coordinate a search turns on is turned into it once, so two paths of one cost are
// one integer - and a tie between two states is decided by where they stand. **A route is a
// function of its ends and the obstacles meeting its region**, which is what lets a change outside
// that region leave it as it is, to the bit: a first search over every line finds the cost C, and
// the route is a second search over the lines of the obstacles meeting region(C) and the ends' own
// alone - a far obstacle's line crossing the region would only add a tie of equal cost, and move it.

#include "internal.h"
#include <math.h>
#include <stdlib.h>

namespace pyco
{
    namespace diagram
    {
        // ---- what everything here stands on -------------------------------------------------

        static constexpr uint32_t _EAST = 0;  // +x
        static constexpr uint32_t _WEST = 1;  // -x
        static constexpr uint32_t _SOUTH = 2; // +y
        static constexpr uint32_t _NORTH = 3; // -y
        static constexpr uint32_t _FREE = 4;  // no direction: a free end
        static constexpr int64_t _NO_COST = INT64_MAX;
        static constexpr float64_t _FIXED_SCALE = 256.0;    // the cost's fixed point: 1/256 of a unit
        static constexpr float64_t _WALL_WEIGHT = INFINITY; // a wall a segment may not pass: a fixed variable of the solve, held where it stands to the bit, and so is all held against it
        static constexpr uint32_t _NUDGE_TRIES = 24;        // the spacing halved at most this many times where a channel is short of room
        static constexpr float64_t _HAIR = 1e-6;            // a hair, a share of the spacing: the least an order fits by and a stand sends a member off its line by - over the spacing the last try is made at, 2^-23 of it, so an order that fits by hairs is met by that try at the latest
        static constexpr uint64_t _NO_STATE = ~0ull;
        static constexpr uint32_t _NONE = 0xffffffffu;

        // ---- the latch ----------------------------------------------------------

        static void *_latch_allocate(void *user_data, size_t size, size_t alignment)
        {
            _latch_t *latch = (_latch_t *)user_data;
            void *block = allocate(latch->backing, size, alignment);
            if (!block && size)
            {
                latch->refused = true;
            }
            return block;
        }

        static void *_latch_reallocate(void *user_data, void *pointer, size_t old_size, size_t new_size, size_t alignment)
        {
            _latch_t *latch = (_latch_t *)user_data;
            void *block = reallocate(latch->backing, pointer, old_size, new_size, alignment);
            if (!block && new_size)
            {
                latch->refused = true;
            }
            return block;
        }

        static void _latch_free(void *user_data, void *pointer, size_t size)
        {
            free(((_latch_t *)user_data)->backing, pointer, size);
        }

        void _latch_init(_latch_t *latch, allocator_t *backing)
        {
            latch->backing = backing ? backing : allocator_default();
            latch->rooms = {_latch_allocate, _latch_reallocate, _latch_free, latch};
            latch->refused = false;
            latch->channel_too_large = false;
        }

        static uint32_t _opposite(uint32_t direction)
        {
            return direction ^ 1u;
        }

        static uint32_t _left_of(uint32_t direction) // walking `direction` on the screen, y down
        {
            switch (direction)
            {
            case _EAST:
                return _NORTH;
            case _SOUTH:
                return _EAST;
            case _WEST:
                return _SOUTH;
            case _NORTH:
                return _WEST;
            }
            return _FREE;
        }

        static uint32_t _normal(side_t side)
        {
            switch (side)
            {
            case side_t::left:
                return _WEST;
            case side_t::right:
                return _EAST;
            case side_t::top:
                return _NORTH;
            case side_t::bottom:
                return _SOUTH;
            case side_t::automatic:
                break;
            }
            return _FREE;
        }

        static int64_t _fixed(float64_t value)
        {
            // rounded as `llround` rounds - half away from zero - through the pixel boundary: held to what a
            // double counts whole, 2^53, past which the fixed point is exact no longer anyway; a NaN is 0
            int64_t fixed = 0;
            float_to_integer(round(value * _FIXED_SCALE), -((int64_t)1 << 53), (int64_t)1 << 53, &fixed);
            return fixed;
        }

        static int64_t _absolute(int64_t value)
        {
            return value < 0 ? -value : value;
        }

        static uint32_t _direction_of(route_point_t from, route_point_t to)
        {
            if (from.y == to.y)
            {
                return to.x > from.x ? _EAST : _WEST;
            }
            return to.y > from.y ? _SOUTH : _NORTH;
        }

        // A stable sort of indices by a test the caller hands it - qsort has no context, and the
        // order of equal items must not be the platform's.
        typedef bool (*_before_t)(const void *context, uint32_t first, uint32_t second);
        // A stable merge sort of `items`. **Its scratch refused**, false with the items as they were.
        static bool _sort(allocator_t *allocator, uint32_t *items, uint32_t count, const void *context, _before_t before)
        {
            if (count < 2)
            {
                return true;
            }
            uint32_t *scratch = allocate_array<uint32_t>(allocator, count);
            if (!scratch)
            {
                return false;
            }
            uint32_t *from = items;
            uint32_t *to = scratch;
            for (uint32_t width = 1; width < count; width *= 2)
            {
                for (uint32_t start = 0; start < count; start += 2 * width)
                {
                    uint32_t middle = start + width < count ? start + width : count;
                    uint32_t end = start + 2 * width < count ? start + 2 * width : count;
                    uint32_t left = start;
                    uint32_t right = middle;
                    uint32_t out = start;
                    while (left < middle && right < end)
                    {
                        to[out++] = before(context, from[right], from[left]) ? from[right++] : from[left++];
                    }
                    while (left < middle)
                    {
                        to[out++] = from[left++];
                    }
                    while (right < end)
                    {
                        to[out++] = from[right++];
                    }
                }
                uint32_t *swap = from;
                from = to;
                to = swap;
            }
            if (from != items)
            {
                memcpy(items, from, sizeof(uint32_t) * count);
            }
            free(allocator, scratch, sizeof(uint32_t) * count);
            return true;
        }

        struct _rect_t // closed; an obstacle grown by the margin and rounded outward to the grid
        {
            float64_t left, top, right, bottom;
        };

        static bool _holds(const _rect_t &rect, float64_t x, float64_t y) // strictly inside
        {
            return rect.left < x && x < rect.right && rect.top < y && y < rect.bottom;
        }

        // The least |s - v| + |v - t| for v in [low, high]: the region's own measure, one axis.
        static int64_t _detour(int64_t s, int64_t t, int64_t low, int64_t high)
        {
            int64_t a = s < t ? s : t;
            int64_t b = s < t ? t : s;
            int64_t v = 0;
            if (high < a)
            {
                v = high;
            }
            else if (low > b)
            {
                v = low;
            }
            else
            {
                return b - a;
            }
            return _absolute(s - v) + _absolute(v - t);
        }

        // Whether a rectangle meets the region a route of `cost` from s to t stands in - every point
        // p with |s - p| + |p - t| <= cost - whose measure is one function of x plus one of y.
        static bool _meets(const _rect_t &rect, route_point_t s, route_point_t t, int64_t cost)
        {
            int64_t x = _detour(_fixed(s.x), _fixed(t.x), _fixed(rect.left), _fixed(rect.right));
            int64_t y = _detour(_fixed(s.y), _fixed(t.y), _fixed(rect.top), _fixed(rect.bottom));
            return x + y <= cost;
        }

        // ---- the state ----------------------------------------------------------------------

        struct _routed_t
        {
            route_connector_t input;
            bool found;                   // a route; else no route, past the cap or with no way
            int64_t cost;                 // the bound of its last round's region, in the fixed point: what it watches - a route, no way and the cap alike are functions of the obstacles meeting it
            route_point_t start, goal;    // the search's ends: the leads' far points, or a free end itself
            uint64_t net;                 // its net: the least connector id in it
            list_t<route_point_t> raw;    // the search's route, end to end
            list_t<route_point_t> path;   // the search's path, start to goal: what the passes move
            list_t<route_point_t> middle; // the path after the first pass, with a jog to its lead's far point where its end moved off it
            bool head_jog, tail_jog;      // the middle's first or last segment is such a jog
            list_t<route_point_t> moved;  // after the second
            list_t<route_point_t> route;  // its ends, its leads, a jog where the path's end moved off a lead, and the path
            bool owned;                   // a run the person drew: never searched, its points its raw and its path, every piece fixed
            bool made;                    // made by the call under way, not yet the router's: a refusal before anything moved gives it back
        };

        static router_options_t _resolved(const router_options_t &given)
        {
            router_options_t options = given;
            if (!(options.grid > 0.0f) || !isfinite(options.grid))
            {
                options.grid = ROUTER_GRID;
            }
            if (!(options.margin > 0.0f) || !isfinite(options.margin))
            {
                options.margin = options.grid * 0.5f;
            }
            if (!(options.spacing > 0.0f) || !isfinite(options.spacing))
            {
                options.spacing = options.grid * 0.25f;
            }
            if (!(options.bend_penalty > 0.0f) || !isfinite(options.bend_penalty))
            {
                options.bend_penalty = options.grid * 2.0f;
            }
            if (!options.expansions)
            {
                options.expansions = ROUTER_EXPANSIONS;
            }
            return options;
        }

        static bool _same_options(const router_options_t &a, const router_options_t &b)
        {
            return a.grid == b.grid && a.margin == b.margin && a.spacing == b.spacing && a.bend_penalty == b.bend_penalty && a.expansions == b.expansions;
        }

        // Zero as +0.0. A -0.0 compares equal to it and is not its bits, and it comes into the router
        // two ways alone: handed in, an end's coordinate, and made by rounding, an obstacle's edge
        // rounded out to the grid - ceil of a small negative is -0.0. Both are made +0.0 where they
        // come in, and nothing the router does to a +0.0 makes a -0.0 of it, so no point it hands out,
        // no line found by == and no solve holds one: a kept router and one from nothing never differ
        // by the bits of a zero.
        static float64_t _plus_zero(float64_t value)
        {
            return value == 0.0 ? 0.0 : value;
        }

        static route_end_t _taken_end(route_end_t end)
        {
            end.x = _plus_zero(end.x);
            end.y = _plus_zero(end.y);
            return end;
        }

        static bool _same_end(const route_end_t &a, const route_end_t &b)
        {
            return a.id == b.id && a.obstacle == b.obstacle && a.x == b.x && a.y == b.y && a.side == b.side;
        }

        static bool _same_obstacle(const route_obstacle_t &a, const route_obstacle_t &b)
        {
            return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
        }

        static _rect_t _grown(const route_obstacle_t &obstacle, const router_options_t &options)
        {
            float64_t grid = options.grid;
            float64_t margin = options.margin;
            float64_t width = obstacle.width > 0.0 ? obstacle.width : 0.0;
            float64_t height = obstacle.height > 0.0 ? obstacle.height : 0.0;
            return {_plus_zero(floor((obstacle.x - margin) / grid) * grid), _plus_zero(floor((obstacle.y - margin) / grid) * grid), _plus_zero(ceil((obstacle.x + width + margin) / grid) * grid),
                    _plus_zero(ceil((obstacle.y + height + margin) / grid) * grid)};
        }

        // ---- the cells: which obstacles stand near a point ----------------------------------

        struct _cells_t
        {
            float64_t size;
            map_t<uint64_t, uint64_t> ranges; // a cell to (first << 32 | count) in `items`
            list_t<uint32_t> items;
        };

        static int64_t _cell(float64_t value, float64_t size)
        {
            float64_t cell = floor(value / size);
            return (int64_t)clamp(cell, -2147483647.0, 2147483647.0);
        }

        static uint64_t _cell_key(int64_t x, int64_t y)
        {
            return ((uint64_t)(uint32_t)(int32_t)x << 32) | (uint64_t)(uint32_t)(int32_t)y;
        }

        struct _cell_pair_t
        {
            uint64_t key;
            uint32_t item;
        };

        static int _cell_pair_order(const void *first, const void *second)
        {
            const _cell_pair_t *a = (const _cell_pair_t *)first;
            const _cell_pair_t *b = (const _cell_pair_t *)second;
            if (a->key != b->key)
            {
                return a->key < b->key ? -1 : 1;
            }
            return a->item < b->item ? -1 : (a->item > b->item ? 1 : 0);
        }

        static void _cells_build(allocator_t *allocator, _cells_t *cells, const _rect_t *rects, uint32_t count, float64_t size)
        {
            *cells = {};
            cells->size = size;
            map_init(&cells->ranges, allocator);
            list_init(&cells->items, allocator);
            list_t<_cell_pair_t> pairs = {};
            list_init(&pairs, allocator);
            for (uint32_t item = 0; item < count; item++)
            {
                int64_t x0 = _cell(rects[item].left, size);
                int64_t x1 = _cell(rects[item].right, size);
                int64_t y0 = _cell(rects[item].top, size);
                int64_t y1 = _cell(rects[item].bottom, size);
                for (int64_t x = x0; x <= x1; x++)
                {
                    for (int64_t y = y0; y <= y1; y++)
                    {
                        list_push(&pairs, _cell_pair_t{_cell_key(x, y), item});
                    }
                }
            }
            if (pairs.length > 1)
            {
                qsort(pairs.data, pairs.length, sizeof(_cell_pair_t), _cell_pair_order);
            }
            // A cell's range is an offset into `items`, one item a pair: the room for all of them first,
            // so an offset never passes the items. Refused, the cells are empty - the call's latch has seen it.
            if (!list_reserve(&cells->items, pairs.length))
            {
                list_free(&pairs);
                return;
            }
            for (uint32_t index = 0; index < pairs.length;)
            {
                uint32_t first = index;
                while (index < pairs.length && pairs.data[index].key == pairs.data[first].key)
                {
                    list_push_reserved(&cells->items) = pairs.data[index].item;
                    index++;
                }
                map_set(&cells->ranges, pairs.data[first].key, ((uint64_t)first << 32) | (uint64_t)(index - first));
            }
            list_free(&pairs);
        }

        static void _cells_free(_cells_t *cells)
        {
            map_free(&cells->ranges);
            list_free(&cells->items);
        }

        static const uint32_t *_cells_at(const _cells_t *cells, float64_t x, float64_t y, uint32_t *count)
        {
            const uint64_t *range = map_get(&cells->ranges, _cell_key(_cell(x, cells->size), _cell(y, cells->size)));
            if (!range)
            {
                *count = 0;
                return nullptr;
            }
            *count = (uint32_t)(*range & 0xffffffffu);
            return cells->items.data + (*range >> 32);
        }

        // ---- the build: one route() call's obstacles and the searches' scratch ----------------

        struct _visit_t // the least cost reaching a state, and the state it came from
        {
            int64_t cost;
            uint64_t from;
        };

        struct _entry_t // a state waiting in the search's heap
        {
            int64_t estimate; // cost plus the heuristic
            int64_t cost;
            int64_t x, y; // where it stands, in the fixed point: the tie's geometry
            uint32_t ix, iy, direction;
        };

        // The states a search has reached: an open-addressed table cleared by moving its stamp, so a
        // search over a few states pays for a few and not for the largest table any search grew.
        struct _visits_t
        {
            uint64_t *keys;
            _visit_t *values;
            uint32_t *stamps;
            uint32_t capacity; // a power of two
            uint32_t length;
            uint32_t stamp;
        };

        // Fibonacci hashing: the multiply wraps by design. A function of its own so
        // pyco_base/sanitizer/unsigned.ignore.in names it alone, and the probe below stays checked.
        static uint64_t _fibonacci_hash(uint64_t key) { return key * 0x9e3779b97f4a7c15ull; }

        static uint32_t _visits_slot(const _visits_t *visits, uint64_t key)
        {
            uint64_t hash = _fibonacci_hash(key);
            uint32_t slot = (uint32_t)(hash ^ (hash >> 32)) & (visits->capacity - 1);
            while (visits->stamps[slot] == visits->stamp && visits->keys[slot] != key)
            {
                slot = (slot + 1) & (visits->capacity - 1);
            }
            return slot;
        }

        // **Its room refused**, false with the table as it was.
        static bool _visits_grow(allocator_t *allocator, _visits_t *visits, uint32_t capacity)
        {
            _visits_t grown = {};
            grown.capacity = capacity;
            grown.stamp = 1;
            grown.keys = allocate_array<uint64_t>(allocator, capacity);
            grown.values = allocate_array<_visit_t>(allocator, capacity);
            grown.stamps = allocate_array<uint32_t>(allocator, capacity);
            if (!grown.keys || !grown.values || !grown.stamps)
            {
                free(allocator, grown.keys, sizeof(uint64_t) * capacity);
                free(allocator, grown.values, sizeof(_visit_t) * capacity);
                free(allocator, grown.stamps, sizeof(uint32_t) * capacity);
                return false;
            }
            memset(grown.stamps, 0, sizeof(uint32_t) * capacity);
            for (uint32_t slot = 0; slot < visits->capacity; slot++)
            {
                if (visits->stamps[slot] == visits->stamp)
                {
                    uint32_t at = _visits_slot(&grown, visits->keys[slot]);
                    grown.keys[at] = visits->keys[slot];
                    grown.values[at] = visits->values[slot];
                    grown.stamps[at] = grown.stamp;
                    grown.length++;
                }
            }
            if (visits->capacity)
            {
                free(allocator, visits->keys, sizeof(uint64_t) * visits->capacity);
                free(allocator, visits->values, sizeof(_visit_t) * visits->capacity);
                free(allocator, visits->stamps, sizeof(uint32_t) * visits->capacity);
            }
            *visits = grown;
            return true;
        }

        static void _visits_clear(_visits_t *visits)
        {
            visits->length = 0;
            if (++visits->stamp == 0)
            {
                memset(visits->stamps, 0, sizeof(uint32_t) * visits->capacity);
                visits->stamp = 1;
            }
        }

        static _visit_t *_visits_get(_visits_t *visits, uint64_t key)
        {
            if (!visits->capacity)
            {
                return nullptr; // never grown: its first room was refused
            }
            uint32_t slot = _visits_slot(visits, key);
            return visits->stamps[slot] == visits->stamp ? &visits->values[slot] : nullptr;
        }

        // False, nothing set, when the room to grow was refused.
        static bool _visits_set(allocator_t *allocator, _visits_t *visits, uint64_t key, _visit_t value)
        {
            if ((visits->length + 1) * 2 > visits->capacity && !_visits_grow(allocator, visits, visits->capacity ? visits->capacity * 2 : 1024))
            {
                return false;
            }
            uint32_t slot = _visits_slot(visits, key);
            if (visits->stamps[slot] != visits->stamp)
            {
                visits->stamps[slot] = visits->stamp;
                visits->keys[slot] = key;
                visits->length++;
            }
            visits->values[slot] = value;
            return true;
        }

        struct _build_t
        {
            allocator_t *allocator;
            router_options_t options;
            const route_obstacle_t *obstacles; // sorted by id
            uint32_t obstacle_count;
            _rect_t *grown;
            _cells_t cells;
            int64_t bend;
            _visits_t visits;
            list_t<_entry_t> heap;
            uint32_t *mark; // an obstacle in the second search's region holds the epoch
            uint32_t epoch;
            _latch_t *latch;                  // the call's: a search stops at a refusal
            list_t<float64_t> line_x, line_y; // one search's lines
            list_t<int64_t> fixed_x, fixed_y;
            list_t<uint32_t> exempt;
            uint64_t expansions;
        };

        static int _float_order(const void *first, const void *second)
        {
            float64_t a = *(const float64_t *)first;
            float64_t b = *(const float64_t *)second;
            return a < b ? -1 : (a > b ? 1 : 0);
        }

        static void _unique_sorted(list_t<float64_t> *values)
        {
            if (values->length > 1)
            {
                qsort(values->data, values->length, sizeof(float64_t), _float_order);
            }
            uint32_t kept = 0;
            for (uint32_t index = 0; index < values->length; index++)
            {
                if (!kept || values->data[kept - 1] != values->data[index])
                {
                    values->data[kept++] = values->data[index];
                }
            }
            values->length = kept;
        }

        // A call's searches' ground, every room from the call's latch. **Refused**, false: what was had
        // is still the build's, for _build_end, and the latch has seen it.
        static bool _build_begin(_build_t *build, _latch_t *latch, const router_options_t &options, const route_obstacle_t *obstacles, uint32_t count)
        {
            allocator_t *allocator = &latch->rooms;
            *build = {};
            build->allocator = allocator;
            build->latch = latch;
            build->options = options;
            build->obstacles = obstacles;
            build->obstacle_count = count;
            list_init(&build->heap, allocator);
            list_init(&build->line_x, allocator);
            list_init(&build->line_y, allocator);
            list_init(&build->fixed_x, allocator);
            list_init(&build->fixed_y, allocator);
            list_init(&build->exempt, allocator);
            build->grown = allocate_array<_rect_t>(allocator, count ? count : 1);
            build->mark = allocate_array<uint32_t>(allocator, count ? count : 1);
            if (!build->grown || !build->mark)
            {
                return false;
            }
            memset(build->mark, 0, sizeof(uint32_t) * (count ? count : 1));
            build->bend = _fixed(options.bend_penalty);
            float64_t extent = 0.0;
            for (uint32_t index = 0; index < count; index++)
            {
                _rect_t rect = _grown(obstacles[index], options);
                build->grown[index] = rect;
                extent += maximum(rect.right - rect.left, rect.bottom - rect.top);
            }
            // a cell about as large as an obstacle, so a point asks a handful and an obstacle stands in a few
            float64_t size = count ? extent / count : (float64_t)options.grid * 4.0;
            size = maximum(size, (float64_t)options.grid * 4.0);
            _cells_build(allocator, &build->cells, build->grown, count, size);
            return !latch->refused;
        }

        static void _build_end(_build_t *build)
        {
            uint32_t count = build->obstacle_count ? build->obstacle_count : 1;
            free(build->allocator, build->grown, sizeof(_rect_t) * count);
            free(build->allocator, build->mark, sizeof(uint32_t) * count);
            _cells_free(&build->cells);
            if (build->visits.capacity)
            {
                free(build->allocator, build->visits.keys, sizeof(uint64_t) * build->visits.capacity);
                free(build->allocator, build->visits.values, sizeof(_visit_t) * build->visits.capacity);
                free(build->allocator, build->visits.stamps, sizeof(uint32_t) * build->visits.capacity);
            }
            list_free(&build->heap);
            list_free(&build->line_x);
            list_free(&build->line_y);
            list_free(&build->fixed_x);
            list_free(&build->fixed_y);
            list_free(&build->exempt);
            *build = {}; // given back twice is given back once: the refused call's unwind may meet it again
        }

        static uint32_t _obstacle_index(const _build_t *build, uint64_t id)
        {
            if (!id)
            {
                return _NONE;
            }
            uint32_t low = 0;
            uint32_t high = build->obstacle_count;
            while (low < high)
            {
                uint32_t middle = (low + high) / 2;
                if (build->obstacles[middle].id < id)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low < build->obstacle_count && build->obstacles[low].id == id ? low : _NONE;
        }

        // ---- the search ---------------------------------------------------------------------

        struct _search_t
        {
            _build_t *build;
            uint32_t start_x, start_y, goal_x, goal_y; // indices into the lines
            uint32_t start_direction;                  // the lead's, or _FREE
            uint32_t arrive_direction;                 // the way into the goal's lead, or _FREE
            bool restricted;                           // only the region's obstacles block
            int64_t bound;                             // no state is taken whose estimate passes it, and no goal over it; _NO_COST none
            uint64_t budget;                           // states the search may still take: the cap, over every round
            int64_t cost;
            bool pruned;         // a state or a goal passed over for the bound: a wider round may find more
            bool capped;         // the budget ran out
            uint32_t from_owner; // the obstacles its two ends belong to, _NONE for a free end: the seam
            uint32_t to_owner;   // between them is its own room (_blocked)
        };

        static bool _blocks(const _search_t *search, uint32_t obstacle)
        {
            const _build_t *build = search->build;
            for (uint32_t index = 0; index < build->exempt.length; index++)
            {
                if (build->exempt.data[index] == obstacle)
                {
                    return false;
                }
            }
            return !search->restricted || build->mark[obstacle] == build->epoch;
        }

        // Whether the open segment between two neighbouring lines is blocked: an obstacle's inside
        // on it, or one on each side of its line touching it - a corridor of no width, which leaves
        // nothing to spread wires into. No obstacle edge stands strictly between two neighbouring
        // lines, so what holds at the segment's middle holds along it.
        //
        // **But the seam between the connector's own two ends is its own**:
        // where its from end's obstacle touches the line on one side and its to end's on the other,
        // and nothing else touches it, their two margins meeting is the room between its ends, not a
        // wall - both leads' far points stand on that seam, and it is the only way from one to the
        // other. For every other connector the seam is a wall as ever, and so is a corridor of one
        // owner and a third obstacle.
        static bool _blocked(const _search_t *search, float64_t x0, float64_t y0, float64_t x1, float64_t y1)
        {
            const _build_t *build = search->build;
            float64_t x = (x0 + x1) * 0.5;
            float64_t y = (y0 + y1) * 0.5;
            bool horizontal = y0 == y1;
            uint32_t count = 0;
            const uint32_t *near = _cells_at(&build->cells, x, y, &count);
            uint32_t before = 0; // what touches each side: 1 the from end's obstacle, 2 the to end's, 4 another
            uint32_t after = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t obstacle = near[index];
                if (!_blocks(search, obstacle))
                {
                    continue;
                }
                const _rect_t &rect = build->grown[obstacle];
                uint32_t whose = (obstacle == search->from_owner ? 1u : 0u) | (obstacle == search->to_owner ? 2u : 0u);
                whose = whose ? whose : 4u;
                if (horizontal)
                {
                    if (!(rect.left < x && x < rect.right))
                    {
                        continue;
                    }
                    if (rect.top < y && y < rect.bottom)
                    {
                        return true;
                    }
                    before |= rect.bottom == y ? whose : 0u;
                    after |= rect.top == y ? whose : 0u;
                }
                else
                {
                    if (!(rect.top < y && y < rect.bottom))
                    {
                        continue;
                    }
                    if (rect.left < x && x < rect.right)
                    {
                        return true;
                    }
                    before |= rect.right == x ? whose : 0u;
                    after |= rect.left == x ? whose : 0u;
                }
            }
            bool own_seam = (before == 1u && after == 2u) || (before == 2u && after == 1u);
            return before && after && !own_seam;
        }

        static uint64_t _state_key(uint32_t ix, uint32_t iy, uint32_t direction)
        {
            return ((uint64_t)ix << 32) | ((uint64_t)iy << 3) | (uint64_t)direction;
        }

        static bool _entry_before(const _entry_t &a, const _entry_t &b)
        {
            if (a.estimate != b.estimate)
            {
                return a.estimate < b.estimate;
            }
            if (a.x != b.x)
            {
                return a.x < b.x;
            }
            if (a.y != b.y)
            {
                return a.y < b.y;
            }
            return a.direction < b.direction;
        }

        // An entry into the search's heap, sifted up. **Refused**, false with the heap as it was: nothing
        // came, so nothing is sifted - a sift from where the entry never came wrote past the block - and the latch has
        // seen it, so the search stops. A refusal met with the heap holding an entry is counted for the tests.
        static bool _heap_push(_build_t *build, const _entry_t &entry)
        {
            list_t<_entry_t> *heap = &build->heap;
            uint32_t at = heap->length;
            if (!list_push(heap, entry))
            {
                build->latch->search_refusals += at > 0 ? 1 : 0;
                return false;
            }
            while (at > 0)
            {
                uint32_t parent = (at - 1) / 2;
                if (!_entry_before(heap->data[at], heap->data[parent]))
                {
                    break;
                }
                _entry_t swap = heap->data[at];
                heap->data[at] = heap->data[parent];
                heap->data[parent] = swap;
                at = parent;
            }
            return true;
        }

        static _entry_t _heap_pop(list_t<_entry_t> *heap)
        {
            _entry_t top = heap->data[0];
            heap->data[0] = heap->data[--heap->length];
            uint32_t at = 0;
            for (;;)
            {
                uint32_t least = at;
                uint32_t left = 2 * at + 1;
                uint32_t right = left + 1;
                if (left < heap->length && _entry_before(heap->data[left], heap->data[least]))
                {
                    least = left;
                }
                if (right < heap->length && _entry_before(heap->data[right], heap->data[least]))
                {
                    least = right;
                }
                if (least == at)
                {
                    break;
                }
                _entry_t swap = heap->data[at];
                heap->data[at] = heap->data[least];
                heap->data[least] = swap;
                at = least;
            }
            return top;
        }

        // The least the rest of a route can cost: its Manhattan length, and the bends no path from
        // here can do without - one where the goal is off the line ahead, two where it is behind.
        static int64_t _estimate(int64_t dx, int64_t dy, uint32_t direction, int64_t bend)
        {
            int64_t bends = 0;
            if (direction == _FREE)
            {
                bends = (dx && dy) ? 1 : 0;
            }
            else
            {
                int64_t along = direction == _EAST ? dx : direction == _WEST ? -dx
                                                      : direction == _SOUTH  ? dy
                                                                             : -dy;
                int64_t across = direction < 2 ? dy : dx;
                if (across)
                {
                    bends = along >= 0 ? 1 : 2;
                }
                else
                {
                    bends = along >= 0 ? 0 : 2;
                }
            }
            return _absolute(dx) + _absolute(dy) + bends * bend;
        }

        static int64_t _heuristic(const _search_t *search, uint32_t ix, uint32_t iy, uint32_t direction)
        {
            const _build_t *build = search->build;
            int64_t dx = build->fixed_x.data[search->goal_x] - build->fixed_x.data[ix];
            int64_t dy = build->fixed_y.data[search->goal_y] - build->fixed_y.data[iy];
            return _estimate(dx, dy, direction, build->bend);
        }

        // What arriving at the goal moving `direction` adds: a bend into the lead, none along it,
        // and a way back into the node never.
        static int64_t _arrival(const _search_t *search, uint32_t direction)
        {
            if (search->arrive_direction == _FREE || direction == _FREE || direction == search->arrive_direction)
            {
                return 0;
            }
            if (direction == _opposite(search->arrive_direction))
            {
                return _NO_COST;
            }
            return search->build->bend;
        }

        // A* from the start to the goal over the search's lines, within its bound; the vertices,
        // start to goal, appended to `out`. False where it ends with no way within the bound - and
        // `pruned` says whether the bound cut anything - or past the budget.
        static bool _search(_search_t *search, list_t<route_point_t> *out)
        {
            search->pruned = false;
            search->capped = false;
            _build_t *build = search->build;
            _visits_clear(&build->visits);
            list_clear(&build->heap);
            uint32_t nx = build->line_x.length;
            uint32_t ny = build->line_y.length;
            uint64_t start = _state_key(search->start_x, search->start_y, search->start_direction);
            int64_t start_estimate = _heuristic(search, search->start_x, search->start_y, search->start_direction);
            if (start_estimate > search->bound)
            {
                search->pruned = true;
                return false;
            }
            if (!_visits_set(build->allocator, &build->visits, start, _visit_t{0, _NO_STATE}))
            {
                return false; // refused: the call's latch has it, and the call ends at its next boundary
            }
            if (!_heap_push(build, _entry_t{start_estimate, 0, build->fixed_x.data[search->start_x], build->fixed_y.data[search->start_y], search->start_x, search->start_y, search->start_direction}))
            {
                return false; // refused: the call's latch has it
            }
            int64_t best = _NO_COST;
            uint64_t best_state = _NO_STATE;
            uint64_t taken = 0;
            while (build->heap.length && !build->latch->refused)
            {
                _entry_t entry = _heap_pop(&build->heap);
                uint64_t key = _state_key(entry.ix, entry.iy, entry.direction);
                const _visit_t *visit = _visits_get(&build->visits, key);
                if (!visit || entry.cost > visit->cost)
                {
                    continue; // a stale entry
                }
                if (best != _NO_COST && entry.estimate >= best)
                {
                    break;
                }
                if (++taken > search->budget)
                {
                    build->expansions += taken;
                    search->budget = 0;
                    search->capped = true;
                    return false;
                }
                if (entry.ix == search->goal_x && entry.iy == search->goal_y)
                {
                    int64_t arrival = _arrival(search, entry.direction);
                    if (arrival != _NO_COST && entry.cost + arrival > search->bound)
                    {
                        search->pruned = true; // over the bound once into its lead
                    }
                    else if (arrival != _NO_COST && entry.cost + arrival < best)
                    {
                        best = entry.cost + arrival;
                        best_state = key;
                    }
                    continue;
                }
                for (uint32_t next = 0; next < 4; next++)
                {
                    if (entry.direction != _FREE && next == _opposite(entry.direction))
                    {
                        continue;
                    }
                    uint32_t ix = entry.ix;
                    uint32_t iy = entry.iy;
                    if (next == _EAST)
                    {
                        if (ix + 1 >= nx)
                        {
                            continue;
                        }
                        ix++;
                    }
                    else if (next == _WEST)
                    {
                        if (!ix)
                        {
                            continue;
                        }
                        ix--;
                    }
                    else if (next == _SOUTH)
                    {
                        if (iy + 1 >= ny)
                        {
                            continue;
                        }
                        iy++;
                    }
                    else
                    {
                        if (!iy)
                        {
                            continue;
                        }
                        iy--;
                    }
                    if (_blocked(search, build->line_x.data[entry.ix], build->line_y.data[entry.iy], build->line_x.data[ix], build->line_y.data[iy]))
                    {
                        continue;
                    }
                    int64_t length = _absolute(build->fixed_x.data[ix] - build->fixed_x.data[entry.ix]) + _absolute(build->fixed_y.data[iy] - build->fixed_y.data[entry.iy]);
                    int64_t cost = entry.cost + length + ((entry.direction != _FREE && next != entry.direction) ? build->bend : 0);
                    uint64_t reached = _state_key(ix, iy, next);
                    _visit_t *seen = _visits_get(&build->visits, reached);
                    if (seen && seen->cost <= cost)
                    {
                        continue;
                    }
                    int64_t estimate = cost + _heuristic(search, ix, iy, next);
                    if (estimate > search->bound)
                    {
                        search->pruned = true;
                        continue;
                    }
                    if (!_visits_set(build->allocator, &build->visits, reached, _visit_t{cost, key}))
                    {
                        continue; // refused, and latched: the loop ends
                    }
                    if (!_heap_push(build, _entry_t{estimate, cost, build->fixed_x.data[ix], build->fixed_y.data[iy], ix, iy, next}))
                    {
                        break; // refused, and latched: the loop ends
                    }
                }
            }
            build->expansions += taken;
            search->budget -= taken;
            if (best == _NO_COST || build->latch->refused)
            {
                return false;
            }
            search->cost = best;
            uint32_t first = out->length;
            for (uint64_t state = best_state; state != _NO_STATE;)
            {
                uint32_t ix = (uint32_t)(state >> 32);
                uint32_t iy = (uint32_t)((state >> 3) & 0x1fffffffu);
                list_push(out, route_point_t{build->line_x.data[ix], build->line_y.data[iy]});
                state = _visits_get(&build->visits, state)->from;
            }
            if (build->latch->refused)
            {
                list_truncate(out, first); // a point's room refused: no path, never a reversal over the points that came
                return false;
            }
            for (uint32_t low = first, high = out->length - 1; low < high; low++, high--)
            {
                route_point_t swap = out->data[low];
                out->data[low] = out->data[high];
                out->data[high] = swap;
            }
            return true;
        }

        static uint32_t _line_index(const list_t<float64_t> &lines, float64_t value)
        {
            uint32_t low = 0;
            uint32_t high = lines.length;
            while (low < high)
            {
                uint32_t middle = (low + high) / 2;
                if (lines.data[middle] < value)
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

        // A search's lines: those handed over, and the start's and the goal's own. One search's lines and their fixed
        // points. False when a room of the call's was refused - here or in the region before it: the
        // lines may lack the ends' own, and the fixed points the lines, so no search reads them.
        static bool _lines(_build_t *build, const list_t<float64_t> *xs, const list_t<float64_t> *ys, route_point_t start, route_point_t goal)
        {
            list_clear(&build->line_x);
            list_clear(&build->line_y);
            for (uint32_t index = 0; index < xs->length; index++)
            {
                list_push(&build->line_x, xs->data[index]);
            }
            for (uint32_t index = 0; index < ys->length; index++)
            {
                list_push(&build->line_y, ys->data[index]);
            }
            list_push(&build->line_x, start.x);
            list_push(&build->line_x, goal.x);
            list_push(&build->line_y, start.y);
            list_push(&build->line_y, goal.y);
            _unique_sorted(&build->line_x);
            _unique_sorted(&build->line_y);
            if (build->latch->refused || !list_resize(&build->fixed_x, build->line_x.length) || !list_resize(&build->fixed_y, build->line_y.length))
            {
                return false;
            }
            for (uint32_t index = 0; index < build->line_x.length; index++)
            {
                build->fixed_x.data[index] = _fixed(build->line_x.data[index]);
            }
            for (uint32_t index = 0; index < build->line_y.length; index++)
            {
                build->fixed_y.data[index] = _fixed(build->line_y.data[index]);
            }
            return true;
        }

        // Where an end's lead ends: out of its own obstacle's grown edge along the side's normal - at
        // least the margin - or the end itself for a free end.
        static route_point_t _lead(const _build_t *build, const route_end_t &end, uint32_t owner, uint32_t direction)
        {
            if (direction == _FREE)
            {
                return {end.x, end.y};
            }
            float64_t margin = build->options.margin;
            route_point_t far = {end.x, end.y};
            bool inside = false;
            _rect_t rect = {};
            if (owner != _NONE)
            {
                rect = build->grown[owner];
                inside = rect.left <= end.x && end.x <= rect.right && rect.top <= end.y && end.y <= rect.bottom;
            }
            switch (direction)
            {
            case _WEST:
                far.x = inside ? minimum(end.x - margin, rect.left) : end.x - margin;
                break;
            case _EAST:
                far.x = inside ? maximum(end.x + margin, rect.right) : end.x + margin;
                break;
            case _NORTH:
                far.y = inside ? minimum(end.y - margin, rect.top) : end.y - margin;
                break;
            case _SOUTH:
                far.y = inside ? maximum(end.y + margin, rect.bottom) : end.y + margin;
                break;
            }
            return far;
        }

        static void _push_point(list_t<route_point_t> *out, uint32_t first, route_point_t point)
        {
            if (out->length > first)
            {
                route_point_t last = out->data[out->length - 1];
                if (last.x == point.x && last.y == point.y)
                {
                    return;
                }
                if (out->length - first >= 2)
                {
                    route_point_t before = out->data[out->length - 2];
                    bool along_x = before.y == last.y && last.y == point.y && ((last.x - before.x) * (point.x - last.x) >= 0.0);
                    bool along_y = before.x == last.x && last.x == point.x && ((last.y - before.y) * (point.y - last.y) >= 0.0);
                    if (along_x || along_y)
                    {
                        out->data[out->length - 1] = point; // three in a line: the middle one says nothing
                        return;
                    }
                }
            }
            list_push(out, point);
        }

        static void _exempt_at(_build_t *build, route_point_t point, uint32_t own)
        {
            uint32_t count = 0;
            const uint32_t *near = _cells_at(&build->cells, point.x, point.y, &count);
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t obstacle = near[index];
                if (obstacle == own || !_holds(build->grown[obstacle], point.x, point.y))
                {
                    continue;
                }
                bool listed = false;
                for (uint32_t at = 0; at < build->exempt.length; at++)
                {
                    listed = listed || build->exempt.data[at] == obstacle;
                }
                if (!listed)
                {
                    list_push(&build->exempt, obstacle);
                }
            }
        }

        // The obstacles meeting region(bound) - every point p with |s - p| + |p - t| no more than
        // the bound - marked with a fresh epoch, their grown edges handed over for the lines: from
        // the cells over the region's box, or from every obstacle where the box spans more cells
        // than there are obstacles.
        static void _region(_build_t *build, route_point_t start, route_point_t goal, int64_t bound, list_t<float64_t> *xs, list_t<float64_t> *ys)
        {
            build->epoch++;
            list_clear(xs);
            list_clear(ys);
            int64_t spare = bound - _absolute(_fixed(start.x) - _fixed(goal.x)) - _absolute(_fixed(start.y) - _fixed(goal.y));
            float64_t reach = (float64_t)(spare > 0 ? spare : 0) / (2.0 * _FIXED_SCALE) + 1.0;
            float64_t x0 = minimum(start.x, goal.x) - reach;
            float64_t x1 = maximum(start.x, goal.x) + reach;
            float64_t y0 = minimum(start.y, goal.y) - reach;
            float64_t y1 = maximum(start.y, goal.y) + reach;
            const _cells_t &cells = build->cells;
            float64_t spanned = (floor(x1 / cells.size) - floor(x0 / cells.size) + 1.0) * (floor(y1 / cells.size) - floor(y0 / cells.size) + 1.0);
            if (spanned > (float64_t)build->obstacle_count)
            {
                for (uint32_t obstacle = 0; obstacle < build->obstacle_count; obstacle++)
                {
                    const _rect_t &rect = build->grown[obstacle];
                    if (_meets(rect, start, goal, bound))
                    {
                        build->mark[obstacle] = build->epoch;
                        list_push(xs, rect.left);
                        list_push(xs, rect.right);
                        list_push(ys, rect.top);
                        list_push(ys, rect.bottom);
                    }
                }
                return;
            }
            for (int64_t cx = _cell(x0, cells.size); cx <= _cell(x1, cells.size); cx++)
            {
                for (int64_t cy = _cell(y0, cells.size); cy <= _cell(y1, cells.size); cy++)
                {
                    const uint64_t *range = map_get(&cells.ranges, _cell_key(cx, cy));
                    if (!range)
                    {
                        continue;
                    }
                    uint32_t first = (uint32_t)(*range >> 32);
                    uint32_t count = (uint32_t)(*range & 0xffffffffu);
                    for (uint32_t at = first; at < first + count; at++)
                    {
                        uint32_t obstacle = cells.items.data[at];
                        const _rect_t &rect = build->grown[obstacle];
                        if (build->mark[obstacle] == build->epoch || !_meets(rect, start, goal, bound))
                        {
                            continue;
                        }
                        build->mark[obstacle] = build->epoch;
                        list_push(xs, rect.left);
                        list_push(xs, rect.right);
                        list_push(ys, rect.top);
                        list_push(ys, rect.bottom);
                    }
                }
            }
        }

        static void _search_from(_search_t *search, route_point_t start, route_point_t goal)
        {
            const _build_t *build = search->build;
            search->start_x = _line_index(build->line_x, start.x);
            search->start_y = _line_index(build->line_y, start.y);
            search->goal_x = _line_index(build->line_x, goal.x);
            search->goal_y = _line_index(build->line_y, goal.y);
        }

        // One connector routed: its leads, and **rounds each confined to a region** - a round over
        // the lines of the obstacles meeting region(B) and the ends' own, blocked by those alone,
        // taking no state whose estimate passes B, B from the least the route can cost widening by
        // a bend's penalty doubled each round, until a route of cost no more than B is found. That
        // route is the best over every obstacle: any cheaper lies in region(B), and every obstacle
        // that could block it meets region(B). So every round, and the cap counted over them, is a
        // function of the obstacles meeting the last round's region, and whatever the verdict -
        // a route, no way, the cap - that region is what the connector watches.
        static void _route_one(_build_t *build, _routed_t *routed, list_t<float64_t> *scratch_x, list_t<float64_t> *scratch_y, router_statistics_t *statistics)
        {
            const route_connector_t &connector = routed->input;
            uint32_t from_owner = _obstacle_index(build, connector.from.obstacle);
            uint32_t to_owner = _obstacle_index(build, connector.to.obstacle);
            uint32_t from_direction = _normal(connector.from.side);
            uint32_t to_direction = _normal(connector.to.side);
            route_point_t start = _lead(build, connector.from, from_owner, from_direction);
            route_point_t goal = _lead(build, connector.to, to_owner, to_direction);
            // an obstacle holding an end, or a lead's far point, that is not that end's own blocks
            // nothing of this connector
            list_clear(&build->exempt);
            _exempt_at(build, route_point_t{connector.from.x, connector.from.y}, from_owner);
            _exempt_at(build, start, from_owner);
            _exempt_at(build, route_point_t{connector.to.x, connector.to.y}, to_owner);
            _exempt_at(build, goal, to_owner);

            _search_t search = {};
            search.build = build;
            search.start_direction = from_direction;
            search.arrive_direction = to_direction == _FREE ? _FREE : _opposite(to_direction);
            search.budget = build->options.expansions;
            search.from_owner = from_owner;
            search.to_owner = to_owner;
            routed->start = start;
            routed->goal = goal;
            list_clear(&routed->raw);
            list_clear(&routed->path);
            routed->found = false;
            routed->cost = _NO_COST;
            statistics->searched++;

            int64_t lower = _estimate(_fixed(goal.x) - _fixed(start.x), _fixed(goal.y) - _fixed(start.y), from_direction, build->bend);
            list_t<route_point_t> path = {};
            list_init(&path, build->allocator);
            bool found = false;
            for (uint32_t round = 0;; round++)
            {
                // a bend's penalty doubled each round, held past any diagram's size
                int64_t bound = round ? lower + (build->bend << (round - 1 < 40 ? round - 1 : 40)) : lower;
                routed->cost = bound;
                _region(build, start, goal, bound, scratch_x, scratch_y);
                if (!_lines(build, scratch_x, scratch_y, start, goal))
                {
                    break; // refused: no search over short lines, and the call ends at its next boundary
                }
                _search_from(&search, start, goal);
                search.restricted = true;
                search.bound = bound;
                list_clear(&path);
                if (_search(&search, &path))
                {
                    found = true;
                    break;
                }
                // The bound cut nothing and the round found no way: there is none. Its lines are every
                // edge of every obstacle that blocks in it and the ends' own, so between two neighbouring
                // lines nothing blocking begins or ends, and any way round those obstacles in the plane
                // has a twin on those lines (Hanan's argument): the grid's reachable states holding no
                // goal is no way among them at all - and every other obstacle only blocks more.
                if (search.capped || !search.pruned || round > 41)
                {
                    break;
                }
            }
            uint32_t states = (uint32_t)(build->options.expansions - search.budget);
            statistics->largest = maximum(statistics->largest, states);
            if (build->latch->refused)
            {
                list_free(&path); // the call is refused: what this one found is never read
                return;
            }
            if (!found)
            {
                statistics->unrouted++;
                list_free(&path);
                return;
            }
            routed->found = true;
            for (uint32_t index = 0; index < path.length; index++)
            {
                _push_point(&routed->path, 0, path.data[index]);
            }
            _push_point(&routed->raw, 0, route_point_t{connector.from.x, connector.from.y});
            _push_point(&routed->raw, 0, start);
            for (uint32_t index = 0; index < routed->path.length; index++)
            {
                _push_point(&routed->raw, 0, routed->path.data[index]);
            }
            _push_point(&routed->raw, 0, goal);
            _push_point(&routed->raw, 0, route_point_t{connector.to.x, connector.to.y});
            list_free(&path);
        }

        // ---- nudging ------------------------------------------------------------------------
        // Two passes over a route's **path** - its search's, from its from end's lead to its to end's:
        // the segments down, then the segments across, each over the lines its segments stand on.
        // **Only a lead is pinned**: the path's first and last segments move like any other, and a
        // jog joins a lead to the path where its end moved off the lead's far point.
        //
        // **A channel is the segments of one line that touch** - overlap, or meet end to end, since
        // two nets that meet at a point read as one joined to the other: one net running on itself is
        // one conductor and held to nothing among its own, each segment its own variable; two nets an
        // order and a spacing - one VPSC solve, each segment as near where it stands as the
        // separations let it. Where the order fits but the room is short, the spacing is halved until
        // it fits.
        //
        // **The order is the one that crosses least**. Two members are priced by
        // **the walk** - the stretch their routes share, out of this line both ways round every corner
        // both turn together, each piece the orders its walls allow and each end the side its routes
        // leave on: the least crossings with this piece held to each order, the rest free - or by a
        // kiss's, where the two meet end to end and both turn. The channel is ordered to give away
        // least, against the orders the walls force: by keys in turn - the crossings, the chosen room,
        // each wanted order reversed - each part whose wanted orders reach one another exactly by
        // subsets up to ROUTER_EXACT_ORDER members, past that by the rule of Eades, Lin and Smyth and
        // adjacent swaps. A route that comes back to its own end on the line is priced as it is
        // placed - a member of another net between its segment and that end is crossed by its jog -
        // and two that part turning two ways at one corner keep the order that runs neither one's next
        // segment over the other's corner. **Room over order**: where the order chosen does not fit
        // the windows, the order by room, which fits wherever any does; only a channel no order fits
        // stays as it was routed - two nets on one line where neither can move.
        //
        // **The first pass reads the room it takes from the second.** A segment down that must leave
        // its line one way - walled the other, and sharing a length with another net's segment walled
        // both ways, or stood on by its lead or joint - lengthens its segments across past the grown
        // edges ending at their corners, which its walk reads as walls (the forced room). On a line
        // whose members have moves that do so - its movers - who moves is chosen (_parting_choose):
        // each mover's sign, west, stay or east, priced with the moves made and each move's cost across
        // charged once, the cheapest realised as windows; and such a move is the order's second key
        // (the chosen room).
        //
        // **Everything else is a wall a quarter of the way to it**: the nearest segment of another
        // line that overlaps it, on each side; its own route's segments of the axis two along; the
        // routes' ends of other nets beside it and their leads' far points; in the second pass the
        // ends the first pass's lines keep apart; and the obstacles' grown edges.
        // Two neighbours that each stop a quarter of the way never meet nor pass, so a route keeps
        // its order and no stretch is shared, with nothing between channels. The walls are read from
        // the paths as searched in the first pass, and from the first pass's paths in the second.
        //
        // **What stands on a line** is in its channel's order and solve, held where it is: another
        // net's lead lying on the line, a lead's two ends and a joint - one place, which a member is
        // below or above whole. A segment touching one leaves the line the spacing from it, as from a
        // segment of another net - halved with the rest where the room is short - to the side that
        // crosses less: a point's lead or route going on across the line is crossed toward it, a lead
        // lying on the line is priced by the walk. One with no room either side stays, on it. A wall and
        // what stands are fixed variables of the solve, held to the bit, and so is everything held
        // against them.
        //
        // **A channel is solved in its line's own frame** - every wall read as how far off the line,
        // its windows and its solve so - so its nudging is a function of the scene's shape and not of
        // where it stands: a diagram 2^36 grids out is nudged as it is at the origin, to what float64
        // says there.
        //
        // **A call solves only the lines that can have changed**: a line a segment came to, left or
        // changed on, a line where something came to stand or left it over a segment, and a line whose
        // walls read what moved - a segment of another line within twice its reach, an obstacle within
        // its reach, an end the second pass keeps apart - and, since the first pass's walk reads a
        // route's other lines down, every line down of a route with a member on one of those. Every
        // line is a function of its segments, its walls and its routes' paths alone, so the lines kept
        // are what solving them again would give; and from nothing every line is new, so both are one
        // path.

        struct _member_t // a segment as a pass sees it, on its line
        {
            uint64_t connector;  // its connector's id
            uint32_t index;      // its first point in its path
            float64_t low, high; // its extent along the line
            float64_t key[4];    // its connector's ends: the tie's geometry
            uint64_t net;
            float64_t result; // where the pass put it
            bool fixed;       // pinned where it stands: a jog the first pass made, or where a jog of the second would begin
            bool point;       // a lead's far point on a line of segments down, where a jog of the second pass would grow along it: of no length, its segment across `index`
            int32_t away;     // in an index of stands, a point's: the side across its line its lead or route goes on toward, 0 for along it or both
        };

        struct _line_t
        {
            float64_t position;
            list_t<_member_t> members; // by low, high, the ends, then the ids
            float64_t reach;           // the largest of its channels' reaches; 0 where nothing on it parts
            uint32_t moved;            // its members the pass moved
            bool dirty;
        };

        struct _index_t // the lines of one axis, by position
        {
            list_t<float64_t> positions; // sorted
            list_t<uint32_t> slots;      // each position's line
            list_t<_line_t> lines;
            list_t<uint32_t> spare; // lines with no members, to be used again
        };

        static void _index_init(_index_t *index, allocator_t *allocator)
        {
            *index = {};
            list_init(&index->positions, allocator);
            list_init(&index->slots, allocator);
            list_init(&index->lines, allocator);
            list_init(&index->spare, allocator);
        }

        static void _index_free(_index_t *index)
        {
            for (uint32_t slot = 0; slot < index->lines.length; slot++)
            {
                list_free(&index->lines.data[slot].members);
            }
            list_free(&index->positions);
            list_free(&index->slots);
            list_free(&index->lines);
            list_free(&index->spare);
        }

        static void _index_copy(_index_t *to, const _index_t &from, allocator_t *allocator)
        {
            _index_init(to, allocator);
            for (uint32_t index = 0; index < from.positions.length; index++)
            {
                list_push(&to->positions, from.positions.data[index]);
                list_push(&to->slots, from.slots.data[index]);
            }
            // a line's members are made here, its own: the room for the line first, so none is left owned by nothing.
            // Refused, the copy is short, and the latch its allocator is says so
            if (!list_reserve(&to->lines, from.lines.length))
            {
                return;
            }
            for (uint32_t slot = 0; slot < from.lines.length; slot++)
            {
                _line_t line = from.lines.data[slot];
                list_init(&line.members, allocator, from.lines.data[slot].members.length);
                for (uint32_t at = 0; at < from.lines.data[slot].members.length; at++)
                {
                    list_push(&line.members, from.lines.data[slot].members.data[at]);
                }
                list_push_reserved(&to->lines) = line;
            }
            for (uint32_t index = 0; index < from.spare.length; index++)
            {
                list_push(&to->spare, from.spare.data[index]);
            }
        }

        static uint32_t _index_at(const _index_t *index, float64_t position) // the place of the first position not below
        {
            uint32_t low = 0;
            uint32_t high = index->positions.length;
            while (low < high)
            {
                uint32_t middle = (low + high) / 2;
                if (index->positions.data[middle] < position)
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

        static _line_t *_index_line(const _index_t *index, float64_t position)
        {
            uint32_t at = _index_at(index, position);
            return at < index->positions.length && index->positions.data[at] == position ? (_line_t *)&index->lines.data[index->slots.data[at]] : nullptr;
        }

        static bool _member_before(const _member_t &a, const _member_t &b)
        {
            if (a.low != b.low)
            {
                return a.low < b.low;
            }
            if (a.high != b.high)
            {
                return a.high < b.high;
            }
            for (uint32_t at = 0; at < 4; at++)
            {
                if (a.key[at] != b.key[at])
                {
                    return a.key[at] < b.key[at];
                }
            }
            if (a.connector != b.connector)
            {
                return a.connector < b.connector; // identical geometry across nets: the one thing left to tell them by
            }
            return a.index < b.index;
        }

        // A member put on its line, the line made where there is none. **The rooms first**: a new
        // line's position and slot are had before anything moves, so the two never part, and the member goes in by
        // list_insert. Refused, false - at worst a new line with no member yet, which the call's latch empties with
        // everything else.
        static bool _index_insert(_index_t *index, allocator_t *allocator, float64_t position, const _member_t &member)
        {
            uint32_t at = _index_at(index, position);
            _line_t *line = nullptr;
            if (at < index->positions.length && index->positions.data[at] == position)
            {
                line = &index->lines.data[index->slots.data[at]];
            }
            else
            {
                if (!list_reserve_more(&index->positions, 1) || !list_reserve_more(&index->slots, 1))
                {
                    return false;
                }
                uint32_t slot = 0;
                if (index->spare.length)
                {
                    slot = index->spare.data[--index->spare.length];
                }
                else
                {
                    slot = index->lines.length;
                    _line_t made = {};
                    list_init(&made.members, allocator);
                    if (!list_push(&index->lines, made))
                    {
                        return false;
                    }
                }
                line = &index->lines.data[slot];
                line->position = position;
                line->reach = 0.0;
                line->moved = 0;
                list_clear(&line->members);
                list_insert(&index->positions, at, position); // into room had
                list_insert(&index->slots, at, slot);
            }
            uint32_t place = line->members.length;
            while (place > 0 && _member_before(member, line->members.data[place - 1]))
            {
                place--;
            }
            if (!list_insert(&line->members, place, member))
            {
                return false;
            }
            line->dirty = true;
            return true;
        }

        // A member taken off its line; the line given up where it is left with none.
        static void _index_remove(_index_t *index, float64_t position, uint64_t connector, uint32_t segment)
        {
            uint32_t at = _index_at(index, position);
            if (at >= index->positions.length || index->positions.data[at] != position)
            {
                return;
            }
            uint32_t slot = index->slots.data[at];
            _line_t *line = &index->lines.data[slot];
            for (uint32_t member = 0; member < line->members.length; member++)
            {
                if (line->members.data[member].connector != connector || line->members.data[member].index != segment)
                {
                    continue;
                }
                if (line->members.data[member].result != position)
                {
                    line->moved--;
                }
                list_remove_ordered(&line->members, member);
                line->dirty = true;
                if (!line->members.length)
                {
                    line->reach = 0.0;
                    line->moved = 0;
                    line->dirty = false;
                    list_push(&index->spare, slot);
                    memmove(index->positions.data + at, index->positions.data + at + 1, sizeof(float64_t) * (index->positions.length - 1 - at));
                    memmove(index->slots.data + at, index->slots.data + at + 1, sizeof(uint32_t) * (index->slots.length - 1 - at));
                    index->positions.length--;
                    index->slots.length--;
                }
                return;
            }
        }

        static float64_t _index_reach(const _index_t *index) // the largest reach of any line
        {
            float64_t reach = 0.0;
            for (uint32_t at = 0; at < index->slots.length; at++)
            {
                reach = maximum(reach, index->lines.data[index->slots.data[at]].reach);
            }
            return reach;
        }

        static uint32_t _index_moved(const _index_t *index)
        {
            uint32_t moved = 0;
            for (uint32_t at = 0; at < index->slots.length; at++)
            {
                moved += index->lines.data[index->slots.data[at]].moved;
            }
            return moved;
        }

        static bool _overlap(float64_t low_a, float64_t high_a, float64_t low_b, float64_t high_b)
        {
            return minimum(high_a, high_b) - maximum(low_a, low_b) > 0.0;
        }

        // Two segments of one line that share a point - end to end at least. Two nets that meet so
        // meet at a corner each, which reads as one joined to the other: a pass parts them as it parts
        // two that run on one another, and a neighbour's line is read as far as it touches.
        static bool _touch(float64_t low_a, float64_t high_a, float64_t low_b, float64_t high_b)
        {
            return minimum(high_a, high_b) - maximum(low_a, low_b) >= 0.0;
        }

        // A segment came, went or changed at `position` over [low, high]: every other line whose
        // walls could read it - within twice its reach, with a member it touches - is to be solved
        // again.
        static void _dirty_near(_index_t *index, float64_t reach, float64_t position, float64_t low, float64_t high)
        {
            for (uint32_t at = _index_at(index, position - 2.0 * reach); at < index->positions.length && index->positions.data[at] <= position + 2.0 * reach; at++)
            {
                _line_t *line = &index->lines.data[index->slots.data[at]];
                if (line->dirty || line->reach <= 0.0 || fabs(line->position - position) > 2.0 * line->reach)
                {
                    continue;
                }
                for (uint32_t member = 0; member < line->members.length; member++)
                {
                    if (_touch(line->members.data[member].low, line->members.data[member].high, low, high))
                    {
                        line->dirty = true;
                        break;
                    }
                }
            }
        }

        // Something stood on a line or left it at `position` over [low, high]: the line, where a member
        // touches it - only a member it touches reads it.
        static void _dirty_stand(_index_t *index, float64_t position, float64_t low, float64_t high)
        {
            _line_t *line = _index_line(index, position);
            for (uint32_t member = 0; line && !line->dirty && member < line->members.length; member++)
            {
                if (_touch(line->members.data[member].low, line->members.data[member].high, low, high))
                {
                    line->dirty = true;
                }
            }
        }

        // An obstacle moved, came or went: every line whose walls could read it - its band within the
        // line's reach, with a member alongside it - is to be solved again.
        static void _dirty_by(_index_t *index, float64_t reach, bool vertical, const _rect_t &rect)
        {
            float64_t cross_low = vertical ? rect.left : rect.top;
            float64_t cross_high = vertical ? rect.right : rect.bottom;
            float64_t along_low = vertical ? rect.top : rect.left;
            float64_t along_high = vertical ? rect.bottom : rect.right;
            for (uint32_t at = _index_at(index, cross_low - reach); at < index->positions.length && index->positions.data[at] <= cross_high + reach; at++)
            {
                _line_t *line = &index->lines.data[index->slots.data[at]];
                if (line->dirty || line->reach <= 0.0 || line->position < cross_low - line->reach || line->position > cross_high + line->reach)
                {
                    continue;
                }
                for (uint32_t member = 0; member < line->members.length; member++)
                {
                    if (along_low < line->members.data[member].high && along_high > line->members.data[member].low)
                    {
                        line->dirty = true;
                        break;
                    }
                }
            }
        }

        // An obstacle moved, came or went, for the lines no solve takes a reach from - the first pass's lines across, whose
        // walk reads walls at reach 0: each line on its top or bottom edge with a member touching that edge, its corners
        // among it, marked, and each such member's route pushed to `routes` once.
        static void _dirty_edge(_index_t *index, const _rect_t &rect, map_t<uint64_t, bool> *seen, list_t<uint64_t> *routes)
        {
            float64_t edges[2] = {rect.top, rect.bottom};
            for (uint32_t side = 0; side < 2; side++)
            {
                _line_t *line = _index_line(index, edges[side]);
                for (uint32_t member = 0; line && member < line->members.length; member++)
                {
                    const _member_t &touching = line->members.data[member];
                    if (!_touch(touching.low, touching.high, rect.left, rect.right))
                    {
                        continue;
                    }
                    line->dirty = true;
                    if (!map_has(seen, touching.connector))
                    {
                        map_set(seen, touching.connector, true);
                        list_push(routes, touching.connector);
                    }
                }
            }
        }

        // The nearest obstacle walls either side of a segment within `reach`, as how far off its line
        // they stand: the grown edges of the obstacles beside it over its extent, through the cells of
        // that band. One that holds the segment's line inside is no wall: the segment stands in it by an
        // exemption.
        static void _obstacle_walls(const _build_t *build, bool vertical, float64_t position, float64_t segment_low, float64_t segment_high, float64_t reach, float64_t *low, float64_t *high)
        {
            const _cells_t &cells = build->cells;
            float64_t x0 = vertical ? position - reach : segment_low;
            float64_t x1 = vertical ? position + reach : segment_high;
            float64_t y0 = vertical ? segment_low : position - reach;
            float64_t y1 = vertical ? segment_high : position + reach;
            for (int64_t cx = _cell(x0, cells.size); cx <= _cell(x1, cells.size); cx++)
            {
                for (int64_t cy = _cell(y0, cells.size); cy <= _cell(y1, cells.size); cy++)
                {
                    const uint64_t *range = map_get(&cells.ranges, _cell_key(cx, cy));
                    if (!range)
                    {
                        continue;
                    }
                    uint32_t first = (uint32_t)(*range >> 32);
                    uint32_t count = (uint32_t)(*range & 0xffffffffu);
                    for (uint32_t at = first; at < first + count; at++)
                    {
                        const _rect_t &rect = build->grown[cells.items.data[at]];
                        float64_t along_low = vertical ? rect.top : rect.left;
                        float64_t along_high = vertical ? rect.bottom : rect.right;
                        if (!(along_low < segment_high && along_high > segment_low))
                        {
                            continue;
                        }
                        float64_t cross_low = vertical ? rect.left : rect.top;
                        float64_t cross_high = vertical ? rect.right : rect.bottom;
                        if (cross_high <= position)
                        {
                            *low = maximum(*low, cross_high - position);
                        }
                        else if (cross_low >= position)
                        {
                            *high = minimum(*high, cross_low - position);
                        }
                    }
                }
            }
        }

        // A quarter of the way to a place `offset` off a line, as how far off it: two that each go no
        // further toward the other never meet nor pass, half the way between them left clear. A wall is
        // read off the line from the start and never placed where the diagram stands and taken back: a
        // difference of two places this near is exact, a place added back at the diagram's magnitude is
        // not, and 2^36 grids out its rounding moved a wall onto a halved spacing's threshold (the routing
        // fuzz's seed 1804) - the windows would ask a channel there what they ask of it near the origin.
        static float64_t _quarter_way(float64_t offset)
        {
            return offset * 0.25;
        }

        static void _wall_toward(float64_t offset, float64_t *low, float64_t *high)
        {
            if (offset < 0.0)
            {
                *low = maximum(*low, _quarter_way(offset));
            }
            else if (offset > 0.0)
            {
                *high = minimum(*high, _quarter_way(offset));
            }
        }

        // ---- the routes' paths, and where two part --------------------------------------------

        static _routed_t *_routed_at(list_t<_routed_t> *routes, uint64_t id)
        {
            uint32_t low = 0;
            uint32_t high = routes->length;
            while (low < high)
            {
                uint32_t middle = (low + high) / 2;
                if (routes->data[middle].input.id < id)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low < routes->length && routes->data[low].input.id == id ? &routes->data[low] : nullptr;
        }

        struct _shape_t // a path, and the way its route goes on past each end: into its lead, or _FREE where the end is the route's
        {
            const route_point_t *points;
            uint32_t count;
            uint32_t head; // from the path's first point, walking back
            uint32_t tail; // from its last, walking on
        };

        // How a route goes on from point `at` on its path's segment `index`, walking `w`: straight
        // on, a turn to `direction` into segment `next` or into its lead, or its end.
        enum class _going_t : uint32_t
        {
            straight = 0,
            turn,
            end,
        };
        struct _continuation_t
        {
            _going_t going;
            uint32_t direction;
            uint32_t next;
            bool lead; // the turn is into its lead: nothing past it to walk
        };

        static float64_t _along(route_point_t from, route_point_t to, uint32_t w) // how far `to` stands past `from` along w
        {
            switch (w)
            {
            case _EAST:
                return to.x - from.x;
            case _WEST:
                return from.x - to.x;
            case _SOUTH:
                return to.y - from.y;
            case _NORTH:
                return from.y - to.y;
            }
            return 0.0;
        }

        static _continuation_t _continuation(const _shape_t &route, uint32_t index, bool forward, route_point_t at, uint32_t w)
        {
            route_point_t far = forward ? route.points[index + 1] : route.points[index];
            if (_along(at, far, w) > 0.0)
            {
                return {_going_t::straight, w, index, false};
            }
            if (forward ? index + 2 >= route.count : index == 0)
            {
                uint32_t lead = forward ? route.tail : route.head;
                if (lead == _FREE)
                {
                    return {_going_t::end, _FREE, index, false};
                }
                if (lead == w)
                {
                    return {_going_t::straight, w, index, true};
                }
                return {_going_t::turn, lead, index, true};
            }
            uint32_t next = forward ? index + 1 : index - 1;
            route_point_t a = route.points[next];
            route_point_t b = route.points[next + 1];
            return {_going_t::turn, forward ? _direction_of(a, b) : _direction_of(b, a), next, false};
        }

        // ---- a pass ------------------------------------------------------------------------

        struct _pair_t
        {
            uint32_t first, second;
            uint32_t component;
        };

        static constexpr uint32_t _REFUSED = 1000000u; // an order the walls refuse, in crossings

        struct _piece_t // a piece of a stretch two routes share: the orders the walls leave it in the stretch's frame, its axis, A's and B's segments
        {
            bool left, right;
            bool down;
            uint32_t segment_a, segment_b;
        };

        struct _stretch_t
        {
            uint32_t count;     // its pieces, in the pass's `frame`
            uint32_t start;     // the piece the walk began on
            int32_t want_first; // the side A goes off on at the frame's first end: +1 its left, -1 its right, 0 neither says
            int32_t want_last;
            bool hard_first, hard_last; // an end where the two part turning two ways at one corner: the other order there
                                        // runs each one's next segment over the other's corner, on one line - refused
            bool residue;               // a piece neither route can leave either way
            bool left_is_low;           // A on the left of B on the piece begun on is A at the lower place across the line
        };

        struct _price_t // what each order of two members of a channel costs, in crossings
        {
            uint32_t low, high; // the first below the second, above it: _REFUSED where the walls refuse it
            bool prefer_low;    // where the two cost the same, the stretch's own order
            bool priced;        // false where nothing prices them: they share no length and meet in no kiss
        };

        struct _mover_t // a member of a first-pass line whose move one way or the other lengthens a segment across past a corner
        {
            uint32_t variable;
            bool allowed[2];    // west, east: its window lets it go
            uint32_t first[2];  // its corners each way, in the pass's `moves`
            uint32_t count[2];  // 0: a move that walls nothing
            uint32_t across[2]; // what each move costs across (_parting_across)
        };

        struct _forced_t // a corner of a route's segment across that a forced move of its segment down lengthens
        {
            float64_t y, corner;
            int32_t toward; // the way the segment across lengthens: -1 west, +1 east
        };

        struct _walk_shape_t // a route end to end, as the walk sees it
        {
            const route_point_t *points;
            uint32_t count;
            const _routed_t *routed;
        };

        // What an order of a channel gives away, by its keys in turn: the crossings; the chosen rooms it
        // goes against (a second key, never a hard order); and the wanted orders it
        // reverses, where the two before tie the stretch's own order the wanted one. Compared key by key, so no sum of a later
        // key ever outweighs one of an earlier, however many pairs a channel holds.
        struct _given_t
        {
            int64_t crossings; // _NO_ORDER where a wall forbids the order
            int64_t corners;
            int64_t reversals;
        };

        static constexpr int64_t _NO_ORDER = (int64_t)(~0ull >> 2); // a reversal a wall forbids: past any sum of crossings that may be given away

        static constexpr uint8_t _BLOCKS_LOW = 1, _BLOCKS_HIGH = 2; // a member's chosen room: the sides its move may not take

        static _given_t _given_refused()
        {
            return {_NO_ORDER, 0, 0};
        }

        static bool _given_is_refused(const _given_t &given)
        {
            return given.crossings >= _NO_ORDER;
        }

        static bool _given_none(const _given_t &given)
        {
            return given.crossings == 0 && given.corners == 0 && given.reversals == 0;
        }

        static _given_t _given_add(const _given_t &a, const _given_t &b)
        {
            if (_given_is_refused(a) || _given_is_refused(b))
            {
                return _given_refused();
            }
            return {a.crossings + b.crossings, a.corners + b.corners, a.reversals + b.reversals};
        }

        static bool _given_less(const _given_t &a, const _given_t &b)
        {
            if (a.crossings != b.crossings)
            {
                return a.crossings < b.crossings;
            }
            if (a.corners != b.corners)
            {
                return a.corners < b.corners;
            }
            return a.reversals < b.reversals;
        }

        struct _pass_t
        {
            allocator_t *allocator;
            const _build_t *build;
            list_t<_routed_t> *routes;
            bool vertical; // the first pass: segments down, at an x
            float64_t spacing;
            _index_t *index;
            const _index_t *apart;        // the second pass's: the first's segments down at their new x
            const _index_t *ends;         // the routes' ends, by the pass's cross: a segment that swept past one would cross its lead
            const _index_t *stands;       // what stands on the pass's lines: a lead lying on one, a lead's ends, a joint
            const _index_t *crosses;      // the first pass's: the paths' segments across, by y - the lines a segment down's move lengthens into
            map_t<uint64_t, bool> *moved; // the connectors whose segments this pass's solves moved
            router_statistics_t *statistics;
            // the walk's: the second pass's shapes, and the first pass's forced corners, of each route asked
            map_t<uint64_t, uint64_t> shapes; // a connector to (offset << 32 | count) in `shape_points`
            list_t<route_point_t> shape_points;
            map_t<uint64_t, uint64_t> forced_at; // a connector to (offset << 32 | count) in `forced`
            list_t<_forced_t> forced;
            // the first pass's partings: the corners the moves priced lengthen past, each read by its own route's walk
            list_t<_forced_t> parting;
            list_t<uint64_t> parting_connectors; // each corner's route
            list_t<_forced_t> moves;             // each mover's corners each way
            list_t<uint32_t> move_segments;      // and each one's segment across in the mover's raw route
            list_t<_mover_t> movers;
            list_t<uint32_t> mover_of;   // each variable's place in `movers`, _NONE for none
            list_t<uint32_t> pair_roots; // each separation's two, as members of the line
            list_t<_price_t> priced;     // the separations' prices under an assignment of the movers' signs
            list_t<_price_t> price_memo; // and as asked, by separation and the two's signs
            list_t<uint8_t> price_known;
            list_t<_piece_t> covered; // the pieces of the pairs across a move's walks took, the other's connector in `covered_connectors`
            list_t<uint64_t> covered_connectors;
            list_t<_piece_t> way_pieces[2];
            list_t<_piece_t> frame;
            list_t<int32_t> held, assignment;
            list_t<uint32_t> forward_cost, backward_cost; // two a piece
            // the channel's
            list_t<_member_t> channel; // the line's members, and what stands on the line among them, by low
            list_t<uint32_t> line_of;  // each one's place in the line's members, _NONE for what stands
            list_t<uint32_t> chain;
            list_t<uint32_t> separations;   // pairs of the line's candidates, flat
            list_t<uint32_t> channel_pairs; // one channel's, as pairs of its variables
            list_t<uint32_t> triples;       // and its comings back, flat: a variable, the route's segment it would lie between, that route's end
            list_t<_price_t> prices;        // each of those's
            list_t<uint32_t> variable_of, roots;
            list_t<_vpsc_variable_t> variables;
            list_t<_vpsc_constraint_t> constraints;
            list_t<float64_t> positions, lows, highs, earliest, plain_lows, plain_highs;
            list_t<uint32_t> members_of, rank;
            list_t<_pair_t> edges;
            list_t<uint8_t> corner_blocks; // each variable's chosen room, the first pass's: _BLOCKS_LOW, _BLOCKS_HIGH
            // the minimiser's
            list_t<_given_t> reverse; // count by count: what placing the row above the column gives away
            list_t<uint32_t> order, place, part_of, members, stack, low_link, visit;
            list_t<uint8_t> on_stack, placed, linked, below_state;
            list_t<uint64_t> below_cost;
            list_t<uint32_t> element_of, element_order, element_triples;
            list_t<int32_t> element_side;
            list_t<_given_t> best;
            list_t<uint8_t> best_top;
        };

        // A room of the call's was refused: the pass goes no further than it must to leave nothing read
        // past a block, and the call ends at its next boundary.
        static bool _pass_refused(const _pass_t *pass) { return pass->build->latch->refused; }

        static _walk_shape_t _walk_shape(_pass_t *pass, uint64_t connector)
        {
            const _routed_t *routed = _routed_at(pass->routes, connector);
            if (pass->vertical)
            {
                return {routed->raw.data, routed->raw.length, routed};
            }
            const uint64_t *at = map_get(&pass->shapes, connector);
            if (!at)
            {
                return {nullptr, 0, routed}; // its room was refused: no shape, and the call's latch ends it
            }
            return {pass->shape_points.data + (*at >> 32), (uint32_t)(*at & 0xffffffffu), routed};
        }

        // The second pass's shape of a route - its from end, its middle, its to end, as the search's raw route is the
        // first's - made the first time it is asked. Every shape a price reads is made before any is read, the points'
        // list growing.
        static void _walk_shape_make(_pass_t *pass, uint64_t connector)
        {
            if (pass->vertical || map_has(&pass->shapes, connector))
            {
                return;
            }
            const _routed_t *routed = _routed_at(pass->routes, connector);
            uint32_t offset = pass->shape_points.length;
            _push_point(&pass->shape_points, offset, route_point_t{routed->input.from.x, routed->input.from.y});
            for (uint32_t index = 0; index < routed->middle.length; index++)
            {
                _push_point(&pass->shape_points, offset, routed->middle.data[index]);
            }
            _push_point(&pass->shape_points, offset, route_point_t{routed->input.to.x, routed->input.to.y});
            map_set(&pass->shapes, connector, ((uint64_t)offset << 32) | (uint64_t)(pass->shape_points.length - offset));
        }

        // The segment of a shape holding a member's extent on the line at `position`, or _NONE.
        static uint32_t _walk_segment(const _walk_shape_t &shape, bool vertical, float64_t position, float64_t low, float64_t high)
        {
            for (uint32_t segment = 0; segment + 1 < shape.count; segment++)
            {
                route_point_t a = shape.points[segment];
                route_point_t b = shape.points[segment + 1];
                bool down = a.x == b.x && a.y != b.y;
                bool across = a.y == b.y && a.x != b.x;
                if (vertical ? !down : !across)
                {
                    continue;
                }
                float64_t at = vertical ? a.x : a.y;
                float64_t segment_low = vertical ? minimum(a.y, b.y) : minimum(a.x, b.x);
                float64_t segment_high = vertical ? maximum(a.y, b.y) : maximum(a.x, b.x);
                if (at == position && segment_low <= low && high <= segment_high)
                {
                    return segment;
                }
            }
            return _NONE;
        }

        // The edges of the obstacles ending at a corner (`corner`, `y`) the way `toward` goes (-1 west, +1 east), on the line
        // y: whether one stands above the line there, and whether one below.
        static void _corner_edges(const _build_t *build, float64_t corner, float64_t y, int32_t toward, bool *above, bool *below)
        {
            uint32_t count = 0;
            const uint32_t *near = _cells_at(&build->cells, corner, y, &count);
            for (uint32_t at = 0; at < count; at++)
            {
                const _rect_t &rect = build->grown[near[at]];
                bool ends_there = toward < 0 ? (rect.right == corner && rect.left < corner) : (rect.left == corner && rect.right > corner);
                if (!ends_there)
                {
                    continue;
                }
                *above = *above || rect.bottom == y;
                *below = *below || rect.top == y;
            }
        }

        // The corners of a route's segments across at the two ends of its raw segment down `segment` that a move of it toward
        // `toward` (-1 west, +1 east) lengthens - not a lead, which the move leaves where it is and joins by a jog: into `out`,
        // and each one's segment across into `segments` where it is given.
        static void _lengthened(const _routed_t &routed, uint32_t segment, int32_t toward, list_t<_forced_t> *out, list_t<uint32_t> *segments)
        {
            const list_t<route_point_t> &raw = routed.raw;
            route_point_t ends[2] = {{routed.input.from.x, routed.input.from.y}, {routed.input.to.x, routed.input.to.y}};
            route_point_t fars[2] = {routed.start, routed.goal};
            float64_t x = raw.data[segment].x;
            for (uint32_t end = 0; end < 2; end++)
            {
                if (end ? segment + 2 >= raw.length : segment == 0)
                {
                    continue;
                }
                uint32_t across = end ? segment + 1 : segment - 1;
                route_point_t c0 = raw.data[across];
                route_point_t c1 = raw.data[across + 1];
                if (c0.y != c1.y || c0.x == c1.x)
                {
                    continue;
                }
                float64_t far = c0.x == x ? c1.x : c0.x;
                if ((far - x) * (float64_t)toward >= 0.0)
                {
                    continue; // the move shortens it
                }
                bool lead = false;
                for (uint32_t side = 0; side < 2 && !lead; side++)
                {
                    lead = !(ends[side].x == fars[side].x && ends[side].y == fars[side].y) && ends[side].y == fars[side].y && fars[side].y == c0.y && fars[side].x == x;
                }
                // `out` and `segments` are read by one index: both rooms first, or neither is pushed -
                // the call's latch has the refusal
                if (!lead && list_reserve_more(out, 1) && (!segments || list_reserve_more(segments, 1)))
                {
                    list_push_reserved(out) = _forced_t{c0.y, x, toward};
                    if (segments)
                    {
                        list_push_reserved(segments) = across;
                    }
                }
            }
        }

        // **The forced room**, the property's fact written here on its own: a
        // segment down of a route's raw route that shares a length with another net's segment held on both sides at reach
        // 0, or that another net's lead or joint stands on, and is itself walled one way, must leave its line the other way
        // - nudging never leaves two nets on one line - so each of its segments across that the move lengthens comes to run
        // beside an obstacle's grown edge ending at their corner. Read from the searched paths on the first pass's lines,
        // what stands on them and the obstacles - never from a solve - and only in the first pass, whose walk prices its
        // stretches' segments across with it. A route's are found the first time they are asked.
        static void _forced_make(_pass_t *pass, const _routed_t &routed)
        {
            uint64_t connector = routed.input.id;
            if (map_has(&pass->forced_at, connector))
            {
                return;
            }
            uint32_t offset = pass->forced.length;
            const list_t<route_point_t> &raw = routed.raw;
            route_point_t ends[2] = {{routed.input.from.x, routed.input.from.y}, {routed.input.to.x, routed.input.to.y}};
            route_point_t fars[2] = {routed.start, routed.goal};
            for (uint32_t segment = 0; segment + 1 < raw.length; segment++)
            {
                route_point_t d0 = raw.data[segment];
                route_point_t d1 = raw.data[segment + 1];
                if (d0.x != d1.x || d0.y == d1.y)
                {
                    continue;
                }
                float64_t x = d0.x;
                float64_t low = minimum(d0.y, d1.y);
                float64_t high = maximum(d0.y, d1.y);
                // the run past its leads, whose walls say where it can go; a lead whole does not move
                float64_t run_low = low;
                float64_t run_high = high;
                bool lead_whole = false;
                for (uint32_t side = 0; side < 2; side++)
                {
                    if ((ends[side].x == fars[side].x && ends[side].y == fars[side].y) || ends[side].x != fars[side].x || ends[side].x != x)
                    {
                        continue;
                    }
                    float64_t lead_low = minimum(ends[side].y, fars[side].y);
                    float64_t lead_high = maximum(ends[side].y, fars[side].y);
                    lead_whole = lead_whole || (lead_low <= low && high <= lead_high);
                    run_low = lead_low <= run_low && run_low < lead_high ? lead_high : run_low;
                    run_high = lead_low < run_high && run_high <= lead_high ? lead_low : run_high;
                }
                if (lead_whole)
                {
                    continue;
                }
                float64_t wall_low = -HUGE_VAL;
                float64_t wall_high = HUGE_VAL;
                _obstacle_walls(pass->build, true, x, run_low, run_high, 0.0, &wall_low, &wall_high);
                bool blocked_low = wall_low >= 0.0;
                bool blocked_high = wall_high <= 0.0;
                if (blocked_low == blocked_high)
                {
                    continue;
                }
                int32_t toward = blocked_low ? 1 : -1;
                // another net's segment on the line sharing a length with it, held on both sides at reach 0
                bool held = false;
                const _line_t *line = _index_line(pass->index, x);
                for (uint32_t at = 0; line && at < line->members.length && !held; at++)
                {
                    const _member_t &other = line->members.data[at];
                    if (other.net == routed.net || other.point || !_overlap(other.low, other.high, low, high))
                    {
                        continue;
                    }
                    float64_t other_low = -HUGE_VAL;
                    float64_t other_high = HUGE_VAL;
                    _obstacle_walls(pass->build, true, x, other.low, other.high, 0.0, &other_low, &other_high);
                    held = other_low >= 0.0 && other_high <= 0.0;
                }
                // or another net's lead or joint standing on it: a lead lying on the line, a lead's end, a joint
                const _line_t *stands = _index_line(pass->stands, x);
                for (uint32_t at = 0; stands && at < stands->members.length && !held; at++)
                {
                    const _member_t &stand = stands->members.data[at];
                    held = stand.net != routed.net && _touch(stand.low, stand.high, low, high);
                }
                if (held)
                {
                    _lengthened(routed, segment, toward, &pass->forced, nullptr);
                }
            }
            map_set(&pass->forced_at, connector, ((uint64_t)offset << 32) | (uint64_t)(pass->forced.length - offset));
        }

        // Which ways a piece [piece_low, piece_high] of a shape's segment can leave its line, as the property's room says: not
        // on a run the person drew, nor within one of its route's leads, from an end out to its far point,
        // nor a jog the first pass made (in the second);
        // not toward a grown obstacle's edge standing on the line beside the run past the leads, at reach 0; and in the first
        // pass, a segment across with a forced corner (_forced_make), or one a move priced lengthens (_parting_choose), reads
        // the edges ending at that corner the way it lengthens as beside it.
        static void _piece_room(_pass_t *pass, const _walk_shape_t &shape, uint32_t segment, float64_t piece_low, float64_t piece_high, bool *below, bool *above)
        {
            const _routed_t &routed = *shape.routed;
            route_point_t a = shape.points[segment];
            route_point_t b = shape.points[segment + 1];
            bool vertical = a.x == b.x;
            float64_t position = vertical ? a.x : a.y;
            float64_t low = vertical ? minimum(a.y, b.y) : minimum(a.x, b.x);
            float64_t high = vertical ? maximum(a.y, b.y) : maximum(a.x, b.x);
            const float64_t corner_low = low;
            const float64_t corner_high = high;
            *below = false;
            *above = false;
            if (routed.owned)
            {
                return; // a run the person drew stands where it is drawn, every piece of it
            }
            route_point_t ends[2] = {{routed.input.from.x, routed.input.from.y}, {routed.input.to.x, routed.input.to.y}};
            route_point_t fars[2] = {routed.start, routed.goal};
            for (uint32_t side = 0; side < 2; side++)
            {
                if (ends[side].x == fars[side].x && ends[side].y == fars[side].y)
                {
                    continue; // a free end: no lead
                }
                bool lead_vertical = ends[side].x == fars[side].x;
                if (lead_vertical != vertical || (vertical ? ends[side].x : ends[side].y) != position)
                {
                    continue;
                }
                float64_t lead_low = vertical ? minimum(ends[side].y, fars[side].y) : minimum(ends[side].x, fars[side].x);
                float64_t lead_high = vertical ? maximum(ends[side].y, fars[side].y) : maximum(ends[side].x, fars[side].x);
                if (lead_low <= piece_low && piece_high <= lead_high)
                {
                    return;
                }
                low = lead_low <= low && low < lead_high ? lead_high : low; // the run past a lead at the segment's low end
                high = lead_low < high && high <= lead_high ? lead_low : high;
            }
            if (!pass->vertical && !vertical && routed.middle.length >= 2)
            {
                for (uint32_t tail = 0; tail < 2; tail++)
                {
                    if (!(tail ? routed.tail_jog : routed.head_jog))
                    {
                        continue;
                    }
                    route_point_t j0 = tail ? routed.middle.data[routed.middle.length - 2] : routed.middle.data[0];
                    route_point_t j1 = tail ? routed.middle.data[routed.middle.length - 1] : routed.middle.data[1];
                    if (j0.y == position && j1.y == position && minimum(j0.x, j1.x) <= piece_low && piece_high <= maximum(j0.x, j1.x))
                    {
                        return; // a jog the first pass made, pinned
                    }
                }
            }
            float64_t wall_low = -HUGE_VAL;
            float64_t wall_high = HUGE_VAL;
            _obstacle_walls(pass->build, vertical, position, low, high, 0.0, &wall_low, &wall_high);
            bool blocked_low = wall_low >= 0.0;
            bool blocked_high = wall_high <= 0.0;
            if (pass->vertical && !vertical)
            {
                _forced_make(pass, routed);
                // Absent only where the map's room was refused: no corners, and the call's latch ends
                // it.
                const uint64_t *at = map_get(&pass->forced_at, routed.input.id);
                uint32_t forced_first = at ? (uint32_t)(*at >> 32) : 0;
                uint32_t forced_count = at ? (uint32_t)(*at & 0xffffffffu) : 0;
                for (uint32_t index = forced_first; index < forced_first + forced_count; index++)
                {
                    const _forced_t &corner = pass->forced.data[index];
                    if (corner.y != position || corner.corner != (corner.toward < 0 ? corner_low : corner_high))
                    {
                        continue;
                    }
                    _corner_edges(pass->build, corner.corner, position, corner.toward, &blocked_low, &blocked_high);
                }
                for (uint32_t index = 0; index < pass->parting.length; index++)
                {
                    const _forced_t &corner = pass->parting.data[index];
                    if (pass->parting_connectors.data[index] != routed.input.id || corner.y != position || corner.corner != (corner.toward < 0 ? corner_low : corner_high))
                    {
                        continue;
                    }
                    _corner_edges(pass->build, corner.corner, position, corner.toward, &blocked_low, &blocked_high);
                }
            }
            *below = !blocked_low;
            *above = !blocked_high;
        }

        // How a shape goes on past `at` on its segment `index` walking w: 0 straight on, 1 a turn left, 2 a turn right, 3 its
        // end; for a turn, the segment it turns into, walked the same way.
        static uint32_t _going(const _walk_shape_t &shape, uint32_t index, bool forward, route_point_t at, uint32_t w, uint32_t *next, uint32_t *direction)
        {
            route_point_t far = forward ? shape.points[index + 1] : shape.points[index];
            if (_along(at, far, w) > 0.0)
            {
                return 0;
            }
            if (forward ? index + 2 >= shape.count : index == 0)
            {
                return 3;
            }
            *next = forward ? index + 1 : index - 1;
            route_point_t a = shape.points[*next];
            route_point_t b = shape.points[*next + 1];
            *direction = forward ? _direction_of(a, b) : _direction_of(b, a);
            return *direction == _left_of(w) ? 1 : 2;
        }

        // **The walk**: the stretch two routes share, from the length A's segment `i` and B's segment `j`
        // hold together - or meet at, end to end - on one line, walked both ways around every corner both turn together to
        // where they part, as the property walks it: each piece's orders the walls leave it, in the frame of A walking
        // forward, in `frame` from the second way's end to the first's; the piece begun on; each end's side.
        static void _stretch(_pass_t *pass, const _walk_shape_t &a, uint32_t i, const _walk_shape_t &b, uint32_t j, _stretch_t *out)
        {
            route_point_t a0 = a.points[i], a1 = a.points[i + 1], b0 = b.points[j], b1 = b.points[j + 1];
            bool vertical = a0.x == a1.x;
            float64_t low = vertical ? maximum(minimum(a0.y, a1.y), minimum(b0.y, b1.y)) : maximum(minimum(a0.x, a1.x), minimum(b0.x, b1.x));
            float64_t high = vertical ? minimum(maximum(a0.y, a1.y), maximum(b0.y, b1.y)) : minimum(maximum(a0.x, a1.x), maximum(b0.x, b1.x));
            *out = {};
            int32_t sides[2] = {0, 0};
            bool hard[2] = {false, false};
            uint32_t w0 = _direction_of(a0, a1);
            out->left_is_low = w0 == _EAST || w0 == _NORTH;
            const uint32_t steps_maximum = a.count + b.count;
            for (uint32_t way = 0; way < 2; way++)
            {
                list_clear(&pass->way_pieces[way]);
                uint32_t w = way ? _opposite(w0) : w0;
                uint32_t ia = i;
                uint32_t ib = j;
                bool fa = way == 0;
                bool fb = (_direction_of(b0, b1) == w0) == (way == 0);
                float64_t piece_low = low;
                float64_t piece_high = high;
                bool piece_vertical = vertical;
                for (uint32_t steps = 0; steps < steps_maximum; steps++)
                {
                    float64_t position = piece_vertical ? a.points[ia].x : a.points[ia].y;
                    bool a_below = false, a_above = false, b_below = false, b_above = false;
                    _piece_room(pass, a, ia, piece_low, piece_high, &a_below, &a_above);
                    _piece_room(pass, b, ib, piece_low, piece_high, &b_below, &b_above);
                    if (!a_below && !a_above && !b_below && !b_above)
                    {
                        out->residue = true;
                    }
                    bool left_is_low = w == _EAST || w == _NORTH;
                    bool left = left_is_low ? (a_below || b_above) : (a_above || b_below);
                    bool right = left_is_low ? (a_above || b_below) : (a_below || b_above);
                    // in the frame, the first way's: the second walks the other way, so its left is the frame's right
                    list_push(&pass->way_pieces[way], way == 0 ? _piece_t{left, right, piece_vertical, ia, ib} : _piece_t{right, left, piece_vertical, ia, ib});
                    route_point_t end = piece_vertical ? route_point_t{position, w == _SOUTH ? piece_high : piece_low} : route_point_t{w == _EAST ? piece_high : piece_low, position};
                    uint32_t next_a = 0, next_b = 0, direction_a = 0, direction_b = 0;
                    uint32_t going_a = _going(a, ia, fa, end, w, &next_a, &direction_a);
                    uint32_t going_b = _going(b, ib, fb, end, w, &next_b, &direction_b);
                    if ((going_a == 1 || going_a == 2) && going_a == going_b)
                    {
                        // both round the corner: the stretch goes on
                        w = direction_a;
                        ia = next_a;
                        ib = next_b;
                        piece_vertical = !piece_vertical;
                        route_point_t na = fa ? a.points[ia + 1] : a.points[ia];
                        route_point_t nb = fb ? b.points[ib + 1] : b.points[ib];
                        float64_t start = piece_vertical ? end.y : end.x;
                        float64_t reach_a = piece_vertical ? na.y : na.x;
                        float64_t reach_b = piece_vertical ? nb.y : nb.x;
                        float64_t stop = (w == _EAST || w == _SOUTH) ? minimum(reach_a, reach_b) : maximum(reach_a, reach_b);
                        piece_low = minimum(start, stop);
                        piece_high = maximum(start, stop);
                        continue;
                    }
                    // A off on the left: +1; on the right: -1; neither says: 0, in this way's direction
                    int32_t side_a = going_a == 1 ? 1 : (going_a == 2 ? -1 : 0);
                    int32_t side_b = going_b == 1 ? 1 : (going_b == 2 ? -1 : 0);
                    sides[way] = (side_a && side_a != side_b) ? side_a : ((side_b && side_a != side_b) ? -side_b : 0);
                    hard[way] = side_a && side_b && side_a != side_b; // both turn at this corner, two ways
                    break;
                }
            }
            list_clear(&pass->frame);
            for (uint32_t at = pass->way_pieces[1].length; at > 1;)
            {
                at--;
                list_push(&pass->frame, pass->way_pieces[1].data[at]);
            }
            out->start = pass->frame.length;
            for (uint32_t at = 0; at < pass->way_pieces[0].length; at++)
            {
                list_push(&pass->frame, pass->way_pieces[0].data[at]);
            }
            out->count = pass->frame.length;
            out->want_first = -sides[1]; // the second way's end, turned into the frame
            out->want_last = sides[0];
            out->hard_first = hard[1];
            out->hard_last = hard[0];
        }

        // What an end costs a piece in the order `side` (+1 left, -1 right): a crossing where it contradicts the side the end
        // wants, refused where the end is hard.
        static uint32_t _end_cost(int32_t want, bool hard, int32_t side)
        {
            if (!want || want == side)
            {
                return 0;
            }
            return hard ? _REFUSED : 1u;
        }

        // The orders a piece may take: its walls', narrowed to one where `held` says (+1 left, -1 right, 0 free).
        static void _piece_orders(const _piece_t &piece, int32_t held, bool *left, bool *right)
        {
            *left = piece.left && held >= 0;
            *right = piece.right && held <= 0;
        }

        // The least a parting of the stretch crosses, two states along it - an order each piece - with each piece held as
        // `held` says (one a piece, or none): one at each change of order, one at each end its piece contradicts.
        static uint32_t _stretch_least(const _pass_t *pass, const _stretch_t &stretch, const int32_t *held)
        {
            uint32_t cost_left = _REFUSED;
            uint32_t cost_right = _REFUSED;
            for (uint32_t at = 0; at < stretch.count; at++)
            {
                bool left = false;
                bool right = false;
                _piece_orders(pass->frame.data[at], held ? held[at] : 0, &left, &right);
                if (at == 0)
                {
                    cost_left = left ? _end_cost(stretch.want_first, stretch.hard_first, 1) : _REFUSED;
                    cost_right = right ? _end_cost(stretch.want_first, stretch.hard_first, -1) : _REFUSED;
                    continue;
                }
                uint32_t next_left = left ? minimum(cost_left, cost_right + 1) : _REFUSED;
                uint32_t next_right = right ? minimum(cost_right, cost_left + 1) : _REFUSED;
                cost_left = minimum(next_left, _REFUSED);
                cost_right = minimum(next_right, _REFUSED);
            }
            uint32_t least = minimum(cost_left + _end_cost(stretch.want_last, stretch.hard_last, 1), cost_right + _end_cost(stretch.want_last, stretch.hard_last, -1));
            return least < _REFUSED ? least : _REFUSED;
        }

        // **One least assignment per stretch**, by a tie rule that is a pure function of the stretch, read the same from
        // every line of it: of the least partings, the one that begins in the order its first end wants (the left where it
        // says nothing) and keeps each order as long as a least parting lets it. Into the pass's `assignment`, +1 left, -1
        // right. **Its rooms refused**, false with no assignment written.
        static bool _stretch_assignment(_pass_t *pass, const _stretch_t &stretch)
        {
            uint32_t count = stretch.count;
            if (!list_resize(&pass->backward_cost, 2 * count) || !list_resize(&pass->assignment, count))
            {
                return false;
            }
            uint32_t *back = pass->backward_cost.data; // the least from each piece on, with it in each order: [2 at + 0] left, [2 at + 1] right
            for (uint32_t at = count; at > 0;)
            {
                at--;
                const _piece_t &piece = pass->frame.data[at];
                for (uint32_t state = 0; state < 2; state++)
                {
                    bool allowed = state == 0 ? piece.left : piece.right;
                    uint32_t cost = _REFUSED;
                    if (allowed)
                    {
                        if (at + 1 == count)
                        {
                            cost = _end_cost(stretch.want_last, stretch.hard_last, state == 0 ? 1 : -1);
                        }
                        else
                        {
                            cost = minimum(back[2 * (at + 1) + state], back[2 * (at + 1) + (1 - state)] + 1);
                        }
                    }
                    back[2 * at + state] = minimum(cost, _REFUSED);
                }
            }
            uint32_t first_left = minimum(back[0] + _end_cost(stretch.want_first, stretch.hard_first, 1), _REFUSED);
            uint32_t first_right = minimum(back[1] + _end_cost(stretch.want_first, stretch.hard_first, -1), _REFUSED);
            uint32_t least = minimum(first_left, first_right);
            uint32_t wanted = stretch.want_first < 0 ? 1u : 0u;
            uint32_t state = (wanted == 0 ? first_left : first_right) == least ? wanted : 1u - wanted;
            uint32_t spent = _end_cost(stretch.want_first, stretch.hard_first, state == 0 ? 1 : -1);
            pass->assignment.data[0] = state == 0 ? 1 : -1;
            for (uint32_t at = 1; at < count; at++)
            {
                if (spent + back[2 * at + state] != least)
                {
                    state = 1u - state;
                    spent++;
                }
                pass->assignment.data[at] = state == 0 ? 1 : -1;
            }
            return true;
        }

        // The sides A may take of B on one line of a kiss, held to `held` (+1, -1, or 0 free): none where the side held is one
        // the walls refuse, and 0 alone where they leave neither - the two stay on the line.
        static uint32_t _kiss_sides(bool positive, bool negative, int32_t held, int32_t *sides)
        {
            if (held)
            {
                if (!(held > 0 ? positive : negative))
                {
                    return 0;
                }
                sides[0] = held;
                return 1;
            }
            uint32_t count = 0;
            if (positive)
            {
                sides[count++] = 1;
            }
            if (negative)
            {
                sides[count++] = -1;
            }
            if (!count)
            {
                sides[count++] = 0;
            }
            return count;
        }

        // A point both shapes turn at, A's corner `i` and B's `j`, their four arms four ways: a kiss, which the touch rule
        // parts on the line of their arms down and the line of their arms across. Its least with A held to a side on the line
        // down (`held_x`: +1 east, -1 west, 0 free) and on the line across (`held_y`: +1 south, -1 north): 2 where every side
        // the walls allow interleaves the two, as the property prices it. False where it is no kiss or neither can move.
        static bool _kiss_least(_pass_t *pass, const _walk_shape_t &a, uint32_t i, const _walk_shape_t &b, uint32_t j, int32_t held_x, int32_t held_y, uint32_t *least)
        {
            if (i == 0 || i + 1 >= a.count || j == 0 || j + 1 >= b.count || a.points[i].x != b.points[j].x || a.points[i].y != b.points[j].y)
            {
                return false;
            }
            route_point_t p = a.points[i];
            uint32_t arms_a[2] = {_direction_of(p, a.points[i - 1]), _direction_of(p, a.points[i + 1])};
            uint32_t arms_b[2] = {_direction_of(p, b.points[j - 1]), _direction_of(p, b.points[j + 1])};
            bool turn_a = (arms_a[0] >> 1) != (arms_a[1] >> 1);
            bool turn_b = (arms_b[0] >> 1) != (arms_b[1] >> 1);
            bool shared = arms_a[0] == arms_b[0] || arms_a[0] == arms_b[1] || arms_a[1] == arms_b[0] || arms_a[1] == arms_b[1];
            if (!turn_a || !turn_b || shared)
            {
                return false;
            }
            // each one's arm down and arm across, the segment each arm is of
            uint32_t down_a = arms_a[0] >= _SOUTH ? 0 : 1;
            uint32_t down_b = arms_b[0] >= _SOUTH ? 0 : 1;
            uint32_t segment_down_a = down_a ? i : i - 1, segment_across_a = down_a ? i - 1 : i;
            uint32_t segment_down_b = down_b ? j : j - 1, segment_across_b = down_b ? j - 1 : j;
            bool room[4][2] = {};
            _piece_room(pass, a, segment_down_a, p.y, p.y, &room[0][0], &room[0][1]);
            _piece_room(pass, b, segment_down_b, p.y, p.y, &room[1][0], &room[1][1]);
            _piece_room(pass, a, segment_across_a, p.x, p.x, &room[2][0], &room[2][1]);
            _piece_room(pass, b, segment_across_b, p.x, p.x, &room[3][0], &room[3][1]);
            bool east = room[0][1] || room[1][0];
            bool west = room[0][0] || room[1][1];
            bool south = room[2][1] || room[3][0];
            bool north = room[2][0] || room[3][1];
            if (!east && !west && !south && !north)
            {
                return false;
            }
            int32_t toward_x = arms_b[down_b ? 0 : 1] == _EAST ? 1 : -1; // B's arm across
            int32_t toward_y = arms_b[down_b] == _SOUTH ? 1 : -1;
            int32_t xs[2] = {0, 0};
            int32_t ys[2] = {0, 0};
            uint32_t x_count = _kiss_sides(east, west, held_x, xs);
            uint32_t y_count = _kiss_sides(south, north, held_y, ys);
            *least = _REFUSED;
            for (uint32_t x = 0; x < x_count; x++)
            {
                for (uint32_t y = 0; y < y_count; y++)
                {
                    *least = minimum(*least, xs[x] == toward_x && ys[y] == toward_y ? 2u : 0u);
                }
            }
            return true;
        }

        static bool _key_before(const _routed_t &a, const _routed_t &b) // the frame's route: the lesser by its ends' places, then its id
        {
            float64_t ka[4] = {a.input.from.x, a.input.from.y, a.input.to.x, a.input.to.y};
            float64_t kb[4] = {b.input.from.x, b.input.from.y, b.input.to.x, b.input.to.y};
            for (uint32_t at = 0; at < 4; at++)
            {
                if (ka[at] != kb[at])
                {
                    return ka[at] < kb[at];
                }
            }
            return a.input.id < b.input.id;
        }

        // What a move costs across: the change its corners - `count` of the pass's `moves` from
        // `first`, of the route `mover` - make in the least of every pair whose walk reaches them, a stretch or a kiss of the
        // mover's segment across on a corner's line with another net's segment there, walked with the corners read as walls and
        // without them. A stretch that comes down this line (`position`) is a pair of the line's own, which its price reads
        // with the move's corners already.
        static uint32_t _parting_across(_pass_t *pass, const _walk_shape_t &mover, uint32_t first, uint32_t count, float64_t position)
        {
            uint32_t change = 0;
            list_clear(&pass->covered);
            list_clear(&pass->covered_connectors);
            // `parting` and `parting_connectors` are read by one index: their room first, each filled to `count` below
            if (!list_reserve(&pass->parting, count) || !list_reserve(&pass->parting_connectors, count))
            {
                return change;
            }
            for (uint32_t c = first; c < first + count && !_pass_refused(pass); c++)
            {
                const _forced_t corner = pass->moves.data[c];
                uint32_t s = pass->move_segments.data[c];
                route_point_t s0 = mover.points[s];
                route_point_t s1 = mover.points[s + 1];
                float64_t low = minimum(s0.x, s1.x);
                float64_t high = maximum(s0.x, s1.x);
                const _line_t *line = _index_line(pass->crosses, corner.y);
                for (uint32_t m = 0; line && m < line->members.length; m++)
                {
                    const _member_t &other = line->members.data[m];
                    if (other.net == mover.routed->net || !_touch(other.low, other.high, low, high))
                    {
                        continue;
                    }
                    _walk_shape_make(pass, other.connector);
                    _walk_shape_t shape = _walk_shape(pass, other.connector);
                    uint32_t t = _walk_segment(shape, false, corner.y, other.low, other.high);
                    if (t == _NONE)
                    {
                        continue;
                    }
                    bool walked = false;
                    for (uint32_t at = 0; at < pass->covered.length && !walked; at++)
                    {
                        walked = pass->covered_connectors.data[at] == other.connector && pass->covered.data[at].segment_a == s && pass->covered.data[at].segment_b == t;
                    }
                    if (walked)
                    {
                        continue;
                    }
                    float64_t overlap = minimum(other.high, high) - maximum(other.low, low);
                    uint32_t with = _REFUSED;
                    uint32_t without = _REFUSED;
                    list_clear(&pass->parting);
                    list_clear(&pass->parting_connectors);
                    for (uint32_t at = first; at < first + count; at++)
                    {
                        list_push_reserved(&pass->parting) = pass->moves.data[at];
                        list_push_reserved(&pass->parting_connectors) = mover.routed->input.id;
                    }
                    if (overlap > 0.0)
                    {
                        _stretch_t stretch = {};
                        _stretch(pass, mover, s, shape, t, &stretch);
                        // `covered` and `covered_connectors` are read by one index: their room first
                        if (_pass_refused(pass) || !list_reserve_more(&pass->covered, stretch.count) ||
                            !list_reserve_more(&pass->covered_connectors, stretch.count))
                        {
                            return change;
                        }
                        bool own = false;
                        for (uint32_t at = 0; at < stretch.count; at++)
                        {
                            const _piece_t &piece = pass->frame.data[at];
                            own = own || (piece.down && mover.points[piece.segment_a].x == position && shape.points[piece.segment_b].x == position);
                            list_push_reserved(&pass->covered) = piece;
                            list_push_reserved(&pass->covered_connectors) = other.connector;
                        }
                        if (!own && !stretch.residue)
                        {
                            with = _stretch_least(pass, stretch, nullptr);
                            list_clear(&pass->parting);
                            list_clear(&pass->parting_connectors);
                            _stretch(pass, mover, s, shape, t, &stretch);
                            without = stretch.residue ? _REFUSED : _stretch_least(pass, stretch, nullptr);
                        }
                    }
                    else
                    {
                        // end to end at a corner of each: a kiss
                        route_point_t at = other.high <= low ? route_point_t{low, corner.y} : route_point_t{high, corner.y};
                        uint32_t corner_mover = mover.points[s].x == at.x ? s : s + 1;
                        uint32_t corner_other = shape.points[t].x == at.x && shape.points[t].y == at.y ? t : t + 1;
                        uint32_t kiss_with = 0;
                        uint32_t kiss_without = 0;
                        bool kiss = _kiss_least(pass, mover, corner_mover, shape, corner_other, 0, 0, &kiss_with);
                        list_clear(&pass->parting);
                        list_clear(&pass->parting_connectors);
                        kiss = kiss && _kiss_least(pass, mover, corner_mover, shape, corner_other, 0, 0, &kiss_without);
                        with = kiss ? kiss_with : _REFUSED;
                        without = kiss ? kiss_without : _REFUSED;
                    }
                    list_clear(&pass->parting);
                    list_clear(&pass->parting_connectors);
                    if (with < _REFUSED && without < _REFUSED && with > without)
                    {
                        change += with - without;
                    }
                }
            }
            return change;
        }

        // **What each order of two members of a channel costs**: the walk's least with this piece held to
        // the order - in the first pass, the stretch's other segments down held to its least assignment and its segments
        // across free, the second pass adapting them, read with the corners of the moves an assignment makes
        // (_parting_choose); in the second pass, the walk of its shapes, whose stretches end where the first parted the two -
        // or a kiss's; a point that stands on the line, its `away`: one crossing toward it. `first` below `second` is `low`.
        static _price_t _pair_price(_pass_t *pass, const _member_t &first, bool first_stands, const _member_t &second, bool second_stands, float64_t position)
        {
            _price_t price = {};
            if (first_stands && second_stands)
            {
                return price;
            }
            const _member_t &stand = first_stands ? first : second;
            bool stand_point = (first_stands || second_stands) && stand.low == stand.high && (stand.index & 3u) != 0u;
            if (stand_point)
            {
                // a lead's end or a joint standing on the line: the member's side toward where its lead or route goes on
                // crosses it once
                uint32_t member_below = stand.away < 0 ? 1u : 0u;
                uint32_t member_above = stand.away > 0 ? 1u : 0u;
                price.low = first_stands ? member_above : member_below;
                price.high = first_stands ? member_below : member_above;
                price.prefer_low = _member_before(first, second);
                price.priced = true;
                return price;
            }
            _walk_shape_make(pass, first.connector);
            _walk_shape_make(pass, second.connector);
            _walk_shape_t shape_first = _walk_shape(pass, first.connector);
            _walk_shape_t shape_second = _walk_shape(pass, second.connector);
            uint32_t segment_first = _walk_segment(shape_first, pass->vertical, position, first.low, first.high);
            uint32_t segment_second = _walk_segment(shape_second, pass->vertical, position, second.low, second.high);
            if (segment_first == _NONE || segment_second == _NONE)
            {
                return price;
            }
            // the frame's route A: the lesser key; `swapped` where that is the second
            bool swapped = _key_before(*shape_second.routed, *shape_first.routed);
            const _walk_shape_t &a = swapped ? shape_second : shape_first;
            const _walk_shape_t &b = swapped ? shape_first : shape_second;
            uint32_t i = swapped ? segment_second : segment_first;
            uint32_t j = swapped ? segment_first : segment_second;
            float64_t overlap = minimum(first.high, second.high) - maximum(first.low, second.low);
            uint32_t a_low = _REFUSED;
            uint32_t a_high = _REFUSED;
            bool prefer_a_low = true;
            uint32_t kiss_corner_a = _NONE;
            uint32_t kiss_corner_b = _NONE;
            if (overlap == 0.0)
            {
                // end to end at one point: a kiss where both turn there
                route_point_t at = pass->vertical ? route_point_t{position, first.high <= second.low ? first.high : second.high}
                                                  : route_point_t{first.high <= second.low ? first.high : second.high, position};
                kiss_corner_a = a.points[i].x == at.x && a.points[i].y == at.y ? i : i + 1;
                kiss_corner_b = b.points[j].x == at.x && b.points[j].y == at.y ? j : j + 1;
            }
            uint32_t kiss_low = 0;
            uint32_t kiss_high = 0;
            if (overlap == 0.0 && _kiss_least(pass, a, kiss_corner_a, b, kiss_corner_b, pass->vertical ? -1 : 0, pass->vertical ? 0 : -1, &kiss_low) &&
                _kiss_least(pass, a, kiss_corner_a, b, kiss_corner_b, pass->vertical ? 1 : 0, pass->vertical ? 0 : 1, &kiss_high))
            {
                // A low is A west on a line down, north on a line across; held there it may be refused
                a_low = kiss_low;
                a_high = kiss_high;
                // where it costs nothing either way, the side away from B's arm on this line, which leaves the other line free
                route_point_t p = a.points[kiss_corner_a];
                uint32_t arm_b = _direction_of(p, b.points[pass->vertical ? (b.points[kiss_corner_b - 1].y == p.y ? kiss_corner_b - 1 : kiss_corner_b + 1)
                                                                          : (b.points[kiss_corner_b - 1].x == p.x ? kiss_corner_b - 1 : kiss_corner_b + 1)]);
                prefer_a_low = pass->vertical ? arm_b == _EAST : arm_b == _SOUTH;
            }
            else
            {
                _stretch_t stretch = {};
                _stretch(pass, a, i, b, j, &stretch);
                // a refused room - the frame's, the held orders', the assignment's - leaves the pair
                // unpriced, and the call's latch ends it
                if (stretch.residue || _pass_refused(pass) || !list_resize(&pass->held, stretch.count))
                {
                    return price;
                }
                for (uint32_t at = 0; at < stretch.count; at++)
                {
                    pass->held.data[at] = 0;
                }
                if (!_stretch_assignment(pass, stretch))
                {
                    return price;
                }
                if (pass->vertical)
                {
                    // the first pass: the stretch's other segments down held to its least assignment, its segments across free
                    for (uint32_t at = 0; at < stretch.count; at++)
                    {
                        pass->held.data[at] = at != stretch.start && pass->frame.data[at].down ? pass->assignment.data[at] : 0;
                    }
                }
                int32_t own = pass->assignment.data[stretch.start];
                pass->held.data[stretch.start] = 1;
                uint32_t left = _stretch_least(pass, stretch, pass->held.data);
                pass->held.data[stretch.start] = -1;
                uint32_t right = _stretch_least(pass, stretch, pass->held.data);
                a_low = stretch.left_is_low ? left : right;
                a_high = stretch.left_is_low ? right : left;
                prefer_a_low = (own > 0) == stretch.left_is_low;
            }
            price.low = swapped ? a_high : a_low;
            price.high = swapped ? a_low : a_high;
            price.prefer_low = swapped ? !prefer_a_low : prefer_a_low;
            price.priced = true;
            return price;
        }

        static uint32_t _uf_find(list_t<uint32_t> *parent, uint32_t item)
        {
            while (parent->data[item] != item)
            {
                parent->data[item] = parent->data[parent->data[item]];
                item = parent->data[item];
            }
            return item;
        }

        static void _uf_union(list_t<uint32_t> *parent, uint32_t a, uint32_t b)
        {
            a = _uf_find(parent, a);
            b = _uf_find(parent, b);
            if (a != b)
            {
                parent->data[a < b ? b : a] = a < b ? a : b;
            }
        }

        // Where a path's segment down has a segment across of its path at its end at `y`: the
        // across's index, or _NONE where the path ends there and the lead goes on, pinned.
        static uint32_t _across_at_end(const list_t<route_point_t> &path, uint32_t down, float64_t y)
        {
            uint32_t point = path.data[down].y == y ? down : down + 1;
            if (point == down)
            {
                return down > 0 ? down - 1 : _NONE;
            }
            return down + 2 < path.length ? down + 1 : _NONE;
        }

        // Whether a middle's end segment would make a jog of the second pass where it moved: a segment
        // across beginning at its end's far point, its lead across too or none - a free end.
        static bool _jog_maker(const _routed_t &routed, const list_t<route_point_t> &middle, bool tail)
        {
            if (middle.length < 2 || (tail ? routed.tail_jog : routed.head_jog))
            {
                return false;
            }
            route_point_t a = tail ? middle.data[middle.length - 2] : middle.data[0];
            route_point_t b = tail ? middle.data[middle.length - 1] : middle.data[1];
            side_t side = tail ? routed.input.to.side : routed.input.from.side;
            return a.y == b.y && a.x != b.x && (side == side_t::automatic || side == side_t::left || side == side_t::right);
        }

        // The segment across at a line of segments down's member's end: the member's own where it is a
        // far point, else the one its path has there - or _NONE.
        static uint32_t _member_across(list_t<_routed_t> *routes, const _member_t &member, float64_t end)
        {
            if (member.point)
            {
                return member.index;
            }
            const _routed_t *routed = _routed_at(routes, member.connector);
            return _across_at_end(routed->middle, member.index, end);
        }

        // A middle's end segment that would make a jog of the second pass where it moved: the jog would
        // grow along its far point's line toward where the segment goes, so the segments down of other
        // nets on that line, and their far points, are its walls - a quarter of the way to the nearest
        // end either side, its own far point held where one covers it. An end at the far point's own
        // height is no wall, as for `_apart_walls`: another net's corner on this very line, a member of
        // the channel being solved, or its own end at this one's, the stands' to say.
        static void _jog_walls(const _pass_t *pass, const _member_t &member, float64_t *low, float64_t *high)
        {
            const _routed_t *routed = _routed_at(pass->routes, member.connector);
            const list_t<route_point_t> &middle = routed->middle;
            for (uint32_t tail = 0; tail < 2; tail++)
            {
                if (middle.length < 2 || member.index != (tail ? middle.length - 2 : 0) || !_jog_maker(*routed, middle, tail))
                {
                    continue;
                }
                route_point_t far = tail ? middle.data[middle.length - 1] : middle.data[0];
                const _line_t *line = _index_line(pass->apart, far.x);
                for (uint32_t at = 0; line && at < line->members.length; at++)
                {
                    const _member_t &other = line->members.data[at];
                    if (other.net == member.net)
                    {
                        continue;
                    }
                    if (other.low < far.y && far.y < other.high)
                    {
                        *low = maximum(*low, 0.0);
                        *high = minimum(*high, 0.0);
                    }
                    else if (other.high <= far.y)
                    {
                        if (other.high != far.y)
                        {
                            *low = maximum(*low, _quarter_way(other.high - far.y));
                        }
                    }
                    else
                    {
                        if (other.low != far.y)
                        {
                            *high = minimum(*high, _quarter_way(other.low - far.y));
                        }
                    }
                }
            }
        }

        // The ends the first pass's lines keep apart from a segment across of the second pass: at
        // each end of it where a segment down of its path meets it, the nearest end of another net's
        // segment down on that line beyond - the second pass may move both, so each stops a quarter
        // of the way; and where that end is its route's own - where a lead leaves or a joint stands,
        // which nothing moves - the segment across stops a quarter of the way to it all the same. An
        // end at the segment's own line is no wall: it is the corner of that net's segment across on
        // this very line, touching this one there, which the channel's order and spacing keep apart -
        // and which the solve may move away, so a wall read from where it stood would hold this one
        // against nothing - or it is that net's own end, standing on the line, the stands' to say. A
        // segment across is kept off another net's segment down on one line only where the two would
        // otherwise come to run on one another.
        static void _apart_walls(const _pass_t *pass, const _member_t &member, float64_t *low, float64_t *high)
        {
            const _routed_t *routed = _routed_at(pass->routes, member.connector);
            const list_t<route_point_t> &path = routed->middle;
            float64_t y = path.data[member.index].y;
            for (uint32_t side = 0; side < 2; side++)
            {
                if (side == 0 && member.index == 0)
                {
                    continue;
                }
                uint32_t down = side ? member.index + 1 : member.index - 1;
                if (down + 1 >= path.length)
                {
                    continue;
                }
                route_point_t a = path.data[down];
                route_point_t b = path.data[down + 1];
                if (a.x != b.x)
                {
                    continue;
                }
                const _line_t *line = _index_line(pass->apart, a.x);
                if (!line)
                {
                    continue;
                }
                const _member_t *self = nullptr;
                for (uint32_t at = 0; at < line->members.length && !self; at++)
                {
                    if (line->members.data[at].connector == member.connector && line->members.data[at].index == down && !line->members.data[at].point)
                    {
                        self = &line->members.data[at];
                    }
                }
                if (!self)
                {
                    continue;
                }
                if (y == self->high)
                {
                    // the down's high end: the first of another net beginning past it, with a segment across at its low end
                    for (uint32_t at = 0; at < line->members.length; at++)
                    {
                        const _member_t &other = line->members.data[at];
                        if (other.net == self->net || other.low < self->high)
                        {
                            continue;
                        }
                        if (other.low != y)
                        {
                            *high = minimum(*high, _quarter_way(other.low - y));
                        }
                        break;
                    }
                }
                if (y == self->low)
                {
                    // the down's low end: each of another net ending before it whose first such is this one
                    for (uint32_t at = 0; at < line->members.length; at++)
                    {
                        const _member_t &u = line->members.data[at];
                        if (u.net == self->net || u.high > self->low)
                        {
                            continue;
                        }
                        const _member_t *first = nullptr;
                        for (uint32_t next = 0; next < line->members.length && !first; next++)
                        {
                            const _member_t &candidate = line->members.data[next];
                            if (candidate.net != u.net && candidate.low >= u.high)
                            {
                                first = &candidate;
                            }
                        }
                        if (first != self)
                        {
                            continue;
                        }
                        if (u.high != y)
                        {
                            *low = maximum(*low, _quarter_way(u.high - y));
                        }
                    }
                }
            }
        }

        static bool _by_room(const void *context, uint32_t a, uint32_t b)
        {
            const _pass_t *pass = (const _pass_t *)context;
            if (pass->highs.data[a] != pass->highs.data[b])
            {
                return pass->highs.data[a] < pass->highs.data[b];
            }
            return pass->lows.data[a] < pass->lows.data[b];
        }

        // Whether the order the edges say fits the walls: each variable as low as its walls and the
        // ones the edges put below it let it, a hair above those, never past its high wall.
        static bool _order_fits(_pass_t *pass, uint32_t count, float64_t hair)
        {
            // the variables in an order the edges keep: by how many stand below each, Kahn's. Its rooms refused,
            // no fit: the caller asks the call's latch.
            if (!list_resize(&pass->rank, count) || !list_resize(&pass->earliest, count))
            {
                return false;
            }
            for (uint32_t v = 0; v < count; v++)
            {
                pass->rank.data[v] = 0;
                pass->earliest.data[v] = pass->lows.data[v];
            }
            for (uint32_t e = 0; e < pass->edges.length; e++)
            {
                pass->rank.data[pass->edges.data[e].second]++;
            }
            list_clear(&pass->members_of);
            for (uint32_t v = 0; v < count; v++)
            {
                if (!pass->rank.data[v])
                {
                    list_push(&pass->members_of, v);
                }
            }
            for (uint32_t taken = 0; taken < pass->members_of.length; taken++)
            {
                uint32_t v = pass->members_of.data[taken];
                if (pass->earliest.data[v] > pass->highs.data[v])
                {
                    return false;
                }
                for (uint32_t e = 0; e < pass->edges.length; e++)
                {
                    if (pass->edges.data[e].first != v)
                    {
                        continue;
                    }
                    uint32_t up = pass->edges.data[e].second;
                    pass->earliest.data[up] = maximum(pass->earliest.data[up], pass->earliest.data[v] + hair);
                    if (--pass->rank.data[up] == 0)
                    {
                        list_push(&pass->members_of, up);
                    }
                }
            }
            return pass->members_of.length == count;
        }

        // **A coming back**: a route whose segment ends at its own end on the line - a free end, a lead
        // lying along the line, a lead's far point - comes back to the line there when the segment leaves it, so a member of
        // another net that goes on past that end and lies between the two, the end and the segment, is crossed by its jog:
        // one crossing, a price on the three of them together, which the order pays as it places the member - between, where
        // exactly one of the two is below it. The comings back of `variable` placed above the members of `below` (bits over
        // `members`).
        static uint32_t _between(const uint32_t *members, uint32_t member_count, uint32_t variable, uint32_t below, const uint32_t *triples, uint32_t triple_count)
        {
            uint32_t crossings = 0;
            for (uint32_t at = 0; at < triple_count; at++)
            {
                if (triples[3 * at] != variable)
                {
                    continue;
                }
                bool segment_below = false;
                bool end_below = false;
                for (uint32_t bit = 0; bit < member_count; bit++)
                {
                    segment_below = segment_below || ((below & (1u << bit)) && members[bit] == triples[3 * at + 1]);
                    end_below = end_below || ((below & (1u << bit)) && members[bit] == triples[3 * at + 2]);
                }
                crossings += segment_below != end_below ? 1u : 0u;
            }
            return crossings;
        }

        // The same of a variable placed lowest of what is not yet `done`: exactly one of the two already placed.
        static uint32_t _between_placed(const uint8_t *done, uint32_t variable, const uint32_t *triples, uint32_t triple_count)
        {
            uint32_t crossings = 0;
            for (uint32_t at = 0; at < triple_count; at++)
            {
                crossings += triples[3 * at] == variable && done[triples[3 * at + 1]] != done[triples[3 * at + 2]] ? 1u : 0u;
            }
            return crossings;
        }

        // What an order of a part (`pass->order` from `first`) gives away: each wanted order it reverses, each coming back it
        // lies between.
        static _given_t _order_cost(const _pass_t *pass, uint32_t count, uint32_t first, const uint32_t *triples, uint32_t triple_count)
        {
            const _given_t *reverse = pass->reverse.data;
            _given_t cost = {};
            uint32_t length = pass->order.length - first;
            const uint32_t *order = pass->order.data + first;
            for (uint32_t below = 0; below < length; below++)
            {
                for (uint32_t above = below + 1; above < length; above++)
                {
                    cost = _given_add(cost, reverse[order[above] * count + order[below]]);
                }
            }
            for (uint32_t at = 0; at < triple_count && !_given_is_refused(cost); at++)
            {
                uint32_t place_member = _NONE;
                uint32_t place_segment = _NONE;
                uint32_t place_end = _NONE;
                for (uint32_t index = 0; index < length; index++)
                {
                    place_member = order[index] == triples[3 * at] ? index : place_member;
                    place_segment = order[index] == triples[3 * at + 1] ? index : place_segment;
                    place_end = order[index] == triples[3 * at + 2] ? index : place_end;
                }
                if (place_member != _NONE && place_segment != _NONE && place_end != _NONE)
                {
                    bool between = (place_segment < place_member) != (place_end < place_member);
                    cost.crossings += between ? 1 : 0;
                }
            }
            return cost;
        }

        // **A channel's order**: its variables from the lowest, minimising what the wanted orders it
        // reverses give away - a weighted linear ordering - against the orders the windows force, which are hard. Each
        // separation's price says the cheaper order and what reversing it gives away (`_given_t`): its crossings, then the
        // chosen room - a member whose own walls keep it to one side of the line wanted on that side of the other - and a
        // reversal, so a pair of worth 0 gives way first; where crossings and room tie, the stretch's own order is the
        // wanted one. The parts whose wanted orders reach one another (Tarjan) are ordered each
        // on its own, in the order the parts' wanted orders keep, ties by their least member: a part of at most
        // ROUTER_EXACT_ORDER members exactly, by subsets; a larger one by the rule of Eades, Lin and Smyth and then adjacent
        // swaps while one lowers the total. Ties go to the members' order, the least lowest. False where the hard orders
        // close a cycle, which no order keeps.
        // Every product of a channel's count in the router is uint32: `count * count` here, `9 * separation_count` in
        // _parting_choose, `2 * count`, `3 * count`. _solve_line holds the count to the maximum before any of them, and a
        // channel's pairs are fewer than its count squared, so the largest of them is under nine times the maximum's
        // square.
        static_assert(9ull * ROUTER_MAXIMUM_CHANNEL_ELEMENTS * ROUTER_MAXIMUM_CHANNEL_ELEMENTS <= UINT32_MAX, "a product of a channel's count would wrap its uint32");
        static bool _channel_order(_pass_t *pass, uint32_t count, const uint32_t *pairs, const _price_t *prices, uint32_t pair_count, const uint32_t *given_triples,
                                   uint32_t triple_count, float64_t hair)
        {
            // **what stands at the line is one place**: every variable whose window is the line alone - what stands on it, a
            // jog the first pass made, a member walled on both sides - is one element of the order, which a moving member is
            // below or above whole; the rest an element each, in the variables' order
            const uint32_t variables = count;
            // **Every room asked**: refused, no order - the caller asks the call's latch before it
            // takes one by room.
            if (!list_resize(&pass->element_of, variables))
            {
                return false;
            }
            uint32_t line_element = _NONE;
            uint32_t elements = 0;
            for (uint32_t v = 0; v < variables; v++)
            {
                if (pass->lows.data[v] >= 0.0 && pass->highs.data[v] <= 0.0)
                {
                    line_element = line_element == _NONE ? elements++ : line_element;
                    pass->element_of.data[v] = line_element;
                    continue;
                }
                pass->element_of.data[v] = elements++;
            }
            count = elements;
            const uint32_t *element_of = pass->element_of.data;
            // each element's chosen room: +1 where its member may not go above the line, so it is wanted below, -1 where not
            // below, 0 where neither or both - and what stands at the line, which moves nowhere
            if (!list_resize(&pass->element_side, count))
            {
                return false;
            }
            for (uint32_t element = 0; element < count; element++)
            {
                pass->element_side.data[element] = 0;
            }
            for (uint32_t v = 0; v < variables; v++)
            {
                uint8_t blocks = pass->corner_blocks.data[v];
                if (element_of[v] != line_element)
                {
                    pass->element_side.data[element_of[v]] = blocks == _BLOCKS_HIGH ? 1 : (blocks == _BLOCKS_LOW ? -1 : 0);
                }
            }
            // each pair of elements: what each order costs, summed over the separations between them, a wall's refusal, and
            // the first separation's own order where the sums tie
            static constexpr uint8_t _SEEN = 1, _REFUSE = 2, _PREFER = 4;
            if (!list_resize(&pass->below_cost, count * count) || !list_resize(&pass->below_state, count * count))
            {
                return false;
            }
            for (uint32_t at = 0; at < count * count; at++)
            {
                pass->below_cost.data[at] = 0;
                pass->below_state.data[at] = 0;
            }
            for (uint32_t at = 0; at < pair_count; at++)
            {
                uint32_t u = pairs[2 * at];
                uint32_t v = pairs[2 * at + 1];
                uint32_t eu = element_of[u];
                uint32_t ev = element_of[v];
                if (eu == ev)
                {
                    continue;
                }
                bool u_below = pass->lows.data[u] + hair <= pass->highs.data[v];
                bool v_below = pass->lows.data[v] + hair <= pass->highs.data[u];
                const _price_t &price = prices[at];
                u_below = u_below && !(price.priced && price.low >= _REFUSED && price.high < _REFUSED);
                v_below = v_below && !(price.priced && price.high >= _REFUSED && price.low < _REFUSED);
                if (!u_below && !v_below)
                {
                    continue; // the residue: neither order, no edge
                }
                uint8_t &state_uv = pass->below_state.data[eu * count + ev];
                uint8_t &state_vu = pass->below_state.data[ev * count + eu];
                state_uv = (uint8_t)(state_uv | (u_below ? 0 : _REFUSE));
                state_vu = (uint8_t)(state_vu | (v_below ? 0 : _REFUSE));
                uint64_t low = price.priced && price.low < _REFUSED ? price.low : 0;
                uint64_t high = price.priced && price.high < _REFUSED ? price.high : 0;
                pass->below_cost.data[eu * count + ev] += low;
                pass->below_cost.data[ev * count + eu] += high;
                if (!(state_uv & _SEEN))
                {
                    bool prefer_low = price.priced ? price.prefer_low : u < v;
                    state_uv = (uint8_t)(state_uv | _SEEN | (prefer_low ? _PREFER : 0));
                    state_vu = (uint8_t)(state_vu | _SEEN | (prefer_low ? 0 : _PREFER));
                }
            }
            if (!list_resize(&pass->reverse, count * count))
            {
                return false;
            }
            _given_t *reverse = pass->reverse.data;
            for (uint32_t at = 0; at < count * count; at++)
            {
                reverse[at] = {};
            }
            for (uint32_t x = 0; x < count; x++)
            {
                for (uint32_t y = x + 1; y < count; y++)
                {
                    uint8_t state_xy = pass->below_state.data[x * count + y];
                    uint8_t state_yx = pass->below_state.data[y * count + x];
                    if (!(state_xy & _SEEN) || ((state_xy & _REFUSE) && (state_yx & _REFUSE)))
                    {
                        continue;
                    }
                    if (state_xy & _REFUSE)
                    {
                        reverse[y * count + x] = _given_refused(); // x below y refused: y above x refused
                        continue;
                    }
                    if (state_yx & _REFUSE)
                    {
                        reverse[x * count + y] = _given_refused();
                        continue;
                    }
                    // x below y where x may not go above the line or y not below it, against the chosen room otherwise
                    int32_t room = pass->element_side.data[x] - pass->element_side.data[y];
                    _given_t x_below = {(int64_t)pass->below_cost.data[x * count + y], room < 0 ? 1 : 0, 0};
                    _given_t y_below = {(int64_t)pass->below_cost.data[y * count + x], room > 0 ? 1 : 0, 0};
                    bool wanted_low = _given_less(x_below, y_below) || (!_given_less(y_below, x_below) && (state_xy & _PREFER));
                    const _given_t &wanted = wanted_low ? x_below : y_below;
                    const _given_t &other = wanted_low ? y_below : x_below;
                    reverse[(wanted_low ? x : y) * count + (wanted_low ? y : x)] = {other.crossings - wanted.crossings, other.corners - wanted.corners, 1};
                }
            }
            // the comings back, by elements: none where two of its three are one place
            list_clear(&pass->element_triples);
            for (uint32_t at = 0; at < triple_count; at++)
            {
                uint32_t member = element_of[given_triples[3 * at]];
                uint32_t segment = element_of[given_triples[3 * at + 1]];
                uint32_t end = element_of[given_triples[3 * at + 2]];
                if (member == segment || member == end || segment == end)
                {
                    continue;
                }
                list_push(&pass->element_triples, member);
                list_push(&pass->element_triples, segment);
                list_push(&pass->element_triples, end);
            }
            const uint32_t *triples = pass->element_triples.data;
            triple_count = pass->element_triples.length / 3;
            // a coming back ties its three into one part, whatever their wanted orders, so the part prices it
            if (_pass_refused(pass) || !list_resize(&pass->linked, count * count)) // the triples' pushes too: none dropped
            {
                return false;
            }
            uint8_t *linked = pass->linked.data;
            for (uint32_t at = 0; at < count * count; at++)
            {
                linked[at] = _given_none(reverse[at]) ? 0 : 1;
            }
            for (uint32_t at = 0; at < triple_count; at++)
            {
                uint32_t three[3] = {triples[3 * at], triples[3 * at + 1], triples[3 * at + 2]};
                for (uint32_t x = 0; x < 3; x++)
                {
                    for (uint32_t y = 0; y < 3; y++)
                    {
                        linked[three[x] * count + three[y]] = x != y ? 1 : linked[three[x] * count + three[y]];
                    }
                }
            }
            // the parts: Tarjan's, iteratively, over x -> y wherever x is wanted below y, or the two are tied
            // The walk is pushed in pairs and read as its last two, and the stack popped down to a variable: both have
            // their room first (each variable goes on each once), so neither is ever short of what it was given
            list_t<uint32_t> &walk = pass->members; // the depth-first walk: a variable, and the next it will look at
            list_clear(&walk);
            list_clear(&pass->stack);
            if (!list_resize(&pass->part_of, count) || !list_resize(&pass->low_link, count) || !list_resize(&pass->visit, count) || !list_resize(&pass->on_stack, count) ||
                !list_reserve(&walk, 2 * count) || !list_reserve(&pass->stack, count))
            {
                return false;
            }
            for (uint32_t v = 0; v < count; v++)
            {
                pass->visit.data[v] = _NONE;
                pass->on_stack.data[v] = 0;
            }
            uint32_t visits = 0;
            uint32_t parts = 0;
            for (uint32_t root = 0; root < count; root++)
            {
                if (pass->visit.data[root] != _NONE)
                {
                    continue;
                }
                list_clear(&walk);
                list_push_reserved(&walk) = root;
                list_push_reserved(&walk) = 0u;
                pass->visit.data[root] = pass->low_link.data[root] = visits++;
                list_push_reserved(&pass->stack) = root;
                pass->on_stack.data[root] = 1;
                while (walk.length)
                {
                    uint32_t v = walk.data[walk.length - 2];
                    uint32_t &next = walk.data[walk.length - 1];
                    if (next < count)
                    {
                        uint32_t w = next++;
                        if (!linked[v * count + w])
                        {
                            continue;
                        }
                        if (pass->visit.data[w] == _NONE)
                        {
                            pass->visit.data[w] = pass->low_link.data[w] = visits++;
                            list_push_reserved(&pass->stack) = w;
                            pass->on_stack.data[w] = 1;
                            list_push_reserved(&walk) = w;
                            list_push_reserved(&walk) = 0u;
                        }
                        else if (pass->on_stack.data[w])
                        {
                            pass->low_link.data[v] = minimum(pass->low_link.data[v], pass->visit.data[w]);
                        }
                        continue;
                    }
                    if (pass->low_link.data[v] == pass->visit.data[v])
                    {
                        uint32_t w = _NONE;
                        do
                        {
                            w = pass->stack.data[--pass->stack.length];
                            pass->on_stack.data[w] = 0;
                            pass->part_of.data[w] = parts;
                        } while (w != v);
                        parts++;
                    }
                    walk.length -= 2;
                    if (walk.length)
                    {
                        uint32_t parent = walk.data[walk.length - 2];
                        pass->low_link.data[parent] = minimum(pass->low_link.data[parent], pass->low_link.data[v]);
                    }
                }
            }
            // the parts in an order their wanted orders keep, the one with the least member first where they leave a choice
            if (!list_resize(&pass->placed, parts) || !list_resize(&pass->rank, parts))
            {
                return false;
            }
            for (uint32_t part = 0; part < parts; part++)
            {
                pass->placed.data[part] = 0;
                pass->rank.data[part] = 0;
            }
            for (uint32_t x = 0; x < count; x++)
            {
                for (uint32_t y = 0; y < count; y++)
                {
                    if (!_given_none(reverse[x * count + y]) && pass->part_of.data[x] != pass->part_of.data[y])
                    {
                        pass->rank.data[pass->part_of.data[y]]++;
                    }
                }
            }
            list_clear(&pass->order);
            for (uint32_t taken = 0; taken < parts; taken++)
            {
                uint32_t part = _NONE;
                for (uint32_t v = 0; v < count && part == _NONE; v++)
                {
                    uint32_t candidate = pass->part_of.data[v];
                    part = !pass->placed.data[candidate] && !pass->rank.data[candidate] ? candidate : _NONE;
                }
                if (part == _NONE)
                {
                    return false;
                }
                pass->placed.data[part] = 1;
                list_clear(&pass->members);
                for (uint32_t v = 0; v < count; v++)
                {
                    if (pass->part_of.data[v] != part)
                    {
                        continue;
                    }
                    list_push(&pass->members, v);
                    for (uint32_t y = 0; y < count; y++)
                    {
                        if (!_given_none(reverse[v * count + y]) && pass->part_of.data[y] != part)
                        {
                            pass->rank.data[pass->part_of.data[y]]--;
                        }
                    }
                }
                uint32_t k = pass->members.length;
                const uint32_t *m = pass->members.data;
                if (k == 1)
                {
                    list_push(&pass->order, m[0]);
                    continue;
                }
                if (pass->statistics)
                {
                    pass->statistics->largest_order = maximum(pass->statistics->largest_order, k);
                }
                if (k <= ROUTER_EXACT_ORDER)
                {
                    // exactly: the least each set of members gives away placed lowest, the top of each the member placed last
                    uint32_t sets = 1u << k;
                    if (!list_resize(&pass->best, sets) || !list_resize(&pass->best_top, sets))
                    {
                        return false;
                    }
                    pass->best.data[0] = {};
                    for (uint32_t set = 1; set < sets; set++)
                    {
                        _given_t best = _given_refused();
                        uint8_t top = 0;
                        for (uint32_t t = 0; t < k; t++)
                        {
                            if (!(set & (1u << t)))
                            {
                                continue;
                            }
                            uint32_t below = set & ~(1u << t);
                            _given_t cost = pass->best.data[below];
                            for (uint32_t u = 0; u < k && !_given_is_refused(cost); u++)
                            {
                                if (below & (1u << u))
                                {
                                    cost = _given_add(cost, reverse[m[t] * count + m[u]]);
                                }
                            }
                            cost = _given_add(cost, {(int64_t)_between(m, k, m[t], below, triples, triple_count), 0, 0});
                            if (!_given_is_refused(cost) && !_given_less(best, cost))
                            {
                                best = cost; // a tie to the later member: the lesser ones lower
                                top = (uint8_t)t;
                            }
                        }
                        pass->best.data[set] = best;
                        pass->best_top.data[set] = top;
                    }
                    if (_given_is_refused(pass->best.data[sets - 1]))
                    {
                        return false;
                    }
                    uint32_t first = pass->order.length;
                    if (!list_resize(&pass->order, first + k))
                    {
                        return false;
                    }
                    for (uint32_t set = sets - 1, at = k; set; at--)
                    {
                        uint32_t t = pass->best_top.data[set];
                        pass->order.data[first + at - 1] = m[t];
                        set &= ~(1u << t);
                    }
                    if (pass->statistics)
                    {
                        pass->statistics->orders_exact++;
                    }
                    continue;
                }
                // larger: of the members whose required-below are placed, the one with the most out-worth less in-worth,
                // lowest; then adjacent swaps while one lowers the total
                if (!list_resize(&pass->placed, parts + count))
                {
                    return false;
                }
                uint8_t *done = pass->placed.data + parts;
                for (uint32_t at = 0; at < k; at++)
                {
                    done[m[at]] = 0;
                }
                uint32_t first = pass->order.length;
                for (uint32_t step = 0; step < k; step++)
                {
                    uint32_t chosen = _NONE;
                    _given_t chosen_score = {};
                    for (uint32_t at = 0; at < k; at++)
                    {
                        uint32_t v = m[at];
                        if (done[v])
                        {
                            continue;
                        }
                        bool free_below = true;
                        _given_t score = {-(int64_t)_between_placed(done, v, triples, triple_count), 0, 0};
                        for (uint32_t other = 0; other < k && free_below; other++)
                        {
                            uint32_t u = m[other];
                            if (u == v || done[u])
                            {
                                continue;
                            }
                            const _given_t &out = reverse[v * count + u];
                            const _given_t &in = reverse[u * count + v];
                            free_below = !_given_is_refused(in);
                            if (free_below)
                            {
                                // an order u below v refused weighs past any sum, held short of the sums' own reach
                                score.crossings += (_given_is_refused(out) ? _NO_ORDER >> 4 : out.crossings) - in.crossings;
                                score.corners += out.corners - in.corners;
                                score.reversals += out.reversals - in.reversals;
                            }
                        }
                        if (free_below && (chosen == _NONE || _given_less(chosen_score, score)))
                        {
                            chosen = v;
                            chosen_score = score;
                        }
                    }
                    if (chosen == _NONE)
                    {
                        return false;
                    }
                    done[chosen] = 1;
                    list_push(&pass->order, chosen);
                }
                for (bool swapped = true; swapped;)
                {
                    swapped = false;
                    for (uint32_t at = first; at + 1 < pass->order.length; at++)
                    {
                        _given_t before = _order_cost(pass, count, first, triples, triple_count);
                        uint32_t x = pass->order.data[at];
                        uint32_t y = pass->order.data[at + 1];
                        pass->order.data[at] = y;
                        pass->order.data[at + 1] = x;
                        if (_given_less(_order_cost(pass, count, first, triples, triple_count), before))
                        {
                            swapped = true;
                            continue;
                        }
                        pass->order.data[at] = x;
                        pass->order.data[at + 1] = y;
                    }
                }
                if (pass->statistics)
                {
                    pass->statistics->orders_heuristic++;
                }
            }
            if (pass->order.length != count || !list_resize(&pass->element_order, count))
            {
                return false;
            }
            // the elements' order as the variables': the line's, where it stands, each in the variables' order
            memcpy(pass->element_order.data, pass->order.data, sizeof(uint32_t) * count);
            list_clear(&pass->order);
            for (uint32_t at = 0; at < count; at++)
            {
                for (uint32_t v = 0; v < variables; v++)
                {
                    if (element_of[v] == pass->element_order.data[at])
                    {
                        list_push(&pass->order, v);
                    }
                }
            }
            return true;
        }

        // The separations of a channel as edges, oriented by an order of its variables (`pass->order`): each the one placed
        // lower below, the residue - neither order fitting the windows - left out. **Its room refused**,
        // false with no edges: the caller asks the call's latch.
        static bool _order_edges(_pass_t *pass, uint32_t count, const uint32_t *pairs, uint32_t pair_count, float64_t hair)
        {
            list_clear(&pass->edges);
            if (!list_resize(&pass->place, count))
            {
                return false;
            }
            for (uint32_t at = 0; at < pass->order.length; at++)
            {
                pass->place.data[pass->order.data[at]] = at;
            }
            for (uint32_t at = 0; at < pair_count; at++)
            {
                uint32_t u = pairs[2 * at];
                uint32_t v = pairs[2 * at + 1];
                if (!(pass->lows.data[u] + hair <= pass->highs.data[v]) && !(pass->lows.data[v] + hair <= pass->highs.data[u]))
                {
                    continue;
                }
                bool u_lower = pass->place.data[u] < pass->place.data[v];
                list_push(&pass->edges, _pair_t{u_lower ? u : v, u_lower ? v : u, 0});
            }
            return !_pass_refused(pass);
        }

        // **The chosen room**: in the first pass, the sides a segment down's move
        // would lengthen one of its path's segments across beside an obstacle's grown edge that meets it only at their
        // corner: the order's second key between the crossings and the stretches' own order,
        // never a hard order, so another member gives way where one can - who moves itself is chosen by its price
        // (_parting_choose). It reads the member's own path and the edges at its corners, which touch its route.
        static void _corner_walls(const _pass_t *pass, const _member_t &member, float64_t position, bool *blocks_low, bool *blocks_high)
        {
            const _routed_t *routed = _routed_at(pass->routes, member.connector);
            const list_t<route_point_t> &path = routed->path;
            for (uint32_t end = 0; end < 2; end++)
            {
                if (end ? member.index + 2 >= path.length : member.index == 0)
                {
                    continue;
                }
                uint32_t across = end ? member.index + 1 : member.index - 1;
                route_point_t c0 = path.data[across];
                route_point_t c1 = path.data[across + 1];
                if (c0.y != c1.y || c0.x == c1.x)
                {
                    continue;
                }
                float64_t far = c0.x == position ? c1.x : c0.x;
                int32_t lengthen = far > position ? -1 : 1;
                bool above = false;
                bool below = false;
                _corner_edges(pass->build, position, c0.y, lengthen, &above, &below);
                if (above || below)
                {
                    *(lengthen < 0 ? blocks_low : blocks_high) = true;
                }
            }
        }

        // The positions of a channel's variables by one VPSC solve against the edges and the windows, the spacing halved at
        // most _NUDGE_TRIES times where the room is short: met only where every wall stands where it was, to a hair.
        static bool _channel_solve(_pass_t *pass, uint32_t count, float64_t hair)
        {
            float64_t scale = 1.0;
            for (uint32_t attempt = 0; attempt < _NUDGE_TRIES; attempt++, scale *= 0.5)
            {
                list_clear(&pass->variables);
                list_clear(&pass->constraints);
                // a wall's variable is named by its place in the list as it is pushed: the rooms first,
                // so no constraint names a variable that never came
                if (!list_reserve(&pass->variables, 3 * count) || !list_reserve(&pass->constraints, pass->edges.length + 2 * count))
                {
                    return false;
                }
                for (uint32_t v = 0; v < count; v++)
                {
                    list_push(&pass->variables, _vpsc_variable_t{0.0, 1.0});
                }
                for (uint32_t e = 0; e < pass->edges.length; e++)
                {
                    list_push(&pass->constraints, _vpsc_constraint_t{pass->edges.data[e].first, pass->edges.data[e].second, pass->spacing * scale});
                }
                uint32_t walls_from = pass->variables.length;
                for (uint32_t v = 0; v < count; v++)
                {
                    uint32_t wall = pass->variables.length;
                    list_push(&pass->variables, _vpsc_variable_t{pass->lows.data[v], _WALL_WEIGHT});
                    list_push(&pass->constraints, _vpsc_constraint_t{wall, v, 0.0});
                    wall = pass->variables.length;
                    list_push(&pass->variables, _vpsc_variable_t{pass->highs.data[v], _WALL_WEIGHT});
                    list_push(&pass->constraints, _vpsc_constraint_t{v, wall, 0.0});
                }
                if (!list_resize(&pass->positions, pass->variables.length))
                {
                    return false;
                }
                bool valid = _vpsc_solve(pass->allocator, pass->variables.data, pass->variables.length, pass->constraints.data, pass->constraints.length, pass->positions.data);
                for (uint32_t index = walls_from; valid && index < pass->variables.length; index++)
                {
                    valid = fabs(pass->positions.data[index] - pass->variables.data[index].desired) <= hair;
                }
                if (_pass_refused(pass))
                {
                    return false; // the solve's own room: no places
                }
                if (valid)
                {
                    for (uint32_t v = 0; v < count; v++)
                    {
                        pass->positions.data[v] = clamp(pass->positions.data[v], pass->lows.data[v], pass->highs.data[v]);
                    }
                    return true;
                }
            }
            return false;
        }

        // **Who moves**. A move belongs to the member, not to a pair: a
        // first-pass member sent off its line lengthens its segments across at the corners its move leaves, past an obstacle's
        // grown edge ending there, which walls that segment across in the second pass. The line's **movers** - members with a
        // move whose corners meet an edge, their windows allowing it - are each assigned a sign, west, stay or east as their
        // windows allow, realised as windows: west [low, 0], stay [0, 0] - one place with what stands - and east [0, high],
        // which make the orders across the line hard. Under each assignment the pairs with a mover in them are priced again,
        // their walks reading the corners of the moves made (kept by separation and the two's signs), the channel is ordered,
        // and the assignment costs its realised orders' prices - a pair it leaves the residue of the second pass, which its
        // walk cannot part under the moves, at the walk's price alone - its comings back crossed, and each move's change
        // across (_parting_across), charged once. An assignment counts only as the solve realises it, each mover sent where it
        // says: one sent east that nothing pushes stays on the line, and is priced where it stays - the parting priced is the
        // parting realised. The cheapest assignment that fits is realised, ties to the wanted orders reversed, then the
        // movers' signs read in their geometric order, stay before west before east. 0 for no movers; 1 for an assignment
        // realised, its windows in the pass's and its prices in `priced`; 2 for none that fits, and 3 for more than
        // ROUTER_EXACT_MOVERS, each leaving the windows as they were.
        static uint32_t _parting_choose(_pass_t *pass, const _member_t *members, uint32_t count, uint32_t separation_count, float64_t position, float64_t hair)
        {
            list_clear(&pass->moves);
            list_clear(&pass->move_segments);
            list_clear(&pass->movers);
            // **A room refused** answers 2 - none fits - with the windows as they were; the caller asks
            // the call's latch
            if (!list_resize(&pass->mover_of, count))
            {
                return 2;
            }
            for (uint32_t v = 0; v < count && !_pass_refused(pass); v++)
            {
                pass->mover_of.data[v] = _NONE;
                uint32_t root = pass->roots.data[v];
                const _member_t &member = members[root];
                if (pass->line_of.data[root] == _NONE || member.fixed)
                {
                    continue;
                }
                _walk_shape_make(pass, member.connector);
                _walk_shape_t shape = _walk_shape(pass, member.connector);
                uint32_t segment = _walk_segment(shape, true, position, member.low, member.high);
                if (segment == _NONE)
                {
                    continue;
                }
                _mover_t mover = {v, {pass->lows.data[v] < 0.0, pass->highs.data[v] > 0.0}, {0, 0}, {0, 0}, {0, 0}};
                for (uint32_t way = 0; way < 2; way++)
                {
                    uint32_t first = pass->moves.length;
                    if (mover.allowed[way])
                    {
                        _lengthened(*shape.routed, segment, way ? 1 : -1, &pass->moves, &pass->move_segments);
                    }
                    // its corners that meet an edge: the rest wall nothing
                    uint32_t kept = first;
                    for (uint32_t c = first; c < pass->moves.length; c++)
                    {
                        bool edge_above = false;
                        bool edge_below = false;
                        _corner_edges(pass->build, pass->moves.data[c].corner, pass->moves.data[c].y, pass->moves.data[c].toward, &edge_above, &edge_below);
                        if (edge_above || edge_below)
                        {
                            pass->moves.data[kept] = pass->moves.data[c];
                            pass->move_segments.data[kept] = pass->move_segments.data[c];
                            kept++;
                        }
                    }
                    pass->moves.length = kept;
                    pass->move_segments.length = kept;
                    mover.first[way] = first;
                    mover.count[way] = kept - first;
                }
                if ((mover.count[0] || mover.count[1]) && list_push(&pass->movers, mover))
                {
                    pass->mover_of.data[v] = pass->movers.length - 1; // only a mover that came: never an index past them
                }
            }
            if (_pass_refused(pass))
            {
                return 2;
            }
            uint32_t k = pass->movers.length;
            if (!k)
            {
                return 0;
            }
            if (pass->statistics)
            {
                pass->statistics->mover_channels++;
                pass->statistics->largest_movers = maximum(pass->statistics->largest_movers, k);
            }
            if (k > ROUTER_EXACT_MOVERS)
            {
                if (pass->statistics)
                {
                    pass->statistics->movers_unpriced++;
                }
                return 3;
            }
            // each move's change across, once; and the movers in their geometric order, for the tie
            uint32_t by_key[ROUTER_EXACT_MOVERS] = {};
            for (uint32_t m = 0; m < k; m++)
            {
                _mover_t &mover = pass->movers.data[m];
                const _member_t &member = members[pass->roots.data[mover.variable]];
                _walk_shape_t shape = _walk_shape(pass, member.connector);
                for (uint32_t way = 0; way < 2; way++)
                {
                    mover.across[way] = mover.count[way] ? _parting_across(pass, shape, mover.first[way], mover.count[way], position) : 0;
                }
                uint32_t at = m;
                while (at > 0 && _member_before(member, members[pass->roots.data[pass->movers.data[by_key[at - 1]].variable]]))
                {
                    by_key[at] = by_key[at - 1];
                    at--;
                }
                by_key[at] = m;
            }
            // the assignments' own rooms, and `parting` with `parting_connectors` - read by one index, never more than
            // the moves - before any window moves
            if (_pass_refused(pass) || !list_resize(&pass->plain_lows, count) || !list_resize(&pass->plain_highs, count) || !list_resize(&pass->priced, separation_count) ||
                !list_resize(&pass->price_memo, 9 * separation_count) || !list_resize(&pass->price_known, 9 * separation_count) ||
                !list_reserve(&pass->parting, pass->moves.length) || !list_reserve(&pass->parting_connectors, pass->moves.length))
            {
                return 2;
            }
            memcpy(pass->plain_lows.data, pass->lows.data, sizeof(float64_t) * count);
            memcpy(pass->plain_highs.data, pass->highs.data, sizeof(float64_t) * count);
            memset(pass->price_known.data, 0, 9 * separation_count);
            uint32_t assignments = 1;
            for (uint32_t m = 0; m < k; m++)
            {
                assignments *= 3;
            }
            bool found = false;
            _given_t best = {};
            uint32_t best_signs[ROUTER_EXACT_MOVERS] = {};
            uint32_t signs[ROUTER_EXACT_MOVERS] = {}; // 0 west, 1 stay, 2 east
            for (uint32_t assignment = 0; assignment < assignments && !_pass_refused(pass); assignment++)
            {
                memcpy(pass->lows.data, pass->plain_lows.data, sizeof(float64_t) * count);
                memcpy(pass->highs.data, pass->plain_highs.data, sizeof(float64_t) * count);
                bool allowed = true;
                for (uint32_t m = 0, rest = assignment; m < k; m++, rest /= 3)
                {
                    signs[m] = rest % 3;
                    const _mover_t &mover = pass->movers.data[m];
                    uint32_t v = mover.variable;
                    allowed = allowed && (signs[m] == 1 || mover.allowed[signs[m] / 2]);
                    pass->highs.data[v] = signs[m] == 2 ? pass->highs.data[v] : 0.0;
                    pass->lows.data[v] = signs[m] == 0 ? pass->lows.data[v] : 0.0;
                }
                // never two left on the line together where the plain windows part them: what they could leave, the
                // assignment does not make the residue
                for (uint32_t at = 0; at < separation_count && allowed; at++)
                {
                    uint32_t u = pass->channel_pairs.data[2 * at];
                    uint32_t w = pass->channel_pairs.data[2 * at + 1];
                    bool parted = pass->plain_lows.data[u] + hair <= pass->plain_highs.data[w] || pass->plain_lows.data[w] + hair <= pass->plain_highs.data[u];
                    allowed = !parted || pass->lows.data[u] + hair <= pass->highs.data[w] || pass->lows.data[w] + hair <= pass->highs.data[u];
                }
                if (!allowed)
                {
                    continue;
                }
                // the pairs with a mover in them, priced under the moves made
                for (uint32_t at = 0; at < separation_count; at++)
                {
                    uint32_t u = pass->channel_pairs.data[2 * at];
                    uint32_t w = pass->channel_pairs.data[2 * at + 1];
                    uint32_t mover_u = pass->mover_of.data[u];
                    uint32_t mover_w = pass->mover_of.data[w];
                    if (mover_u == _NONE && mover_w == _NONE)
                    {
                        pass->priced.data[at] = pass->prices.data[at];
                        continue;
                    }
                    uint32_t sign_u = mover_u == _NONE ? 1 : signs[mover_u];
                    uint32_t sign_w = mover_w == _NONE ? 1 : signs[mover_w];
                    uint32_t key = 9 * at + 3 * sign_u + sign_w;
                    if (!pass->price_known.data[key])
                    {
                        list_clear(&pass->parting);
                        list_clear(&pass->parting_connectors);
                        uint32_t sides[2] = {mover_u, mover_w};
                        uint32_t side_signs[2] = {sign_u, sign_w};
                        for (uint32_t side = 0; side < 2; side++)
                        {
                            if (sides[side] == _NONE || side_signs[side] == 1)
                            {
                                continue;
                            }
                            const _mover_t &mover = pass->movers.data[sides[side]];
                            uint32_t way = side_signs[side] / 2;
                            uint64_t connector = members[pass->roots.data[mover.variable]].connector;
                            for (uint32_t c = mover.first[way]; c < mover.first[way] + mover.count[way]; c++)
                            {
                                list_push_reserved(&pass->parting) = pass->moves.data[c];
                                list_push_reserved(&pass->parting_connectors) = connector;
                            }
                        }
                        uint32_t i = pass->pair_roots.data[2 * at];
                        uint32_t j = pass->pair_roots.data[2 * at + 1];
                        pass->price_memo.data[key] = _pair_price(pass, members[i], pass->line_of.data[i] == _NONE, members[j], pass->line_of.data[j] == _NONE, position);
                        pass->price_known.data[key] = 1;
                        list_clear(&pass->parting);
                        list_clear(&pass->parting_connectors);
                    }
                    pass->priced.data[at] = pass->price_memo.data[key];
                }
                if (!_channel_order(pass, count, pass->channel_pairs.data, pass->priced.data, separation_count, pass->triples.data, pass->triples.length / 3, hair))
                {
                    continue;
                }
                if (!_order_edges(pass, count, pass->channel_pairs.data, separation_count, hair) || !_order_fits(pass, count, hair))
                {
                    continue;
                }
                // what it costs: the orders realised - a pair the moves leave the residue of the second pass, on one line and
                // neither able to leave, priced as the walk alone prices it - the comings back crossed and each move's change
                // across
                _given_t cost = {};
                for (uint32_t at = 0; at < separation_count && !_given_is_refused(cost); at++)
                {
                    uint32_t u = pass->channel_pairs.data[2 * at];
                    uint32_t w = pass->channel_pairs.data[2 * at + 1];
                    bool left_residue = !pass->priced.data[at].priced && pass->prices.data[at].priced;
                    const _price_t &price = left_residue ? pass->prices.data[at] : pass->priced.data[at];
                    if (!price.priced || (!(pass->lows.data[u] + hair <= pass->highs.data[w]) && !(pass->lows.data[w] + hair <= pass->highs.data[u])))
                    {
                        continue;
                    }
                    bool u_low = pass->place.data[u] < pass->place.data[w];
                    uint32_t paid = u_low ? price.low : price.high;
                    if (paid >= _REFUSED)
                    {
                        cost = _given_refused();
                        continue;
                    }
                    cost.crossings += paid;
                    bool wanted_low = price.low < price.high || (price.low == price.high && price.prefer_low);
                    cost.reversals += u_low != wanted_low ? 1 : 0;
                }
                if (_given_is_refused(cost))
                {
                    continue;
                }
                for (uint32_t at = 0; at + 2 < pass->triples.length; at += 3)
                {
                    uint32_t member = pass->triples.data[at];
                    uint32_t segment = pass->triples.data[at + 1];
                    uint32_t end = pass->triples.data[at + 2];
                    bool segment_below = pass->place.data[segment] < pass->place.data[member];
                    bool end_below = pass->place.data[end] < pass->place.data[member];
                    cost.crossings += segment_below != end_below ? 1 : 0;
                }
                for (uint32_t m = 0; m < k; m++)
                {
                    cost.crossings += signs[m] == 1 ? 0 : pass->movers.data[m].across[signs[m] / 2];
                }
                if (found && _given_less(best, cost))
                {
                    continue;
                }
                // realised as priced: each mover sent where the assignment says, which the solve decides - one sent east that
                // nothing pushes stays on the line, which another assignment prices as it is
                bool realised = _channel_solve(pass, count, hair);
                for (uint32_t m = 0; m < k && realised; m++)
                {
                    float64_t at = pass->positions.data[pass->movers.data[m].variable];
                    realised = signs[m] == 0 ? at < 0.0 : (signs[m] == 2 ? at > 0.0 : at == 0.0);
                }
                if (!realised)
                {
                    continue;
                }
                bool better = !found || _given_less(cost, best);
                if (found && !_given_less(cost, best) && !_given_less(best, cost))
                {
                    // the tie: the movers' signs in their geometric order, stay before west before east
                    static const uint32_t rank[3] = {1, 0, 2};
                    for (uint32_t at = 0; at < k; at++)
                    {
                        uint32_t m = by_key[at];
                        if (signs[m] != best_signs[m])
                        {
                            better = rank[signs[m]] < rank[best_signs[m]];
                            break;
                        }
                    }
                }
                if (better)
                {
                    found = true;
                    best = cost;
                    memcpy(best_signs, signs, sizeof(signs));
                }
            }
            memcpy(pass->lows.data, pass->plain_lows.data, sizeof(float64_t) * count);
            memcpy(pass->highs.data, pass->plain_highs.data, sizeof(float64_t) * count);
            if (!found || _pass_refused(pass))
            {
                return 2;
            }
            // the cheapest realised: its windows, and its prices, all asked already
            for (uint32_t m = 0; m < k; m++)
            {
                uint32_t v = pass->movers.data[m].variable;
                pass->highs.data[v] = best_signs[m] == 2 ? pass->highs.data[v] : 0.0;
                pass->lows.data[v] = best_signs[m] == 0 ? pass->lows.data[v] : 0.0;
            }
            for (uint32_t at = 0; at < separation_count; at++)
            {
                uint32_t mover_u = pass->mover_of.data[pass->channel_pairs.data[2 * at]];
                uint32_t mover_w = pass->mover_of.data[pass->channel_pairs.data[2 * at + 1]];
                if (mover_u == _NONE && mover_w == _NONE)
                {
                    pass->priced.data[at] = pass->prices.data[at];
                    continue;
                }
                uint32_t sign_u = mover_u == _NONE ? 1 : best_signs[mover_u];
                uint32_t sign_w = mover_w == _NONE ? 1 : best_signs[mover_w];
                pass->priced.data[at] = pass->price_memo.data[9 * at + 3 * sign_u + sign_w];
            }
            return 1;
        }

        // One line solved: each channel - its members that touch, by transitivity, and what stands on the line among them,
        // fixed where it stands - where two nets touch in it: its walls, its order (_channel_order), and one VPSC solve; each
        // member's result written, and the connectors whose segments moved noted.
        static void _solve_line(_pass_t *pass, _line_t *line)
        {
            float64_t position = line->position;
            list_clear(&pass->channel);
            list_clear(&pass->line_of);
            const _line_t *stands = _index_line(pass->stands, position);
            uint32_t stand_count = stands ? stands->members.length : 0;
            // **Every room asked**: `channel` and `line_of` are read by one index, and so are the
            // channel's `roots` and the `variable_of` that names their places - their rooms first. Refused, the line is
            // left as it was, and the call's latch ends it.
            uint32_t n = line->members.length + stand_count;
            if (!list_reserve(&pass->channel, n) || !list_reserve(&pass->line_of, n) || !list_resize(&pass->chain, n) || !list_resize(&pass->variable_of, n) ||
                !list_reserve(&pass->roots, n))
            {
                return;
            }
            for (uint32_t at_member = 0, at_stand = 0; at_member < line->members.length || at_stand < stand_count;)
            {
                bool stand = at_stand < stand_count && (at_member >= line->members.length || stands->members.data[at_stand].low < line->members.data[at_member].low);
                if (stand)
                {
                    _member_t standing = stands->members.data[at_stand++];
                    standing.fixed = true;
                    list_push_reserved(&pass->channel) = standing;
                    list_push_reserved(&pass->line_of) = _NONE;
                    continue;
                }
                list_push_reserved(&pass->channel) = line->members.data[at_member];
                list_push_reserved(&pass->line_of) = at_member++;
            }
            const _member_t *members = pass->channel.data;
            for (uint32_t index = 0; index < n; index++)
            {
                pass->chain.data[index] = index;
            }
            list_clear(&pass->separations);
            for (uint32_t i = 0; i < n; i++)
            {
                for (uint32_t j = i + 1; j < n; j++)
                {
                    if (members[j].low > members[i].high)
                    {
                        break; // by low: nothing after touches i
                    }
                    if (!_touch(members[i].low, members[i].high, members[j].low, members[j].high))
                    {
                        continue;
                    }
                    _uf_union(&pass->chain, i, j);
                    if (members[i].net != members[j].net && (pass->line_of.data[i] != _NONE || pass->line_of.data[j] != _NONE))
                    {
                        // one net may run on itself - one conductor - and is held to nothing; two that stand do not move
                        list_push(&pass->separations, i);
                        list_push(&pass->separations, j);
                    }
                }
            }
            float64_t line_reach = 0.0;
            uint32_t moved = 0;
            float64_t hair = pass->spacing * _HAIR;
            for (uint32_t head = 0; head < n; head++)
            {
                if (_pass_refused(pass))
                {
                    return; // the line as it was: its results unwritten
                }
                if (_uf_find(&pass->chain, head) != head)
                {
                    continue;
                }
                list_clear(&pass->roots);
                bool holds_member = false;
                for (uint32_t index = head; index < n; index++)
                {
                    if (_uf_find(&pass->chain, index) == head)
                    {
                        pass->variable_of.data[index] = pass->roots.length;
                        list_push_reserved(&pass->roots) = index;
                        holds_member = holds_member || pass->line_of.data[index] != _NONE;
                    }
                }
                if (!holds_member)
                {
                    continue;
                }
                uint32_t count = pass->roots.length;
                // **A channel's count, first known here**, and held before anything is sized by it: its
                // pairs, their prices (`2 * separation_count`, `9 * separation_count` in _parting_choose), the order's four
                // tables (`count * count` in _channel_order) and the solve's lists all come after, so none of them sees
                // a count past the maximum, and the static_assert above _channel_order proves each of their products fits.
                // A channel's pairs are distinct members of it, each pair once, so they are at most `count * (count - 1) / 2`.
                // Past it the call is refused - its latch, as a room refused - and router_statistics says why.
                if (pass->statistics)
                {
                    pass->statistics->largest_channel = maximum(pass->statistics->largest_channel, count);
                }
                if (count > ROUTER_MAXIMUM_CHANNEL_ELEMENTS)
                {
                    pass->build->latch->refused = true;
                    pass->build->latch->channel_too_large = true;
                    return; // the line as it was: its results unwritten, and the call's latch ends it
                }
                // the channel's separations, as pairs of its variables
                list_clear(&pass->channel_pairs);
                for (uint32_t at = 0; at + 1 < pass->separations.length; at += 2)
                {
                    if (_uf_find(&pass->chain, pass->separations.data[at]) == head)
                    {
                        list_push(&pass->channel_pairs, pass->separations.data[at]);
                        list_push(&pass->channel_pairs, pass->separations.data[at + 1]);
                    }
                }
                uint32_t separation_count = pass->channel_pairs.length / 2;
                bool solved = false;
                if (separation_count)
                {
                    // no segment moves further than every separation of its channel laid end to end
                    float64_t reach = (float64_t)(separation_count + 1) * pass->spacing;
                    line_reach = maximum(line_reach, reach);
                    if (_pass_refused(pass) || !list_resize(&pass->lows, count) || !list_resize(&pass->highs, count) || !list_resize(&pass->prices, separation_count) ||
                        !list_resize(&pass->pair_roots, 2 * separation_count) || !list_resize(&pass->corner_blocks, count))
                    {
                        return;
                    }
                    for (uint32_t v = 0; v < count; v++)
                    {
                        const _member_t &s = members[pass->roots.data[v]];
                        // the window as how far off the line, every wall read so (`_quarter_way`): the orders and the solve
                        // ask the same of a channel wherever the diagram stands
                        float64_t low = -reach;
                        float64_t high = reach;
                        if (pass->line_of.data[pass->roots.data[v]] == _NONE || s.fixed)
                        {
                            pass->lows.data[v] = 0.0; // what stands, and a jog the first pass made: held where they stand
                            pass->highs.data[v] = 0.0;
                            continue;
                        }
                        _obstacle_walls(pass->build, pass->vertical, position, s.low, s.high, reach, &low, &high);
                        // the nearest segment of another line overlapping it, either side
                        uint32_t at = _index_at(pass->index, position);
                        for (uint32_t step = at; step > 0;)
                        {
                            step--;
                            const _line_t *other = &pass->index->lines.data[pass->index->slots.data[step]];
                            if (other->position < position - 2.0 * reach)
                            {
                                break;
                            }
                            bool found = false;
                            for (uint32_t m = 0; m < other->members.length && !found; m++)
                            {
                                found = _touch(other->members.data[m].low, other->members.data[m].high, s.low, s.high);
                            }
                            if (found)
                            {
                                _wall_toward(other->position - position, &low, &high);
                                break;
                            }
                        }
                        for (uint32_t step = at + 1; step < pass->index->positions.length; step++)
                        {
                            const _line_t *other = &pass->index->lines.data[pass->index->slots.data[step]];
                            if (other->position > position + 2.0 * reach)
                            {
                                break;
                            }
                            bool found = false;
                            for (uint32_t m = 0; m < other->members.length && !found; m++)
                            {
                                found = _touch(other->members.data[m].low, other->members.data[m].high, s.low, s.high);
                            }
                            if (found)
                            {
                                _wall_toward(other->position - position, &low, &high);
                                break;
                            }
                        }
                        // its own path's segments of the axis two along
                        const _routed_t *routed = _routed_at(pass->routes, s.connector);
                        const list_t<route_point_t> &path = pass->vertical ? routed->path : routed->middle;
                        for (uint32_t side = 0; side < 2; side++)
                        {
                            uint32_t other = side ? s.index + 2 : (s.index >= 2 ? s.index - 2 : _NONE);
                            if (other == _NONE || other + 1 >= path.length)
                            {
                                continue;
                            }
                            route_point_t p = path.data[other];
                            _wall_toward((pass->vertical ? p.x : p.y) - position, &low, &high);
                        }
                        if (!pass->vertical)
                        {
                            _apart_walls(pass, s, &low, &high);
                            _jog_walls(pass, s, &low, &high);
                        }
                        // the routes' ends of other nets beside it, and their leads' far points: swept past, a lead would be
                        // crossed, and pressed onto a far point - on the grown edge the segment may be held against - it would
                        // touch it. An end at the segment's own end height too: its corner would sweep past
                        for (uint32_t at_end = _index_at(pass->ends, s.low); at_end < pass->ends->positions.length && pass->ends->positions.data[at_end] <= s.high; at_end++)
                        {
                            const _line_t *ends = &pass->ends->lines.data[pass->ends->slots.data[at_end]];
                            for (uint32_t m = 0; m < ends->members.length; m++)
                            {
                                const _member_t &end = ends->members.data[m];
                                if (end.net == s.net || fabs(end.low - position) > reach || end.low == position)
                                {
                                    continue; // on the line it stands there, the stands' to say
                                }
                                _wall_toward(end.low - position, &low, &high);
                            }
                        }
                        pass->lows.data[v] = low;
                        pass->highs.data[v] = high;
                    }
                    // the orders: each separation priced, the channel ordered by what it gives away, the separations oriented
                    for (uint32_t at = 0; at < separation_count; at++)
                    {
                        uint32_t i = pass->channel_pairs.data[2 * at];
                        uint32_t j = pass->channel_pairs.data[2 * at + 1];
                        pass->pair_roots.data[2 * at] = i;
                        pass->pair_roots.data[2 * at + 1] = j;
                        pass->prices.data[at] = _pair_price(pass, members[i], pass->line_of.data[i] == _NONE, members[j], pass->line_of.data[j] == _NONE, position);
                        pass->channel_pairs.data[2 * at] = pass->variable_of.data[i];
                        pass->channel_pairs.data[2 * at + 1] = pass->variable_of.data[j];
                    }
                    // the comings back: a route's segment ending at its own end standing on the line, and each member of another
                    // net going on past that end
                    list_clear(&pass->triples);
                    for (uint32_t e = 0; e < count; e++)
                    {
                        uint32_t end_index = pass->roots.data[e];
                        if (pass->line_of.data[end_index] != _NONE)
                        {
                            continue;
                        }
                        const _member_t &end = members[end_index];
                        for (uint32_t b = 0; b < count; b++)
                        {
                            uint32_t segment_index = pass->roots.data[b];
                            const _member_t &segment = members[segment_index];
                            if (pass->line_of.data[segment_index] == _NONE || segment.fixed || segment.connector != end.connector)
                            {
                                continue;
                            }
                            bool at_its_end = end.low == end.high ? (end.low == segment.low || end.low == segment.high) : (end.high == segment.low || end.low == segment.high);
                            if (!at_its_end)
                            {
                                continue;
                            }
                            for (uint32_t a = 0; a < count; a++)
                            {
                                uint32_t member_index = pass->roots.data[a];
                                const _member_t &member = members[member_index];
                                if (pass->line_of.data[member_index] == _NONE || member.net == segment.net || !_touch(member.low, member.high, end.low, end.high))
                                {
                                    continue;
                                }
                                list_push(&pass->triples, a);
                                list_push(&pass->triples, b);
                                list_push(&pass->triples, e);
                            }
                        }
                    }
                    // the chosen room, in the first pass: the order's second key
                    if (_pass_refused(pass))
                    {
                        return; // a price's or a coming back's room
                    }
                    for (uint32_t v = 0; v < count; v++)
                    {
                        pass->corner_blocks.data[v] = 0;
                        const _member_t &s = members[pass->roots.data[v]];
                        if (!pass->vertical || pass->line_of.data[pass->roots.data[v]] == _NONE || s.fixed)
                        {
                            continue;
                        }
                        bool blocks_low = false;
                        bool blocks_high = false;
                        _corner_walls(pass, s, position, &blocks_low, &blocks_high);
                        pass->corner_blocks.data[v] = (uint8_t)((blocks_low ? _BLOCKS_LOW : 0) | (blocks_high ? _BLOCKS_HIGH : 0));
                    }
                    // who moves, in the first pass: an assignment realised as windows, with its prices; dropped together where no
                    // order fits them or no solve meets them, the windows as they were and the prices the walk's alone
                    const _price_t *prices = pass->prices.data;
                    uint32_t movers = pass->vertical ? _parting_choose(pass, members, count, separation_count, position, hair) : 0;
                    if (_pass_refused(pass))
                    {
                        return;
                    }
                    if (movers == 1)
                    {
                        prices = pass->priced.data;
                    }
                    if (movers == 2 && pass->statistics)
                    {
                        pass->statistics->corner_drops++;
                    }
                    bool repaired = false;
                    for (uint32_t attempt = 0; attempt < 2 && !solved; attempt++)
                    {
                        if (attempt == 1)
                        {
                            if (movers != 1)
                            {
                                break;
                            }
                            memcpy(pass->lows.data, pass->plain_lows.data, sizeof(float64_t) * count);
                            memcpy(pass->highs.data, pass->plain_highs.data, sizeof(float64_t) * count);
                            prices = pass->prices.data;
                            movers = 2;
                            if (pass->statistics)
                            {
                                pass->statistics->corner_drops++;
                            }
                        }
                        repaired = false;
                        bool ordered = _channel_order(pass, count, pass->channel_pairs.data, prices, separation_count, pass->triples.data, pass->triples.length / 3, hair) &&
                                       _order_edges(pass, count, pass->channel_pairs.data, separation_count, hair);
                        if (_pass_refused(pass))
                        {
                            return; // never an order by room taken for a refusal
                        }
                        if (!ordered || !_order_fits(pass, count, hair))
                        {
                            // room before order: where the order chosen does not fit, the one by room, which fits
                            // wherever any order does. The minimiser holds the windows' orders hard, so this
                            // fires only where a price's refusal closes a cycle with them, or where the order chosen does not
                            // pack to a hair: no scene reaches it, and `room_repairs` counts it
                            if (_pass_refused(pass) || !list_resize(&pass->order, count))
                            {
                                return;
                            }
                            for (uint32_t v = 0; v < count; v++)
                            {
                                pass->order.data[v] = v;
                            }
                            if (!_sort(pass->allocator, pass->order.data, count, pass, _by_room) || !_order_edges(pass, count, pass->channel_pairs.data, separation_count, hair))
                            {
                                return;
                            }
                            repaired = true;
                        }
                        if (_order_fits(pass, count, hair))
                        {
                            solved = _channel_solve(pass, count, hair);
                        }
                        if (_pass_refused(pass))
                        {
                            return;
                        }
                    }
                    if (repaired && pass->statistics)
                    {
                        pass->statistics->room_repairs++;
                    }
                }
                // the results: what the solve gave, or where each stood - no order fits, or nothing to part
                for (uint32_t v = 0; v < count; v++)
                {
                    uint32_t index = pass->roots.data[v];
                    uint32_t at_line = pass->line_of.data[index];
                    if (at_line == _NONE)
                    {
                        continue;
                    }
                    _member_t &member = line->members.data[at_line];
                    float64_t result = solved ? position + pass->positions.data[v] : position;
                    if (result != member.result)
                    {
                        map_set(pass->moved, member.connector, true);
                        member.result = result;
                    }
                    moved += result != position ? 1 : 0;
                }
            }
            line->reach = line_reach;
            line->moved = moved;
            line->dirty = false;
        }

        // The members a path gives a pass: its segments of the pass's axis. Of a middle, a jog the
        // first pass made is pinned; and its segments down come with a point at each far point a jog
        // of the second pass would grow from, pinned.
        static void _path_members(const _routed_t &routed, const list_t<route_point_t> &path, bool vertical, bool middle, list_t<_member_t> *out, list_t<float64_t> *positions)
        {
            list_clear(out);
            list_clear(positions);
            // `out` and `positions` are read by one index: their room first - a segment each and the two far points -
            // or none, the call's latch having the refusal
            if (!list_reserve(out, path.length + 2) || !list_reserve(positions, path.length + 2))
            {
                return;
            }
            for (uint32_t index = 0; index + 1 < path.length; index++)
            {
                route_point_t a = path.data[index];
                route_point_t b = path.data[index + 1];
                bool down = a.x == b.x && a.y != b.y;
                bool across = a.y == b.y && a.x != b.x;
                if (vertical ? !down : !across)
                {
                    continue;
                }
                _member_t member = {};
                member.connector = routed.input.id;
                member.index = index;
                member.low = vertical ? minimum(a.y, b.y) : minimum(a.x, b.x);
                member.high = vertical ? maximum(a.y, b.y) : maximum(a.x, b.x);
                member.key[0] = routed.input.from.x;
                member.key[1] = routed.input.from.y;
                member.key[2] = routed.input.to.x;
                member.key[3] = routed.input.to.y;
                member.net = routed.net;
                member.result = vertical ? a.x : a.y;
                member.fixed = routed.owned || (middle && ((index == 0 && routed.head_jog) || (index + 2 == path.length && routed.tail_jog)));
                list_push_reserved(out) = member;
                list_push_reserved(positions) = vertical ? a.x : a.y;
            }
            if (middle && vertical)
            {
                for (uint32_t tail = 0; tail < 2; tail++)
                {
                    if (!_jog_maker(routed, path, tail))
                    {
                        continue;
                    }
                    route_point_t far = tail ? path.data[path.length - 1] : path.data[0];
                    _member_t member = {};
                    member.connector = routed.input.id;
                    member.index = tail ? path.length - 2 : 0;
                    member.low = far.y;
                    member.high = far.y;
                    member.key[0] = routed.input.from.x;
                    member.key[1] = routed.input.from.y;
                    member.key[2] = routed.input.to.x;
                    member.key[3] = routed.input.to.y;
                    member.net = routed.net;
                    member.result = far.x;
                    member.fixed = true;
                    member.point = true;
                    list_push_reserved(out) = member;
                    list_push_reserved(positions) = far.x;
                }
            }
        }

        struct _change_t // a segment that came, went or changed on a pass's line
        {
            float64_t position, low, high;
        };

        // ---- the marks ------------------------------------------------------------------------
        // A hop is a pair's: two routes of two nets crossing, the one across hopping. A dot is a
        // place's: two routes of one net on one line parting there, away from their ends, named by
        // the least of every pair that parts at that place. Kept by place, and every place where a
        // changed or gone route's old or new segments and a segment of its net on their line have an
        // end is asked again against every route at it - so a route leaving takes what only it made,
        // and the rest still name the place.

        struct _hop_t
        {
            float64_t x, y;
            uint64_t across, down;
        };

        struct _dot_t
        {
            float64_t x, y;
            uint64_t least; // the least connector of the pairs that part there
        };

        static int _hop_order(const void *first, const void *second)
        {
            const _hop_t *a = (const _hop_t *)first;
            const _hop_t *b = (const _hop_t *)second;
            if (a->x != b->x)
            {
                return a->x < b->x ? -1 : 1;
            }
            if (a->y != b->y)
            {
                return a->y < b->y ? -1 : 1;
            }
            if (a->across != b->across)
            {
                return a->across < b->across ? -1 : 1;
            }
            return a->down < b->down ? -1 : (a->down > b->down ? 1 : 0);
        }

        static int _dot_order(const void *first, const void *second)
        {
            const _dot_t *a = (const _dot_t *)first;
            const _dot_t *b = (const _dot_t *)second;
            if (a->x != b->x)
            {
                return a->x < b->x ? -1 : 1;
            }
            if (a->y != b->y)
            {
                return a->y < b->y ? -1 : 1;
            }
            return a->least < b->least ? -1 : (a->least > b->least ? 1 : 0);
        }

        // ---- the router's state ---------------------------------------------------------------

        struct _router_t
        {
            allocator_t *allocator;             // the router's: what `latch` passes to
            _latch_t latch;                     // every room of the state and of a call; cleared as a door begins
            bool routed;                        // a route() has run
            router_options_t options;           // resolved, as the last route() ran
            list_t<route_obstacle_t> obstacles; // the last input, sorted by id
            list_t<_routed_t> connectors;       // sorted by id
            _index_t downs;                     // the first pass's lines: the searched paths' segments down, by x
            _index_t crosses;                   // and their segments across, by y: what a segment down's move lengthens into, which its price reads
            _index_t acrosses;                  // the second's: the first's paths' segments across, by y
            _index_t apart;                     // the first's paths' segments down by their new x: the ends the second keeps apart
            _index_t final_downs;               // the routes' segments down, by x, and
            _index_t final_acrosses;            // across, by y: the marks'
            _index_t ends_by_y;                 // the routes' ends as points, by y - the first pass's - and
            _index_t ends_by_x;                 // by x, the second's
            _index_t stands_down;               // what stands on a line down, by x - the first pass's - and
            _index_t stands_across;             // on a line across, by y, the second's: leads by their extent, their ends and joints as points
            list_t<_hop_t> hops;                // sorted
            list_t<_dot_t> dots;                // sorted
            list_t<route_mark_t> marks;
            router_statistics_t statistics;
        };

        // The state, made on first use from the router's allocator; null when that room was refused.
        // Everything in it is made from its latch, which lives in it and so never moves.
        static _router_t *_router_state(router_t *router)
        {
            if (!router->_state)
            {
                allocator_t *backing = router->allocator ? router->allocator : allocator_default();
                router->allocator = backing;
                _router_t *state = allocate_array<_router_t>(backing, 1);
                if (!state)
                {
                    return nullptr;
                }
                *state = {};
                _latch_init(&state->latch, backing);
                state->allocator = backing;
                allocator_t *allocator = &state->latch.rooms;
                list_init(&state->obstacles, allocator);
                list_init(&state->connectors, allocator);
                _index_init(&state->downs, allocator);
                _index_init(&state->crosses, allocator);
                _index_init(&state->acrosses, allocator);
                _index_init(&state->apart, allocator);
                _index_init(&state->final_downs, allocator);
                _index_init(&state->final_acrosses, allocator);
                _index_init(&state->ends_by_y, allocator);
                _index_init(&state->ends_by_x, allocator);
                _index_init(&state->stands_down, allocator);
                _index_init(&state->stands_across, allocator);
                list_init(&state->hops, allocator);
                list_init(&state->dots, allocator);
                list_init(&state->marks, allocator);
                router->_state = state;
            }
            return router->_state;
        }

        static void _routed_init(_routed_t *routed, allocator_t *allocator)
        {
            list_init(&routed->raw, allocator);
            list_init(&routed->path, allocator);
            list_init(&routed->middle, allocator);
            list_init(&routed->moved, allocator);
            list_init(&routed->route, allocator);
        }

        static void _routed_free(_routed_t *routed)
        {
            list_free(&routed->raw);
            list_free(&routed->path);
            list_free(&routed->middle);
            list_free(&routed->moved);
            list_free(&routed->route);
        }

        // Everything routed given back and every index emptied: what an options change or the first
        // call begins from.
        static void _router_reset(_router_t *state)
        {
            for (uint32_t index = 0; index < state->connectors.length; index++)
            {
                _routed_free(&state->connectors.data[index]);
            }
            list_clear(&state->connectors);
            list_clear(&state->obstacles);
            _index_t *indexes[10] = {&state->downs, &state->crosses, &state->acrosses, &state->apart, &state->final_downs,
                                     &state->final_acrosses, &state->ends_by_y, &state->ends_by_x, &state->stands_down, &state->stands_across};
            for (uint32_t at = 0; at < 10; at++)
            {
                _index_free(indexes[at]);
                _index_init(indexes[at], &state->latch.rooms);
            }
            list_clear(&state->hops);
            list_clear(&state->dots);
            list_clear(&state->marks);
        }

        // ---- a call's updates of the indexes ----------------------------------------------------

        struct _update_t
        {
            allocator_t *allocator;
            list_t<_change_t> changes; // what came, went or changed on the lines, for _dirty_near
            list_t<float64_t> touched; // the lines of an index that took or lost a member
            list_t<_member_t> members; // scratch
            list_t<float64_t> positions;
        };

        static void _members_out(_update_t *update, _index_t *index, const _routed_t &routed, const list_t<route_point_t> &path, bool vertical, bool middle, bool note)
        {
            _path_members(routed, path, vertical, middle, &update->members, &update->positions);
            for (uint32_t at = 0; at < update->members.length; at++)
            {
                const _member_t &member = update->members.data[at];
                _index_remove(index, update->positions.data[at], member.connector, member.index);
                if (note)
                {
                    list_push(&update->changes, _change_t{update->positions.data[at], member.low, member.high});
                    list_push(&update->touched, update->positions.data[at]);
                }
            }
        }

        static void _members_in(_update_t *update, _index_t *index, const _routed_t &routed, const list_t<route_point_t> &path, bool vertical, bool middle, bool note)
        {
            _path_members(routed, path, vertical, middle, &update->members, &update->positions);
            for (uint32_t at = 0; at < update->members.length; at++)
            {
                const _member_t &member = update->members.data[at];
                _index_insert(index, update->allocator, update->positions.data[at], member);
                if (note)
                {
                    list_push(&update->changes, _change_t{update->positions.data[at], member.low, member.high});
                    list_push(&update->touched, update->positions.data[at]);
                }
            }
        }

        // A route's two ends as points, in an index of ends by one axis: each a member of no length at
        // the other.
        static void _ends_update(_index_t *index, allocator_t *allocator, const _routed_t &routed, bool by_x, bool in, list_t<_change_t> *changes)
        {
            // the two ends, and where a route was found its leads' far points - on the grown edge a
            // segment may be pressed against - where a lead has one
            route_point_t ends[4] = {{routed.input.from.x, routed.input.from.y}, {routed.input.to.x, routed.input.to.y}, routed.start, routed.goal};
            for (uint32_t side = 0; side < 4; side++)
            {
                if (side >= 2 && (!routed.found || (ends[side].x == ends[side - 2].x && ends[side].y == ends[side - 2].y)))
                {
                    continue;
                }
                float64_t position = by_x ? ends[side].x : ends[side].y;
                float64_t along = by_x ? ends[side].y : ends[side].x;
                if (in)
                {
                    _member_t member = {};
                    member.connector = routed.input.id;
                    member.index = side;
                    member.low = along;
                    member.high = along;
                    member.net = routed.net;
                    member.result = position;
                    member.fixed = true;
                    member.point = true;
                    if (_index_insert(index, allocator, position, member)) // refused, no line to read
                    {
                        index->lines.data[index->slots.data[_index_at(index, position)]].dirty = false; // an index of ends is never solved
                    }
                }
                else
                {
                    _index_remove(index, position, routed.input.id, side);
                }
                if (changes)
                {
                    list_push(changes, _change_t{position, along, along});
                }
            }
        }

        static int32_t _sign(float64_t value)
        {
            return value > 0.0 ? 1 : (value < 0.0 ? -1 : 0);
        }

        static void _stand(_index_t *index, allocator_t *allocator, const _routed_t &routed, uint32_t code, float64_t position, float64_t low, float64_t high, int32_t away, bool in, list_t<_change_t> *changes)
        {
            if (in)
            {
                _member_t member = {};
                member.connector = routed.input.id;
                member.index = code;
                member.low = low;
                member.high = high;
                member.net = routed.net;
                member.result = position;
                member.fixed = true;
                member.away = away;
                if (_index_insert(index, allocator, position, member)) // refused, no line to read
                {
                    index->lines.data[index->slots.data[_index_at(index, position)]].dirty = false; // an index of stands is never solved
                }
            }
            else
            {
                _index_remove(index, position, routed.input.id, code);
            }
            list_push(changes, _change_t{position, low, high});
        }

        // What a route's ends stand on the lines with, for the segments of other nets: each lead on its
        // own line by its extent, and its two ends as points on the lines across it - a joint, which
        // has no lead, a point on both. A point says the side across its line its lead or route goes on
        // toward from it, none where it goes on along the line or to both sides.
        static void _stands_update(_router_t *state, allocator_t *allocator, const _routed_t &routed, bool in, list_t<_change_t> *down_changes, list_t<_change_t> *across_changes)
        {
            if (!routed.found || !routed.path.length)
            {
                return;
            }
            for (uint32_t tail = 0; tail < 2; tail++)
            {
                const route_end_t &end = tail ? routed.input.to : routed.input.from;
                route_point_t port = {end.x, end.y};
                route_point_t far = tail ? routed.goal : routed.start;
                route_point_t on = far; // where the path goes on from the far point
                if (routed.path.length >= 2)
                {
                    on = tail ? routed.path.data[routed.path.length - 2] : routed.path.data[1];
                }
                int32_t on_x = _sign(on.x - far.x);
                int32_t on_y = _sign(on.y - far.y);
                uint32_t code = tail * 4;
                if (port.x == far.x && port.y == far.y)
                {
                    _stand(&state->stands_down, allocator, routed, code + 3, far.x, far.y, far.y, on_x, in, down_changes);
                    _stand(&state->stands_across, allocator, routed, code + 3, far.y, far.x, far.x, on_y, in, across_changes);
                }
                else if (port.y == far.y)
                {
                    // a lead across; at its far point it goes back, and the path goes on - both sides where it carries on across
                    int32_t toward_far = _sign(far.x - port.x);
                    _stand(&state->stands_across, allocator, routed, code, port.y, minimum(port.x, far.x), maximum(port.x, far.x), 0, in, across_changes);
                    _stand(&state->stands_down, allocator, routed, code + 1, port.x, port.y, port.y, toward_far, in, down_changes);
                    _stand(&state->stands_down, allocator, routed, code + 2, far.x, far.y, far.y, on_x == toward_far ? 0 : -toward_far, in, down_changes);
                }
                else
                {
                    int32_t toward_far = _sign(far.y - port.y);
                    _stand(&state->stands_down, allocator, routed, code, port.x, minimum(port.y, far.y), maximum(port.y, far.y), 0, in, down_changes);
                    _stand(&state->stands_across, allocator, routed, code + 1, port.y, port.x, port.x, toward_far, in, across_changes);
                    _stand(&state->stands_across, allocator, routed, code + 2, far.y, far.x, far.x, on_y == toward_far ? 0 : -toward_far, in, across_changes);
                }
            }
        }

        // A route's end came or went at (`across`, `along`) - `across` on the pass's lines' axis: every
        // line within its reach of it with a member that spans it is to be solved again, a member that ends at its height
        // among them, whose corner the solve walls from sweeping past it.
        static void _dirty_point(_index_t *index, float64_t reach, float64_t across, float64_t along)
        {
            for (uint32_t at = _index_at(index, across - reach); at < index->positions.length && index->positions.data[at] <= across + reach; at++)
            {
                _line_t *line = &index->lines.data[index->slots.data[at]];
                if (line->dirty || line->reach <= 0.0 || fabs(line->position - across) > line->reach)
                {
                    continue;
                }
                for (uint32_t member = 0; member < line->members.length; member++)
                {
                    if (line->members.data[member].low <= along && along <= line->members.data[member].high)
                    {
                        line->dirty = true;
                        break;
                    }
                }
            }
        }

        static float64_t _member_result(const _index_t *index, float64_t position, uint64_t connector, uint32_t segment)
        {
            const _line_t *line = _index_line(index, position);
            for (uint32_t at = 0; line && at < line->members.length; at++)
            {
                if (line->members.data[at].connector == connector && line->members.data[at].index == segment)
                {
                    return line->members.data[at].result;
                }
            }
            return position;
        }

        // A path made from the one before it and a pass's results: each of its segments of the pass's
        // axis where the pass put it.
        // **Its room refused**, false with `out` as it was: the caller asks the call's latch.
        static bool _apply(const _index_t *index, const list_t<route_point_t> &from, uint64_t connector, bool vertical, list_t<route_point_t> *out)
        {
            if (!list_resize(out, from.length))
            {
                return false;
            }
            if (from.length)
            {
                memcpy(out->data, from.data, sizeof(route_point_t) * from.length);
            }
            for (uint32_t at = 0; at + 1 < from.length; at++)
            {
                route_point_t a = from.data[at];
                route_point_t b = from.data[at + 1];
                bool down = a.x == b.x && a.y != b.y;
                bool across = a.y == b.y && a.x != b.x;
                if (vertical ? !down : !across)
                {
                    continue;
                }
                float64_t position = vertical ? a.x : a.y;
                float64_t result = _member_result(index, position, connector, at);
                if (result == position)
                {
                    continue;
                }
                if (vertical)
                {
                    out->data[at].x = result;
                    out->data[at + 1].x = result;
                }
                else
                {
                    out->data[at].y = result;
                    out->data[at + 1].y = result;
                }
            }
            return true;
        }

        // The route: its from end, its lead's far point, the path where the passes put it - a jog
        // where its first segment moved off that point - then the to end's far point and the end.
        static void _route_made(_routed_t *routed)
        {
            list_clear(&routed->route);
            if (!routed->found)
            {
                return;
            }
            _push_point(&routed->route, 0, route_point_t{routed->input.from.x, routed->input.from.y});
            _push_point(&routed->route, 0, routed->start);
            for (uint32_t at = 0; at < routed->moved.length; at++)
            {
                _push_point(&routed->route, 0, routed->moved.data[at]);
            }
            _push_point(&routed->route, 0, routed->goal);
            _push_point(&routed->route, 0, route_point_t{routed->input.to.x, routed->input.to.y});
        }

        static void _pass_init(_pass_t *pass, allocator_t *allocator, const _build_t *build, list_t<_routed_t> *routes, bool vertical, float64_t spacing, _index_t *index, const _index_t *apart, const _index_t *ends,
                               const _index_t *stands, const _index_t *crosses, map_t<uint64_t, bool> *moved, router_statistics_t *statistics)
        {
            *pass = {};
            pass->ends = ends;
            pass->stands = stands;
            pass->crosses = crosses;
            pass->allocator = allocator;
            pass->build = build;
            pass->routes = routes;
            pass->vertical = vertical;
            pass->spacing = spacing;
            pass->index = index;
            pass->apart = apart;
            pass->moved = moved;
            pass->statistics = statistics;
            map_init(&pass->shapes, allocator);
            map_init(&pass->forced_at, allocator);
            list_init(&pass->shape_points, allocator);
            list_init(&pass->forced, allocator);
            list_init(&pass->parting, allocator);
            list_init(&pass->parting_connectors, allocator);
            list_init(&pass->moves, allocator);
            list_init(&pass->move_segments, allocator);
            list_init(&pass->movers, allocator);
            list_init(&pass->mover_of, allocator);
            list_init(&pass->pair_roots, allocator);
            list_init(&pass->priced, allocator);
            list_init(&pass->price_memo, allocator);
            list_init(&pass->price_known, allocator);
            list_init(&pass->covered, allocator);
            list_init(&pass->covered_connectors, allocator);
            list_init(&pass->way_pieces[0], allocator);
            list_init(&pass->way_pieces[1], allocator);
            list_init(&pass->frame, allocator);
            list_init(&pass->held, allocator);
            list_init(&pass->assignment, allocator);
            list_init(&pass->channel, allocator);
            list_init(&pass->prices, allocator);
            list_init(&pass->variables, allocator);
            list_init(&pass->constraints, allocator);
            list_init(&pass->edges, allocator);
            list_init(&pass->reverse, allocator);
            list_init(&pass->on_stack, allocator);
            list_init(&pass->placed, allocator);
            list_init(&pass->linked, allocator);
            list_init(&pass->below_state, allocator);
            list_init(&pass->below_cost, allocator);
            list_init(&pass->element_of, allocator);
            list_init(&pass->element_side, allocator);
            list_init(&pass->corner_blocks, allocator);
            list_init(&pass->element_order, allocator);
            list_init(&pass->element_triples, allocator);
            list_init(&pass->triples, allocator);
            list_init(&pass->best, allocator);
            list_init(&pass->best_top, allocator);
            list_t<uint32_t> *uints[16] = {&pass->forward_cost, &pass->backward_cost, &pass->line_of, &pass->chain, &pass->separations, &pass->channel_pairs, &pass->variable_of, &pass->roots,
                                           &pass->members_of, &pass->rank, &pass->order, &pass->place, &pass->part_of, &pass->members, &pass->stack, &pass->low_link};
            for (uint32_t at = 0; at < 16; at++)
            {
                list_init(uints[at], allocator);
            }
            list_init(&pass->visit, allocator);
            list_t<float64_t> *floats[6] = {&pass->positions, &pass->lows, &pass->highs, &pass->earliest, &pass->plain_lows, &pass->plain_highs};
            for (uint32_t at = 0; at < 6; at++)
            {
                list_init(floats[at], allocator);
            }
        }

        static void _pass_free(_pass_t *pass)
        {
            map_free(&pass->shapes);
            map_free(&pass->forced_at);
            list_free(&pass->shape_points);
            list_free(&pass->forced);
            list_free(&pass->parting);
            list_free(&pass->parting_connectors);
            list_free(&pass->moves);
            list_free(&pass->move_segments);
            list_free(&pass->movers);
            list_free(&pass->mover_of);
            list_free(&pass->pair_roots);
            list_free(&pass->priced);
            list_free(&pass->price_memo);
            list_free(&pass->price_known);
            list_free(&pass->covered);
            list_free(&pass->covered_connectors);
            list_free(&pass->way_pieces[0]);
            list_free(&pass->way_pieces[1]);
            list_free(&pass->frame);
            list_free(&pass->held);
            list_free(&pass->assignment);
            list_free(&pass->channel);
            list_free(&pass->prices);
            list_free(&pass->variables);
            list_free(&pass->constraints);
            list_free(&pass->edges);
            list_free(&pass->reverse);
            list_free(&pass->on_stack);
            list_free(&pass->placed);
            list_free(&pass->linked);
            list_free(&pass->below_state);
            list_free(&pass->below_cost);
            list_free(&pass->element_of);
            list_free(&pass->element_side);
            list_free(&pass->corner_blocks);
            list_free(&pass->element_order);
            list_free(&pass->element_triples);
            list_free(&pass->triples);
            list_free(&pass->best);
            list_free(&pass->best_top);
            list_t<uint32_t> *uints[16] = {&pass->forward_cost, &pass->backward_cost, &pass->line_of, &pass->chain, &pass->separations, &pass->channel_pairs, &pass->variable_of, &pass->roots,
                                           &pass->members_of, &pass->rank, &pass->order, &pass->place, &pass->part_of, &pass->members, &pass->stack, &pass->low_link};
            for (uint32_t at = 0; at < 16; at++)
            {
                list_free(uints[at]);
            }
            list_free(&pass->visit);
            list_t<float64_t> *floats[6] = {&pass->positions, &pass->lows, &pass->highs, &pass->earliest, &pass->plain_lows, &pass->plain_highs};
            for (uint32_t at = 0; at < 6; at++)
            {
                list_free(floats[at]);
            }
        }

        static void _solve_dirty(_pass_t *pass)
        {
            _index_t *index = pass->index;
            for (uint32_t at = 0; at < index->positions.length && !_pass_refused(pass); at++) // a refusal ends the pass
            {
                _line_t *line = &index->lines.data[index->slots.data[at]];
                if (line->dirty)
                {
                    _solve_line(pass, line);
                }
            }
        }

        // Every line down a route's path stands on, marked to be solved again.
        static void _route_lines(_index_t *downs, const _routed_t &routed)
        {
            for (uint32_t index = 0; index + 1 < routed.path.length; index++)
            {
                route_point_t a = routed.path.data[index];
                route_point_t b = routed.path.data[index + 1];
                _line_t *line = a.x == b.x && a.y != b.y ? _index_line(downs, a.x) : nullptr;
                if (line)
                {
                    line->dirty = true;
                }
            }
        }

        // A route's mover lines, marked to be solved again: the lines down whose raw segment turns, at either end, into a
        // segment across that a move of it would lengthen past a corner an obstacle's grown edge ends at - the only lines
        // where a move of this route is priced (_parting_choose).
        static void _mover_lines(_router_t *state, const _build_t *build, const _routed_t &routed)
        {
            const list_t<route_point_t> &raw = routed.raw;
            for (uint32_t segment = 0; segment + 1 < raw.length; segment++)
            {
                route_point_t d0 = raw.data[segment];
                route_point_t d1 = raw.data[segment + 1];
                if (d0.x != d1.x || d0.y == d1.y)
                {
                    continue;
                }
                bool mover = false;
                for (uint32_t end = 0; end < 2 && !mover; end++)
                {
                    if (end ? segment + 2 >= raw.length : segment == 0)
                    {
                        continue;
                    }
                    uint32_t across = end ? segment + 1 : segment - 1;
                    route_point_t c0 = raw.data[across];
                    route_point_t c1 = raw.data[across + 1];
                    if (c0.y != c1.y || c0.x == c1.x)
                    {
                        continue;
                    }
                    float64_t far = c0.x == d0.x ? c1.x : c0.x;
                    bool above = false;
                    bool below = false;
                    _corner_edges(build, d0.x, c0.y, far > d0.x ? -1 : 1, &above, &below);
                    mover = above || below;
                }
                _line_t *line = mover ? _index_line(&state->downs, d0.x) : nullptr;
                if (line)
                {
                    line->dirty = true;
                }
            }
        }

        // The hops a route makes with every route on the final lines - but those in `changed` with a
        // lower id, which make the pair's themselves.
        static void _hops_of(const _router_t *state, const _routed_t &routed, const map_t<uint64_t, bool> &changed, list_t<_hop_t> *hops)
        {
            const list_t<route_point_t> &points = routed.route;
            uint64_t id = routed.input.id;
            for (uint32_t at = 0; at + 1 < points.length; at++)
            {
                route_point_t a = points.data[at];
                route_point_t b = points.data[at + 1];
                bool down = a.x == b.x && a.y != b.y;
                bool across = a.y == b.y && a.x != b.x;
                if (!down && !across)
                {
                    continue;
                }
                float64_t position = down ? a.x : a.y;
                float64_t low = down ? minimum(a.y, b.y) : minimum(a.x, b.x);
                float64_t high = down ? maximum(a.y, b.y) : maximum(a.x, b.x);
                // hops: the other axis's lines strictly inside its extent
                const _index_t *other = down ? &state->final_acrosses : &state->final_downs;
                for (uint32_t line_at = _index_at(other, low); line_at < other->positions.length && other->positions.data[line_at] < high; line_at++)
                {
                    const _line_t *line = &other->lines.data[other->slots.data[line_at]];
                    if (line->position <= low)
                    {
                        continue;
                    }
                    for (uint32_t m = 0; m < line->members.length; m++)
                    {
                        const _member_t &member = line->members.data[m];
                        if (member.connector == id || member.net == routed.net || !(member.low < position && position < member.high))
                        {
                            continue;
                        }
                        if (member.connector < id && map_has(&changed, member.connector))
                        {
                            continue; // that one makes this pair's marks
                        }
                        if (down)
                        {
                            list_push(hops, _hop_t{position, line->position, member.connector, id});
                        }
                        else
                        {
                            list_push(hops, _hop_t{line->position, position, id, member.connector});
                        }
                    }
                }
            }
        }

        // The places on a route's segments that may hold a dot - every one stands at the end of a
        // segment of one net that another of its net covers: its own segments' ends, and the ends of
        // its net's segments inside them of routes not `changed` (a changed route offers its own). Its
        // net as the line holds it - the route's own member's: a route gone, or of a net renamed by its
        // least connector leaving, is asked before its old segments leave the lines, under the name its
        // partners still had there.
        static void _dot_places(const _router_t *state, const _routed_t &routed, const list_t<route_point_t> &points, const map_t<uint64_t, bool> &changed, list_t<route_point_t> *places)
        {
            for (uint32_t at = 0; at + 1 < points.length; at++)
            {
                route_point_t a = points.data[at];
                route_point_t b = points.data[at + 1];
                bool down = a.x == b.x && a.y != b.y;
                bool across = a.y == b.y && a.x != b.x;
                if (!down && !across)
                {
                    continue;
                }
                float64_t position = down ? a.x : a.y;
                float64_t low = down ? minimum(a.y, b.y) : minimum(a.x, b.x);
                float64_t high = down ? maximum(a.y, b.y) : maximum(a.x, b.x);
                const _line_t *line = _index_line(down ? &state->final_downs : &state->final_acrosses, position);
                const _member_t *own = nullptr;
                for (uint32_t m = 0; line && m < line->members.length && !own; m++)
                {
                    if (line->members.data[m].connector == routed.input.id && line->members.data[m].index == at)
                    {
                        own = &line->members.data[m];
                    }
                }
                if (!own)
                {
                    continue;
                }
                bool shared = false;
                for (uint32_t m = 0; m < line->members.length; m++)
                {
                    const _member_t &member = line->members.data[m];
                    if (member.net != own->net || member.connector == routed.input.id || !(member.low <= high && member.high >= low))
                    {
                        continue;
                    }
                    shared = true;
                    if (map_has(&changed, member.connector))
                    {
                        continue; // it offers its own
                    }
                    float64_t ends[2] = {member.low, member.high};
                    for (uint32_t end = 0; end < 2; end++)
                    {
                        if (ends[end] >= low && ends[end] <= high)
                        {
                            list_push(places, down ? route_point_t{position, ends[end]} : route_point_t{ends[end], position});
                        }
                    }
                }
                if (shared)
                {
                    list_push(places, down ? route_point_t{position, low} : route_point_t{low, position});
                    list_push(places, down ? route_point_t{position, high} : route_point_t{high, position});
                }
            }
        }

        // Whether two routes of one net on one line part at `site`, an end of their stretch there,
        // walking out of it along `w`.
        static bool _parting(const _routed_t &a, uint32_t index_a, const _routed_t &b, uint32_t index_b, route_point_t site, uint32_t w)
        {
            _shape_t ra = {a.route.data, a.route.length, _FREE, _FREE};
            _shape_t rb = {b.route.data, b.route.length, _FREE, _FREE};
            _continuation_t ca = _continuation(ra, index_a, _direction_of(ra.points[index_a], ra.points[index_a + 1]) == w, site, w);
            _continuation_t cb = _continuation(rb, index_b, _direction_of(rb.points[index_b], rb.points[index_b + 1]) == w, site, w);
            if (ca.going == _going_t::end || cb.going == _going_t::end)
            {
                return false; // a route's own end: a port or a joint, drawn as itself
            }
            return !(ca.going == cb.going && ca.direction == cb.direction); // else going on together
        }

        // A place's dot: the least connector of the pairs of one net on a line through it that part
        // there, or 0 for none. A place is an end of the pair's stretch only where one of the two ends
        // there, so each member ending at it is paired with each covering it.
        static uint64_t _dot_at(const _router_t *state, list_t<_routed_t> *routes, route_point_t site)
        {
            uint64_t least = 0;
            for (uint32_t axis = 0; axis < 2; axis++)
            {
                bool down = axis == 0;
                const _line_t *line = _index_line(down ? &state->final_downs : &state->final_acrosses, down ? site.x : site.y);
                float64_t at = down ? site.y : site.x;
                for (uint32_t i = 0; line && i < line->members.length; i++)
                {
                    const _member_t &a = line->members.data[i];
                    if (a.low != at && a.high != at)
                    {
                        continue;
                    }
                    for (uint32_t j = 0; j < line->members.length; j++)
                    {
                        const _member_t &b = line->members.data[j];
                        if (b.net != a.net || b.connector == a.connector || !(b.low <= at && at <= b.high) || !_overlap(a.low, a.high, b.low, b.high))
                        {
                            continue;
                        }
                        uint64_t named = minimum(a.connector, b.connector);
                        if (least && least <= named)
                        {
                            continue; // a lesser one names the place already
                        }
                        uint32_t w = down ? (at == a.high ? _SOUTH : _NORTH) : (at == a.high ? _EAST : _WEST);
                        const _routed_t *ra = _routed_at(routes, a.connector);
                        const _routed_t *rb = _routed_at(routes, b.connector);
                        if (_parting(*ra, a.index, *rb, b.index, site, w))
                        {
                            least = named;
                        }
                    }
                }
            }
            return least;
        }

        // ---- route() ------------------------------------------------------------------------

        static int _point_order(const void *first, const void *second)
        {
            const route_point_t *a = (const route_point_t *)first;
            const route_point_t *b = (const route_point_t *)second;
            if (a->x != b->x)
            {
                return a->x < b->x ? -1 : 1;
            }
            return a->y < b->y ? -1 : (a->y > b->y ? 1 : 0);
        }

        static bool _connector_before(const void *context, uint32_t first, uint32_t second)
        {
            const route_connector_t *connectors = (const route_connector_t *)context;
            return connectors[first].id < connectors[second].id;
        }

        static bool _obstacle_before(const void *context, uint32_t first, uint32_t second)
        {
            const route_obstacle_t *obstacles = (const route_obstacle_t *)context;
            return obstacles[first].id < obstacles[second].id;
        }

        template <typename T>
        static void _merge_sorted(allocator_t *allocator, list_t<T> *kept, list_t<T> *added, int (*order)(const void *, const void *))
        {
            if (added->length > 1)
            {
                qsort(added->data, added->length, sizeof(T), order);
            }
            if (!added->length)
            {
                return;
            }
            list_t<T> merged = {};
            list_init(&merged, allocator, kept->length + added->length);
            uint32_t a = 0;
            uint32_t b = 0;
            while (a < kept->length || b < added->length)
            {
                if (b >= added->length || (a < kept->length && order(&kept->data[a], &added->data[b]) <= 0))
                {
                    list_push(&merged, kept->data[a++]);
                }
                else
                {
                    list_push(&merged, added->data[b++]);
                }
            }
            list_free(kept);
            *kept = merged;
        }

        // The input's obstacles in id order, the first of an id kept. **A room refused**, false: `out`
        // may be short, and the latch its allocator is says so.
        static bool _input_obstacles(allocator_t *allocator, const route_obstacle_t *obstacles, uint32_t count, list_t<route_obstacle_t> *out)
        {
            list_init(out, allocator, count);
            uint32_t *order = allocate_array<uint32_t>(allocator, count ? count : 1);
            if (!order)
            {
                return false;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                order[index] = index;
            }
            if (!_sort(allocator, order, count, obstacles, _obstacle_before))
            {
                free(allocator, order, sizeof(uint32_t) * (count ? count : 1));
                return false;
            }
            bool whole = true;
            for (uint32_t index = 0; index < count; index++)
            {
                const route_obstacle_t &obstacle = obstacles[order[index]];
                if (out->length && out->data[out->length - 1].id == obstacle.id)
                {
                    continue;
                }
                whole = whole && list_push(out, obstacle);
            }
            free(allocator, order, sizeof(uint32_t) * (count ? count : 1));
            return whole;
        }

        // The connectors' places in id order, an array of `count` (at least one) the caller gives back. Null when a
        // room was refused.
        static uint32_t *_input_order(allocator_t *allocator, const route_connector_t *connectors, uint32_t count)
        {
            uint32_t *order = allocate_array<uint32_t>(allocator, count ? count : 1);
            if (!order)
            {
                return nullptr;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                order[index] = index;
            }
            if (!_sort(allocator, order, count, connectors, _connector_before))
            {
                free(allocator, order, sizeof(uint32_t) * (count ? count : 1));
                return nullptr;
            }
            return order;
        }

        static bool _run_before(const void *context, uint32_t first, uint32_t second)
        {
            const route_run_t *runs = (const route_run_t *)context;
            return runs[first].id < runs[second].id;
        }

        // A run the person drew as the router holds it: never searched, its ends free at its first and last
        // points - a run has no lead - and its points, -0.0 taken as +0.0, its raw route and its path.
        static void _run_made(_routed_t *routed, const route_run_t &run)
        {
            routed->owned = true;
            routed->found = run.count >= 2;
            routed->cost = 0;
            route_point_t first = run.count ? route_point_t{_plus_zero(run.points[0].x), _plus_zero(run.points[0].y)} : route_point_t{};
            route_point_t last = run.count ? route_point_t{_plus_zero(run.points[run.count - 1].x), _plus_zero(run.points[run.count - 1].y)} : first;
            routed->input.id = run.id;
            routed->input.from = {run.from, 0, first.x, first.y, side_t::automatic};
            routed->input.to = {run.to, 0, last.x, last.y, side_t::automatic};
            routed->start = first;
            routed->goal = last;
            list_clear(&routed->raw);
            list_clear(&routed->path);
            for (uint32_t at = 0; at < run.count; at++)
            {
                route_point_t point = {_plus_zero(run.points[at].x), _plus_zero(run.points[at].y)};
                _push_point(&routed->raw, 0, point);
                _push_point(&routed->path, 0, point);
            }
        }

        // Whether a run kept is the run handed over: its ends and its points.
        static bool _run_same(const _routed_t &old, const _routed_t &made)
        {
            return old.owned && old.input.from.id == made.input.from.id && old.input.to.id == made.input.to.id && old.raw.length == made.raw.length &&
                   (!old.raw.length || memcmp(old.raw.data, made.raw.data, sizeof(route_point_t) * old.raw.length) == 0);
        }

        // What changed since the last route: each obstacle moved, come or gone, as it stood and stands.
        static void _changed_obstacles(const _router_t *state, const list_t<route_obstacle_t> &next, const router_options_t &options, list_t<_rect_t> *changed)
        {
            uint32_t old_at = 0;
            uint32_t new_at = 0;
            while (old_at < state->obstacles.length || new_at < next.length)
            {
                const route_obstacle_t *was = old_at < state->obstacles.length ? &state->obstacles.data[old_at] : nullptr;
                const route_obstacle_t *now = new_at < next.length ? &next.data[new_at] : nullptr;
                if (was && (!now || was->id < now->id))
                {
                    list_push(changed, _grown(*was, options));
                    old_at++;
                }
                else if (now && (!was || now->id < was->id))
                {
                    list_push(changed, _grown(*now, options));
                    new_at++;
                }
                else
                {
                    if (!_same_obstacle(*was, *now))
                    {
                        list_push(changed, _grown(*was, options));
                        list_push(changed, _grown(*now, options));
                    }
                    old_at++;
                    new_at++;
                }
            }
        }

        // **Whether a connector is searched again** - one test for route() and route_searches(): new,
        // an end moved, or a changed obstacle meeting the region its last round watched. The nudging's walk
        // reads a route's walls at reach 0 along its pieces, which touch its path and so
        // meet that region, and its leads, which it reads as pinned and never for their walls: a lead moves
        // only with its end, or with its owner's grown edge, on which its far point - the region's own end -
        // stands, so the region from far point to far point watches all the walk reads of a route.
        static bool _again(const _routed_t *old, const route_connector_t &connector, const list_t<_rect_t> &changed)
        {
            bool again = !old || old->owned || !_same_end(old->input.from, connector.from) || !_same_end(old->input.to, connector.to);
            for (uint32_t at = 0; at < changed.length && !again; at++)
            {
                again = _meets(changed.data[at], old->start, old->goal, old->cost);
            }
            return again;
        }

        // **One call's own**: every list, map and array a route() makes that lives past one step, in
        // one place, so a refused call gives back exactly what it had.
        struct _route_call_t
        {
            list_t<route_obstacle_t> next_obstacles;
            uint32_t *connector_order; // of `order_count` (at least one), until the build-up's end
            uint32_t *run_order;       // of `run_order_count` (at least one)
            uint32_t order_count;
            uint32_t run_order_count;
            list_t<_rect_t> changed;
            _build_t build;
            list_t<_routed_t> next; // the call's routes, kept and made, in id order
            list_t<_routed_t> gone; // the router's routes no longer kept: until their segments leave the indexes
            map_t<uint64_t, bool> renewed;
            list_t<uint64_t> nets;
            _update_t update;
            _update_t cross_update;
            _update_t apart_update;
            list_t<_change_t> end_changes;
            list_t<_change_t> stand_down_changes;
            list_t<_change_t> stand_across_changes;
            map_t<uint64_t, bool> kept_across;
            map_t<uint64_t, bool> moved;
            map_t<uint64_t, bool> unmarked;
            list_t<_routed_t> old_middles; // the middles the passes replaced, until their segments leave the indexes
            list_t<_routed_t> old_routes;  // and the routes
            list_t<route_point_t> places;
        };

        static void _update_free(_update_t *update)
        {
            list_free(&update->changes);
            list_free(&update->touched);
            list_free(&update->members);
            list_free(&update->positions);
        }

        // **A refused call**: everything the call had, given back. `moved` says whether the router had
        // begun to change - the indexes, the marks - when the refusal was met:
        // - **not yet**: the routes this call made are freed, and the router is as it was. `next` and `gone` then hold
        //   only struct copies of the router's own routes besides those, and `state->connectors` still owns those.
        // - **begun**: every route is in exactly one of `next` and `gone` (their rooms were had before any moved, so no
        //   push left one out), and those two own every list; `state->connectors` is a stale view of them, cleared
        //   without a free. The old middles and routes the passes replaced are in `old_middles` and `old_routes`. All
        //   of it is freed and the router is emptied, so the next call routes from nothing.
        // Never between the two. Either way the statistics say refused and nothing else, and the answer is false.
        static bool _route_refused(_router_t *state, _route_call_t *call, bool moved)
        {
            for (uint32_t index = 0; index < call->next.length; index++)
            {
                if (moved || call->next.data[index].made)
                {
                    _routed_free(&call->next.data[index]);
                }
            }
            for (uint32_t index = 0; moved && index < call->gone.length; index++)
            {
                _routed_free(&call->gone.data[index]);
            }
            for (uint32_t index = 0; index < call->old_middles.length; index++)
            {
                list_free(&call->old_middles.data[index].middle);
            }
            for (uint32_t index = 0; index < call->old_routes.length; index++)
            {
                list_free(&call->old_routes.data[index].route);
            }
            allocator_t *allocator = &state->latch.rooms;
            free(allocator, call->connector_order, sizeof(uint32_t) * call->order_count);
            free(allocator, call->run_order, sizeof(uint32_t) * call->run_order_count);
            list_free(&call->next_obstacles);
            list_free(&call->changed);
            _build_end(&call->build);
            list_free(&call->next);
            list_free(&call->gone);
            map_free(&call->renewed);
            list_free(&call->nets);
            _update_free(&call->update);
            _update_free(&call->cross_update);
            _update_free(&call->apart_update);
            list_free(&call->end_changes);
            list_free(&call->stand_down_changes);
            list_free(&call->stand_across_changes);
            map_free(&call->kept_across);
            map_free(&call->moved);
            map_free(&call->unmarked);
            list_free(&call->old_middles);
            list_free(&call->old_routes);
            list_free(&call->places);
            if (moved)
            {
                list_clear(&state->connectors); // a stale view of `next` and `gone`, freed above
                _router_reset(state);
                state->routed = false;
            }
            state->statistics = {};
            state->statistics.refused = true;
            state->statistics.channel_too_large = state->latch.channel_too_large;
            return false;
        }

        bool route(router_t *router, const route_obstacle_t *obstacles, uint32_t obstacle_count, const route_connector_t *connectors, uint32_t connector_count, const router_options_t &given)
        {
            return route(router, obstacles, obstacle_count, connectors, connector_count, nullptr, 0, given);
        }

        bool route(router_t *router, const route_obstacle_t *obstacles, uint32_t obstacle_count, const route_connector_t *connectors, uint32_t connector_count, const route_run_t *runs, uint32_t run_count,
                   const router_options_t &given)
        {
            _router_t *state = _router_state(router);
            if (!state)
            {
                router->_refused = true; // no state to hold the statistics: router_statistics says it from here
                return false;
            }
            router->_refused = false;
            _latch_t *latch = &state->latch;
            latch->refused = false; // cleared at the door: what it says is this call's
            latch->channel_too_large = false;
            allocator_t *allocator = &latch->rooms;
            router_options_t options = _resolved(given);
            // From nothing - the first call, or the options moved - the router's routes are none to this call; they are
            // given back where the call begins to change the router, so a refusal before that leaves it as it was
            bool fresh = !state->routed || !_same_options(state->options, options);
            uint32_t old_count = fresh ? 0 : state->connectors.length;
            router_statistics_t statistics = {};
            _route_call_t call = {};

            list_t<route_obstacle_t> &next_obstacles = call.next_obstacles;
            list_t<_rect_t> &changed = call.changed;
            list_init(&changed, allocator);
            call.order_count = connector_count ? connector_count : 1;
            call.run_order_count = run_count ? run_count : 1;
            call.connector_order = _input_order(allocator, connectors, connector_count);
            call.run_order = allocate_array<uint32_t>(allocator, call.run_order_count);
            if (!_input_obstacles(allocator, obstacles, obstacle_count, &next_obstacles) || !call.connector_order || !call.run_order)
            {
                return _route_refused(state, &call, false);
            }
            uint32_t *connector_order = call.connector_order;
            uint32_t *run_order = call.run_order;
            for (uint32_t index = 0; index < run_count; index++)
            {
                run_order[index] = index;
            }
            if (!_sort(allocator, run_order, run_count, runs, _run_before))
            {
                return _route_refused(state, &call, false);
            }
            if (!fresh)
            {
                _changed_obstacles(state, next_obstacles, options, &changed);
            }

            _build_t &build = call.build;
            if (!_build_begin(&build, latch, options, next_obstacles.data, next_obstacles.length) || latch->refused)
            {
                return _route_refused(state, &call, false);
            }

            // the connectors and the runs, in id order: kept as they were, or searched again - a run made
            // again, never searched. What is no longer kept is `gone` until its segments leave the indexes.
            // **Each route moves by a struct copy into one of the two**: their rooms first, so none is
            // left owned by nothing.
            list_t<_routed_t> &next = call.next;
            list_t<_routed_t> &gone = call.gone;
            list_init(&next, allocator);
            list_init(&gone, allocator);
            map_t<uint64_t, bool> &renewed = call.renewed; // the connectors the passes take afresh: searched, or of another net
            map_init(&renewed, allocator);
            if (!list_reserve(&next, connector_count + run_count) || !list_reserve(&gone, old_count))
            {
                return _route_refused(state, &call, false);
            }
            {
                list_t<float64_t> scratch_x = {};
                list_t<float64_t> scratch_y = {};
                list_init(&scratch_x, allocator);
                list_init(&scratch_y, allocator);
                uint32_t old_at = 0;
                uint32_t run_at = 0;
                for (uint32_t index = 0; (index < connector_count || run_at < run_count) && !latch->refused;)
                {
                    if (run_at < run_count && (index >= connector_count || runs[run_order[run_at]].id < connectors[connector_order[index]].id))
                    {
                        const route_run_t &run = runs[run_order[run_at++]];
                        if (next.length && next.data[next.length - 1].input.id == run.id)
                        {
                            continue; // an id twice, or a connector's
                        }
                        while (old_at < old_count && state->connectors.data[old_at].input.id < run.id)
                        {
                            list_push_reserved(&gone) = state->connectors.data[old_at++];
                        }
                        _routed_t *old = old_at < old_count && state->connectors.data[old_at].input.id == run.id ? &state->connectors.data[old_at++] : nullptr;
                        _routed_t made = {};
                        _routed_init(&made, allocator);
                        _run_made(&made, run);
                        if (old && _run_same(*old, made))
                        {
                            _routed_free(&made);
                            list_push_reserved(&next) = *old;
                            continue;
                        }
                        if (old)
                        {
                            list_push_reserved(&gone) = *old;
                        }
                        made.net = 0;
                        made.made = true;
                        list_push_reserved(&next) = made;
                        map_set(&renewed, run.id, true);
                        continue;
                    }
                    route_connector_t connector = connectors[connector_order[index++]];
                    connector.from = _taken_end(connector.from);
                    connector.to = _taken_end(connector.to);
                    if (next.length && next.data[next.length - 1].input.id == connector.id)
                    {
                        continue;
                    }
                    while (old_at < old_count && state->connectors.data[old_at].input.id < connector.id)
                    {
                        list_push_reserved(&gone) = state->connectors.data[old_at++];
                    }
                    _routed_t *old = old_at < old_count && state->connectors.data[old_at].input.id == connector.id ? &state->connectors.data[old_at++] : nullptr;
                    if (!_again(old, connector, changed))
                    {
                        _routed_t kept = *old; // its lists go with it
                        kept.input = connector;
                        list_push_reserved(&next) = kept;
                        statistics.unrouted += kept.found ? 0 : 1;
                        continue;
                    }
                    if (old)
                    {
                        list_push_reserved(&gone) = *old;
                    }
                    _routed_t routed = {};
                    routed.input = connector;
                    _routed_init(&routed, allocator);
                    _route_one(&build, &routed, &scratch_x, &scratch_y, &statistics);
                    routed.net = 0; // a fresh search: no net yet, so it is taken as of another one below
                    routed.made = true;
                    list_push_reserved(&next) = routed;
                    map_set(&renewed, connector.id, true);
                }
                while (old_at < old_count)
                {
                    list_push_reserved(&gone) = state->connectors.data[old_at++];
                }
                list_free(&scratch_x);
                list_free(&scratch_y);
            }
            free(allocator, connector_order, sizeof(uint32_t) * call.order_count);
            free(allocator, run_order, sizeof(uint32_t) * call.run_order_count);
            call.connector_order = nullptr;
            call.run_order = nullptr;
            if (latch->refused)
            {
                return _route_refused(state, &call, false); // a search's room, or a run's: the router as it was
            }

            // the nets, by shared end ids, each named by its least connector id: one each of `next`, read by its index
            list_t<uint64_t> &nets = call.nets;
            list_init(&nets, allocator);
            {
                list_t<uint32_t> parent = {};
                list_init(&parent, allocator);
                if (!list_reserve(&nets, next.length) || !list_resize(&parent, next.length))
                {
                    list_free(&parent);
                    return _route_refused(state, &call, false);
                }
                for (uint32_t index = 0; index < next.length; index++)
                {
                    parent.data[index] = index;
                }
                map_t<uint64_t, uint32_t> at_end = {};
                map_init(&at_end, allocator);
                for (uint32_t index = 0; index < next.length; index++)
                {
                    uint64_t ends[2] = {next.data[index].input.from.id, next.data[index].input.to.id};
                    for (uint32_t side = 0; side < 2; side++)
                    {
                        if (!ends[side])
                        {
                            continue;
                        }
                        const uint32_t *seen = map_get(&at_end, ends[side]);
                        if (seen)
                        {
                            _uf_union(&parent, *seen, index);
                        }
                        else
                        {
                            map_set(&at_end, ends[side], index);
                        }
                    }
                }
                map_free(&at_end);
                for (uint32_t index = 0; index < next.length; index++)
                {
                    // the root is the least index, the list in id order: the net's least id
                    list_push_reserved(&nets) = next.data[_uf_find(&parent, index)].input.id;
                }
                list_free(&parent);
            }
            if (latch->refused)
            {
                return _route_refused(state, &call, false); // an end's set in the union: the nets may be short of one
            }
            // **The router begins to change here**: a refusal from now on empties it. From nothing, the
            // routes it had are given back first - none of them is in `next` or `gone`
            if (fresh)
            {
                _router_reset(state);
            }

            // ---- the first pass: the paths' segments down
            _update_t &update = call.update;
            update.allocator = allocator;
            list_init(&update.changes, allocator);
            list_init(&update.touched, allocator);
            list_init(&update.members, allocator);
            list_init(&update.positions, allocator);
            // the routes' ends too, which no segment of another net may be swept past: as points (x, y)
            list_t<_change_t> &end_changes = call.end_changes;
            list_init(&end_changes, allocator);
            list_t<_change_t> &stand_down_changes = call.stand_down_changes; // what came to stand on the lines, or left them
            list_t<_change_t> &stand_across_changes = call.stand_across_changes;
            list_init(&stand_down_changes, allocator);
            list_init(&stand_across_changes, allocator);
            _update_t &cross_update = call.cross_update;
            cross_update.allocator = allocator;
            list_init(&cross_update.changes, allocator);
            list_init(&cross_update.touched, allocator);
            list_init(&cross_update.members, allocator);
            list_init(&cross_update.positions, allocator);
            for (uint32_t index = 0; index < gone.length; index++)
            {
                _members_out(&update, &state->downs, gone.data[index], gone.data[index].path, true, false, true);
                _ends_update(&state->ends_by_y, allocator, gone.data[index], false, false, nullptr);
                _ends_update(&state->ends_by_x, allocator, gone.data[index], true, false, &end_changes);
                _stands_update(state, allocator, gone.data[index], false, &stand_down_changes, &stand_across_changes);
            }
            for (uint32_t index = 0; index < next.length; index++)
            {
                _routed_t &routed = next.data[index];
                if (!map_has(&renewed, routed.input.id) && routed.net != nets.data[index])
                {
                    map_set(&renewed, routed.input.id, true); // of another net now: out under its old one
                    _members_out(&update, &state->downs, routed, routed.path, true, false, true);
                    _members_out(&cross_update, &state->crosses, routed, routed.path, false, false, false);
                    _ends_update(&state->ends_by_y, allocator, routed, false, false, nullptr);
                    _ends_update(&state->ends_by_x, allocator, routed, true, false, &end_changes);
                    _stands_update(state, allocator, routed, false, &stand_down_changes, &stand_across_changes);
                }
                routed.net = nets.data[index];
            }
            // the lines across: a route searched again that came back as it was - its raw route, its path and its net - keeps
            // its segments there as they stand, so no line across reads a change that is none
            map_t<uint64_t, bool> &kept_across = call.kept_across;
            map_init(&kept_across, allocator);
            {
                map_t<uint64_t, uint32_t> gone_at = {};
                map_init(&gone_at, allocator);
                for (uint32_t index = 0; index < gone.length; index++)
                {
                    map_set(&gone_at, gone.data[index].input.id, index);
                }
                for (uint32_t index = 0; index < next.length; index++)
                {
                    const _routed_t &routed = next.data[index];
                    const uint32_t *at = map_has(&renewed, routed.input.id) ? map_get(&gone_at, routed.input.id) : nullptr;
                    if (!at)
                    {
                        continue;
                    }
                    const _routed_t &was = gone.data[*at];
                    bool same = was.net == routed.net && was.raw.length == routed.raw.length && was.path.length == routed.path.length &&
                                (!routed.raw.length || memcmp(was.raw.data, routed.raw.data, sizeof(route_point_t) * routed.raw.length) == 0) &&
                                (!routed.path.length || memcmp(was.path.data, routed.path.data, sizeof(route_point_t) * routed.path.length) == 0);
                    if (same)
                    {
                        map_set(&kept_across, routed.input.id, true);
                    }
                }
                map_free(&gone_at);
            }
            for (uint32_t index = 0; index < gone.length; index++)
            {
                if (!map_has(&kept_across, gone.data[index].input.id))
                {
                    _members_out(&cross_update, &state->crosses, gone.data[index], gone.data[index].path, false, false, false);
                }
            }
            for (uint32_t index = 0; index < next.length; index++)
            {
                if (map_has(&renewed, next.data[index].input.id))
                {
                    _members_in(&update, &state->downs, next.data[index], next.data[index].path, true, false, true);
                    if (!map_has(&kept_across, next.data[index].input.id))
                    {
                        _members_in(&cross_update, &state->crosses, next.data[index], next.data[index].path, false, false, false);
                    }
                    _ends_update(&state->ends_by_y, allocator, next.data[index], false, true, nullptr);
                    _ends_update(&state->ends_by_x, allocator, next.data[index], true, true, &end_changes);
                    _stands_update(state, allocator, next.data[index], true, &stand_down_changes, &stand_across_changes);
                }
            }
            if (latch->refused)
            {
                return _route_refused(state, &call, true); // the first pass's indexes, half updated
            }
            map_t<uint64_t, bool> &moved = call.moved; // the connectors whose segments either pass moved
            map_init(&moved, allocator);
            if (!fresh) // from nothing every line is new, and so already to be solved
            {
                float64_t reach = _index_reach(&state->downs);
                for (uint32_t at = 0; at < update.changes.length; at++)
                {
                    _dirty_near(&state->downs, reach, update.changes.data[at].position, update.changes.data[at].low, update.changes.data[at].high);
                }
                for (uint32_t at = 0; at < changed.length; at++)
                {
                    _dirty_by(&state->downs, reach, true, changed.data[at]);
                }
                for (uint32_t at = 0; at < end_changes.length; at++)
                {
                    _dirty_point(&state->downs, reach, end_changes.data[at].position, end_changes.data[at].low);
                }
                for (uint32_t at = 0; at < stand_down_changes.length; at++)
                {
                    _dirty_stand(&state->downs, stand_down_changes.data[at].position, stand_down_changes.data[at].low, stand_down_changes.data[at].high);
                }
                // one hop: the first pass's walk reads the forced room of its stretches' segments down,
                // each from what is on that segment's own line, so a line that changed changes the price on every line of
                // each route with a member on it - those lines are solved again too, the hop taken once
                map_t<uint64_t, bool> hopped = {};
                map_init(&hopped, allocator);
                list_t<uint64_t> hop_routes = {};
                list_init(&hop_routes, allocator);
                for (uint32_t at = 0; at < state->downs.positions.length; at++)
                {
                    const _line_t *line = &state->downs.lines.data[state->downs.slots.data[at]];
                    for (uint32_t m = 0; line->dirty && m < line->members.length; m++)
                    {
                        if (!map_has(&hopped, line->members.data[m].connector))
                        {
                            map_set(&hopped, line->members.data[m].connector, true);
                            list_push(&hop_routes, line->members.data[m].connector);
                        }
                    }
                }
                for (uint32_t at = 0; at < hop_routes.length; at++)
                {
                    const _routed_t *routed = _routed_at(&next, hop_routes.data[at]);
                    if (routed)
                    {
                        _route_lines(&state->downs, *routed);
                    }
                }
                // and across the passes: the first pass's walk reads walls at reach 0 on its
                // pieces across, an obstacle's grown edge on their line, so where an obstacle moved, came or went each route
                // with a segment across touching its top or bottom edge changes the price on every line it has down; and its
                // moves' prices read the lines across they lengthen segments into - a stretch or a kiss there - so a line
                // across that took or lost a segment, or whose edges an obstacle moved, changes the price on the mover lines of
                // each route with a segment across on it: the lines down whose segment turns into a segment across at a corner
                // an obstacle's grown edge ends at, where alone a move is priced. Every line a move's walks read has that route on it
                list_clear(&hop_routes);
                map_clear(&hopped);
                for (uint32_t at = 0; at < changed.length; at++)
                {
                    _dirty_edge(&state->crosses, changed.data[at], &hopped, &hop_routes);
                }
                for (uint32_t at = 0; at < hop_routes.length; at++)
                {
                    const _routed_t *routed = _routed_at(&next, hop_routes.data[at]);
                    if (routed)
                    {
                        _route_lines(&state->downs, *routed);
                    }
                }
                list_clear(&hop_routes);
                map_clear(&hopped);
                for (uint32_t at = 0; at < state->crosses.positions.length; at++)
                {
                    const _line_t *line = &state->crosses.lines.data[state->crosses.slots.data[at]];
                    for (uint32_t m = 0; line->dirty && m < line->members.length; m++)
                    {
                        if (!map_has(&hopped, line->members.data[m].connector))
                        {
                            map_set(&hopped, line->members.data[m].connector, true);
                            list_push(&hop_routes, line->members.data[m].connector);
                        }
                    }
                }
                for (uint32_t at = 0; at < hop_routes.length; at++)
                {
                    const _routed_t *routed = _routed_at(&next, hop_routes.data[at]);
                    _mover_lines(state, &build, *routed);
                }
                list_free(&hop_routes);
                map_free(&hopped);
            }
            // the lines across are no pass's to solve: read, their marks spent
            for (uint32_t at = 0; at < state->crosses.positions.length; at++)
            {
                state->crosses.lines.data[state->crosses.slots.data[at]].dirty = false;
            }
            map_free(&kept_across);
            list_free(&cross_update.changes);
            list_free(&cross_update.touched);
            list_free(&cross_update.members);
            list_free(&cross_update.positions);
            if (latch->refused)
            {
                return _route_refused(state, &call, true); // the lines to solve, short of some
            }
            {
                _pass_t pass = {};
                _pass_init(&pass, allocator, &build, &next, true, options.spacing, &state->downs, nullptr, &state->ends_by_y, &state->stands_down, &state->crosses, &moved, &statistics);
                _solve_dirty(&pass);
                _pass_free(&pass);
            }
            // the paths the first pass changed: renewed, or moved by it. A middle replaced goes to `old_middles`, which
            // owns it from then on: its room first, one for each of `next` at most
            list_t<_routed_t> &old_middles = call.old_middles; // their middles as they were, to leave the second pass's indexes
            list_init(&old_middles, allocator);
            if (latch->refused || !list_reserve(&old_middles, next.length))
            {
                return _route_refused(state, &call, true); // the first pass, solved short
            }
            for (uint32_t index = 0; index < next.length && !latch->refused; index++)
            {
                _routed_t &routed = next.data[index];
                if (!map_has(&renewed, routed.input.id) && !map_has(&moved, routed.input.id))
                {
                    continue;
                }
                map_set(&moved, routed.input.id, true);
                _routed_t was = {};
                was.input = routed.input;
                was.net = routed.net;
                was.head_jog = routed.head_jog;
                was.tail_jog = routed.tail_jog;
                was.middle = routed.middle; // its list goes, a fresh one comes
                list_push_reserved(&old_middles) = was;
                list_init(&routed.middle, allocator);
                if (!_apply(&state->downs, routed.path, routed.input.id, true, &routed.middle))
                {
                    break; // no middle to read: the boundary below ends the call
                }
                // where the pass moved an end off its far point, the jog to it is the middle's own
                // segment, pinned: the second pass parts what runs on it, as any other
                routed.head_jog = false;
                routed.tail_jog = false;
                // **Each end asked of both lists before either is read**: an empty path - a connector the
                // search found no route for, past its cap or with no way (diagram_route_runs and the routing cases beside
                // it reach one) - has no end to jog to. `_apply` makes the middle the path's length, so today an empty
                // middle comes only with an empty path; the ends ask both all the same, so no later change to the middle
                // reads before its block.
                if (!routed.path.length || !routed.middle.length)
                {
                    continue;
                }
                if (routed.middle.data[0].x != routed.path.data[0].x || routed.middle.data[0].y != routed.path.data[0].y)
                {
                    if (!list_insert(&routed.middle, 0, routed.path.data[0]))
                    {
                        break;
                    }
                    routed.head_jog = true;
                }
                route_point_t path_end = routed.path.data[routed.path.length - 1];
                route_point_t middle_end = routed.middle.data[routed.middle.length - 1];
                if (middle_end.x != path_end.x || middle_end.y != path_end.y)
                {
                    list_push(&routed.middle, path_end);
                    routed.tail_jog = true;
                }
            }

            if (latch->refused)
            {
                return _route_refused(state, &call, true); // a middle, or its jog
            }
            // ---- the second pass: the first's paths' segments across, kept apart from its segments down
            list_clear(&update.changes);
            list_clear(&update.touched);
            _update_t &apart_update = call.apart_update;
            apart_update.allocator = allocator;
            list_init(&apart_update.changes, allocator);
            list_init(&apart_update.touched, allocator);
            list_init(&apart_update.members, allocator);
            list_init(&apart_update.positions, allocator);
            for (uint32_t index = 0; index < gone.length; index++)
            {
                _members_out(&update, &state->acrosses, gone.data[index], gone.data[index].middle, false, true, true);
                _members_out(&apart_update, &state->apart, gone.data[index], gone.data[index].middle, true, true, true);
            }
            for (uint32_t index = 0; index < old_middles.length; index++)
            {
                _members_out(&update, &state->acrosses, old_middles.data[index], old_middles.data[index].middle, false, true, true);
                _members_out(&apart_update, &state->apart, old_middles.data[index], old_middles.data[index].middle, true, true, true);
            }
            for (uint32_t index = 0; index < next.length; index++)
            {
                if (map_has(&moved, next.data[index].input.id))
                {
                    _members_in(&update, &state->acrosses, next.data[index], next.data[index].middle, false, true, true);
                    _members_in(&apart_update, &state->apart, next.data[index], next.data[index].middle, true, true, true);
                }
            }
            if (!fresh)
            {
                float64_t reach = _index_reach(&state->acrosses);
                for (uint32_t at = 0; at < update.changes.length; at++)
                {
                    _dirty_near(&state->acrosses, reach, update.changes.data[at].position, update.changes.data[at].low, update.changes.data[at].high);
                }
                for (uint32_t at = 0; at < changed.length; at++)
                {
                    _dirty_by(&state->acrosses, reach, false, changed.data[at]);
                }
                for (uint32_t at = 0; at < end_changes.length; at++)
                {
                    _dirty_point(&state->acrosses, reach, end_changes.data[at].low, end_changes.data[at].position);
                }
                for (uint32_t at = 0; at < stand_across_changes.length; at++)
                {
                    _dirty_stand(&state->acrosses, stand_across_changes.data[at].position, stand_across_changes.data[at].low, stand_across_changes.data[at].high);
                }
                // a line of the segments down that took or lost one: the segments across at the ends
                // of every segment down on it read their walls from it - each line once
                _unique_sorted(&apart_update.touched);
                for (uint32_t at = 0; at < apart_update.touched.length; at++)
                {
                    const _line_t *line = _index_line(&state->apart, apart_update.touched.data[at]);
                    for (uint32_t m = 0; line && m < line->members.length; m++)
                    {
                        const _member_t &member = line->members.data[m];
                        const _routed_t *routed = _routed_at(&next, member.connector);
                        float64_t ends[2] = {member.low, member.high};
                        for (uint32_t side = 0; side < 2; side++)
                        {
                            uint32_t across = _member_across(&next, member, ends[side]);
                            if (across == _NONE)
                            {
                                continue;
                            }
                            _line_t *across_line = _index_line(&state->acrosses, routed->middle.data[across].y);
                            if (across_line)
                            {
                                across_line->dirty = true;
                            }
                        }
                    }
                }
                // the hop in the second pass too: its walk reads a stretch's other lines across,
                // their walls and what stands on them, so a line that changed changes the price on every line across of each
                // route with a member on it - the hop taken once
                map_t<uint64_t, bool> hopped = {};
                map_init(&hopped, allocator);
                list_t<uint64_t> hop_routes = {};
                list_init(&hop_routes, allocator);
                for (uint32_t at = 0; at < state->acrosses.positions.length; at++)
                {
                    const _line_t *line = &state->acrosses.lines.data[state->acrosses.slots.data[at]];
                    for (uint32_t m = 0; line->dirty && m < line->members.length; m++)
                    {
                        if (!map_has(&hopped, line->members.data[m].connector))
                        {
                            map_set(&hopped, line->members.data[m].connector, true);
                            list_push(&hop_routes, line->members.data[m].connector);
                        }
                    }
                }
                for (uint32_t at = 0; at < hop_routes.length; at++)
                {
                    const _routed_t *routed = _routed_at(&next, hop_routes.data[at]);
                    for (uint32_t index = 0; routed && index + 1 < routed->middle.length; index++)
                    {
                        route_point_t a = routed->middle.data[index];
                        route_point_t b = routed->middle.data[index + 1];
                        _line_t *line = a.y == b.y && a.x != b.x ? _index_line(&state->acrosses, a.y) : nullptr;
                        if (line)
                        {
                            line->dirty = true;
                        }
                    }
                }
                list_free(&hop_routes);
                map_free(&hopped);
            }
            if (latch->refused)
            {
                return _route_refused(state, &call, true); // the second pass's indexes, half updated
            }
            {
                _pass_t pass = {};
                _pass_init(&pass, allocator, &build, &next, false, options.spacing, &state->acrosses, &state->apart, &state->ends_by_x, &state->stands_across, nullptr, &moved, &statistics);
                _solve_dirty(&pass);
                _pass_free(&pass);
            }

            // ---- the routes, and their marks. A route replaced goes to `old_routes`, which owns it from then on: its
            // room first
            list_t<_routed_t> &old_routes = call.old_routes;
            list_init(&old_routes, allocator);
            if (latch->refused || !list_reserve(&old_routes, next.length))
            {
                return _route_refused(state, &call, true); // the second pass, solved short
            }
            for (uint32_t index = 0; index < next.length && !latch->refused; index++)
            {
                _routed_t &routed = next.data[index];
                if (!map_has(&moved, routed.input.id))
                {
                    continue;
                }
                _routed_t was = {};
                was.input = routed.input;
                was.net = routed.net;
                was.route = routed.route;
                list_push_reserved(&old_routes) = was;
                list_init(&routed.route, allocator);
                if (!_apply(&state->acrosses, routed.middle, routed.input.id, false, &routed.moved))
                {
                    break;
                }
                _route_made(&routed);
            }
            if (latch->refused)
            {
                return _route_refused(state, &call, true); // a route made short
            }
            // the marks of every pair a changed or gone route was in go, and the changed routes' come
            map_t<uint64_t, bool> &unmarked = call.unmarked;
            map_init(&unmarked, allocator);
            for (uint32_t index = 0; index < gone.length; index++)
            {
                map_set(&unmarked, gone.data[index].input.id, true);
            }
            for (uint32_t index = 0; index < next.length; index++)
            {
                if (map_has(&moved, next.data[index].input.id))
                {
                    map_set(&unmarked, next.data[index].input.id, true);
                }
            }
            bool marks_moved = unmarked.length > 0;
            // the places a dot may stand at that a changed or gone route made with another, taken from
            // the final lines before its old segments leave them: where both of a pair changed, no route
            // left on the line holds the place the two parted at
            list_t<route_point_t> &places = call.places;
            list_init(&places, allocator);
            for (uint32_t index = 0; index < gone.length; index++)
            {
                _dot_places(state, gone.data[index], gone.data[index].route, unmarked, &places);
            }
            for (uint32_t index = 0; index < old_routes.length; index++)
            {
                _dot_places(state, old_routes.data[index], old_routes.data[index].route, unmarked, &places);
            }
            for (uint32_t index = 0; index < gone.length; index++)
            {
                _members_out(&update, &state->final_downs, gone.data[index], gone.data[index].route, true, false, false);
                _members_out(&update, &state->final_acrosses, gone.data[index], gone.data[index].route, false, false, false);
            }
            for (uint32_t index = 0; index < old_routes.length; index++)
            {
                _members_out(&update, &state->final_downs, old_routes.data[index], old_routes.data[index].route, true, false, false);
                _members_out(&update, &state->final_acrosses, old_routes.data[index], old_routes.data[index].route, false, false, false);
            }
            for (uint32_t index = 0; index < next.length; index++)
            {
                if (map_has(&moved, next.data[index].input.id))
                {
                    _members_in(&update, &state->final_downs, next.data[index], next.data[index].route, true, false, false);
                    _members_in(&update, &state->final_acrosses, next.data[index], next.data[index].route, false, false, false);
                }
            }
            if (marks_moved)
            {
                uint32_t kept = 0;
                for (uint32_t index = 0; index < state->hops.length; index++)
                {
                    const _hop_t &hop = state->hops.data[index];
                    if (!map_has(&unmarked, hop.across) && !map_has(&unmarked, hop.down))
                    {
                        state->hops.data[kept++] = hop;
                    }
                }
                state->hops.length = kept;
                list_t<_hop_t> hops = {};
                list_init(&hops, allocator);
                for (uint32_t index = 0; index < next.length; index++)
                {
                    if (next.data[index].found && map_has(&moved, next.data[index].input.id))
                    {
                        _hops_of(state, next.data[index], moved, &hops);
                    }
                }
                _merge_sorted(allocator, &state->hops, &hops, _hop_order);
                list_free(&hops);
                // the dots: every place a changed or gone route's old or new segments hold, asked again
                for (uint32_t index = 0; index < next.length; index++)
                {
                    if (map_has(&moved, next.data[index].input.id))
                    {
                        _dot_places(state, next.data[index], next.data[index].route, unmarked, &places);
                    }
                }
                if (places.length > 1)
                {
                    qsort(places.data, places.length, sizeof(route_point_t), _point_order);
                }
                {
                    list_t<_dot_t> kept_dots = {};
                    list_init(&kept_dots, allocator, state->dots.length);
                    uint32_t place = 0;
                    for (uint32_t index = 0; index < state->dots.length; index++)
                    {
                        const _dot_t &dot = state->dots.data[index];
                        route_point_t at = {dot.x, dot.y};
                        while (place < places.length && _point_order(&places.data[place], &at) < 0)
                        {
                            place++;
                        }
                        if (place < places.length && places.data[place].x == dot.x && places.data[place].y == dot.y)
                        {
                            continue; // asked again below
                        }
                        list_push(&kept_dots, dot);
                    }
                    list_t<_dot_t> asked = {};
                    list_init(&asked, allocator);
                    for (uint32_t index = 0; index < places.length; index++)
                    {
                        if (index && places.data[index].x == places.data[index - 1].x && places.data[index].y == places.data[index - 1].y)
                        {
                            continue;
                        }
                        uint64_t least = _dot_at(state, &next, places.data[index]);
                        if (least)
                        {
                            list_push(&asked, _dot_t{places.data[index].x, places.data[index].y, least});
                        }
                    }
                    list_free(&state->dots);
                    state->dots = kept_dots;
                    _merge_sorted(allocator, &state->dots, &asked, _dot_order);
                    list_free(&asked);
                }
                // the marks: the hops in their order, then the dots in theirs
                list_clear(&state->marks);
                for (uint32_t index = 0; index < state->hops.length; index++)
                {
                    const _hop_t &hop = state->hops.data[index];
                    route_mark_t mark = {route_mark_kind_t::hop, hop.across, hop.x, hop.y};
                    if (state->marks.length)
                    {
                        const route_mark_t &last = state->marks.data[state->marks.length - 1];
                        if (last.x == mark.x && last.y == mark.y && last.connector == mark.connector)
                        {
                            continue;
                        }
                    }
                    list_push(&state->marks, mark);
                }
                for (uint32_t index = 0; index < state->dots.length; index++)
                {
                    const _dot_t &dot = state->dots.data[index];
                    list_push(&state->marks, route_mark_t{route_mark_kind_t::dot, dot.least, dot.x, dot.y});
                }
            }
            if (latch->refused)
            {
                return _route_refused(state, &call, true); // the hops, the dots or the marks, short of some
            }
            list_free(&places);
            map_free(&unmarked);

            for (uint32_t index = 0; index < next.length; index++)
            {
                statistics.connectors += next.data[index].owned ? 0 : 1; // a run is no connector
                next.data[index].made = false;                           // the router's now
            }
            statistics.expansions = build.expansions;
            statistics.nudged = _index_moved(&state->downs) + _index_moved(&state->acrosses);
            _build_end(&build);
            list_free(&changed);
            list_free(&end_changes);
            list_free(&stand_down_changes);
            list_free(&stand_across_changes);
            list_free(&nets);
            map_free(&renewed);
            map_free(&moved);
            list_free(&update.changes);
            list_free(&update.touched);
            list_free(&update.members);
            list_free(&update.positions);
            list_free(&apart_update.changes);
            list_free(&apart_update.touched);
            list_free(&apart_update.members);
            list_free(&apart_update.positions);
            for (uint32_t index = 0; index < old_middles.length; index++)
            {
                list_free(&old_middles.data[index].middle);
            }
            list_free(&old_middles);
            for (uint32_t index = 0; index < old_routes.length; index++)
            {
                list_free(&old_routes.data[index].route);
            }
            list_free(&old_routes);
            for (uint32_t index = 0; index < gone.length; index++)
            {
                _routed_free(&gone.data[index]);
            }
            list_free(&gone);

            list_free(&state->obstacles);
            list_free(&state->connectors); // the records' lists went to `next` or were given back
            state->obstacles = next_obstacles;
            state->connectors = next;
            state->options = options;
            state->routed = true;
            state->statistics = statistics;
            return true;
        }

        void router_free(router_t *router)
        {
            router->_refused = false;
            if (!router->_state)
            {
                return;
            }
            _router_t *state = router->_state;
            for (uint32_t index = 0; index < state->connectors.length; index++)
            {
                _routed_free(&state->connectors.data[index]);
            }
            list_free(&state->connectors);
            list_free(&state->obstacles);
            _index_free(&state->downs);
            _index_free(&state->crosses);
            _index_free(&state->acrosses);
            _index_free(&state->apart);
            _index_free(&state->final_downs);
            _index_free(&state->final_acrosses);
            _index_free(&state->ends_by_y);
            _index_free(&state->ends_by_x);
            _index_free(&state->stands_down);
            _index_free(&state->stands_across);
            list_free(&state->hops);
            list_free(&state->dots);
            list_free(&state->marks);
            free(state->allocator, state, sizeof(_router_t));
            router->_state = nullptr;
        }

        template <typename T>
        static void _list_copy(list_t<T> *to, const list_t<T> &from, allocator_t *allocator)
        {
            list_init(to, allocator, from.length);
            for (uint32_t index = 0; index < from.length; index++)
            {
                list_push(to, from.data[index]);
            }
        }

        bool router_copy(const router_t &from, router_t *to)
        {
            router_free(to);
            to->_refused = false;
            if (!from._state)
            {
                return true;
            }
            _router_t *state = _router_state(to);
            if (!state)
            {
                to->_refused = true;
                return false;
            }
            const _router_t *source = from._state;
            // **Every list of the copy is made here, on the copy's own latch**: a route's struct copy
            // carries the source's lists, each replaced by its own before it is pushed. Refused, the copy is given
            // back, `to` empty with its allocator kept, and the answer is false.
            _latch_t *latch = &state->latch;
            latch->refused = false;
            allocator_t *allocator = &latch->rooms;
            _list_copy(&state->obstacles, source->obstacles, allocator);
            if (list_reserve(&state->connectors, source->connectors.length))
            {
                for (uint32_t index = 0; index < source->connectors.length; index++)
                {
                    const _routed_t &routed = source->connectors.data[index];
                    _routed_t copy = routed;
                    _list_copy(&copy.raw, routed.raw, allocator);
                    _list_copy(&copy.path, routed.path, allocator);
                    _list_copy(&copy.middle, routed.middle, allocator);
                    _list_copy(&copy.moved, routed.moved, allocator);
                    _list_copy(&copy.route, routed.route, allocator);
                    list_push_reserved(&state->connectors) = copy;
                }
            }
            _index_t *indexes[10] = {&state->downs, &state->crosses, &state->acrosses, &state->apart, &state->final_downs,
                                     &state->final_acrosses, &state->ends_by_y, &state->ends_by_x, &state->stands_down, &state->stands_across};
            const _index_t *sources[10] = {&source->downs, &source->crosses, &source->acrosses, &source->apart, &source->final_downs,
                                           &source->final_acrosses, &source->ends_by_y, &source->ends_by_x, &source->stands_down, &source->stands_across};
            for (uint32_t at = 0; at < 10; at++)
            {
                _index_free(indexes[at]);
                _index_copy(indexes[at], *sources[at], allocator);
            }
            list_free(&state->hops);
            list_free(&state->dots);
            list_free(&state->marks);
            _list_copy(&state->hops, source->hops, allocator);
            _list_copy(&state->dots, source->dots, allocator);
            _list_copy(&state->marks, source->marks, allocator);
            if (latch->refused)
            {
                router_free(to); // every list it holds is its own: given back whole
                to->_refused = true;
                return false;
            }
            state->routed = source->routed;
            state->options = source->options;
            state->statistics = source->statistics;
            return true;
        }

        static const _routed_t *_routed_find(const _router_t *state, uint64_t id)
        {
            return _routed_at((list_t<_routed_t> *)&state->connectors, id);
        }

        const route_point_t *routed(const router_t &router, uint64_t connector, uint32_t *count)
        {
            *count = 0;
            const _routed_t *found = router._state ? _routed_find(router._state, connector) : nullptr;
            if (!found || !found->found || !found->route.length)
            {
                return nullptr;
            }
            *count = found->route.length;
            return found->route.data;
        }

        const route_point_t *_routed_raw(const router_t &router, uint64_t connector, uint32_t *count)
        {
            *count = 0;
            const _routed_t *found = router._state ? _routed_find(router._state, connector) : nullptr;
            if (!found || !found->found || !found->raw.length)
            {
                return nullptr;
            }
            *count = found->raw.length;
            return found->raw.data;
        }

        const route_mark_t *route_marks(const router_t &router, uint32_t *count)
        {
            *count = router._state ? router._state->marks.length : 0;
            return *count ? router._state->marks.data : nullptr;
        }

        router_statistics_t router_statistics(const router_t &router)
        {
            if (router._state)
            {
                return router._state->statistics;
            }
            router_statistics_t none = {};
            none.refused = router._refused; // the state's own room refused: nothing else to say
            return none;
        }

        // For the tests alone: see _latch_t::search_refusals.
        uint64_t _router_search_refusals(const router_t &router) { return router._state ? router._state->latch.search_refusals : 0; }

        uint32_t route_searches(const router_t &router, const route_obstacle_t *obstacles, uint32_t obstacle_count, const route_connector_t *connectors, uint32_t connector_count, const router_options_t &given)
        {
            const _router_t *state = router._state;
            // its own latch: a refused room answers every connector searched - the larger answer, so a
            // view hands the call to a worker rather than routing a large one inline - and nothing is read past a block
            _latch_t latch = {};
            _latch_init(&latch, router.allocator);
            allocator_t *allocator = &latch.rooms;
            router_options_t options = _resolved(given);
            bool fresh = !state || !state->routed || !_same_options(state->options, options);
            list_t<route_obstacle_t> next_obstacles = {};
            list_t<_rect_t> changed = {};
            list_init(&changed, allocator);
            if (!fresh)
            {
                _input_obstacles(allocator, obstacles, obstacle_count, &next_obstacles);
                _changed_obstacles(state, next_obstacles, options, &changed);
            }
            // route()'s walk over the connectors in id order, the first of an id kept, against the
            // ones it holds - nothing searched
            uint32_t *connector_order = latch.refused ? nullptr : _input_order(allocator, connectors, connector_count);
            if (!connector_order)
            {
                list_free(&changed);
                list_free(&next_obstacles);
                return connector_count;
            }
            uint32_t searched = 0;
            uint32_t old_at = 0;
            bool any = false;
            uint64_t last = 0;
            for (uint32_t index = 0; index < connector_count; index++)
            {
                route_connector_t connector = connectors[connector_order[index]];
                if (any && connector.id == last)
                {
                    continue;
                }
                any = true;
                last = connector.id;
                if (fresh)
                {
                    searched++;
                    continue;
                }
                connector.from = _taken_end(connector.from);
                connector.to = _taken_end(connector.to);
                while (old_at < state->connectors.length && state->connectors.data[old_at].input.id < connector.id)
                {
                    old_at++;
                }
                const _routed_t *old = old_at < state->connectors.length && state->connectors.data[old_at].input.id == connector.id ? &state->connectors.data[old_at++] : nullptr;
                searched += _again(old, connector, changed) ? 1 : 0;
            }
            free(allocator, connector_order, sizeof(uint32_t) * (connector_count ? connector_count : 1));
            list_free(&changed);
            list_free(&next_obstacles);
            return latch.refused ? connector_count : searched;
        }

        // ---- the graph's door -----------------------------------------------------------------

        static bool _graph_end(const graph_t &graph, endpoint_t endpoint, flow_t flow, route_end_t *out)
        {
            element_t kind = element(graph, endpoint.id);
            if (kind == element_t::port)
            {
                port_description_t port = {};
                port_place_t place_at = {};
                if (!describe(graph, port_t{endpoint.id}, &port) || !place(graph, port_t{endpoint.id}, flow, &place_at))
                {
                    return false;
                }
                *out = {endpoint.id, port.node.id, place_at.x, place_at.y, place_at.side};
                return true;
            }
            if (kind == element_t::joint)
            {
                joint_description_t joint = {};
                if (!describe(graph, joint_t{endpoint.id}, &joint))
                {
                    return false;
                }
                *out = {endpoint.id, 0, joint.x, joint.y, side_t::automatic};
                return true;
            }
            return false;
        }

        // Whole or none: every push into the caller's lists asked, and the scratch on a latch of its
        // own; refused, each list given back to the length it had and false.
        bool route_input(const graph_t &graph, const router_options_t &options, list_t<route_obstacle_t> *obstacles, list_t<route_connector_t> *connectors, list_t<route_run_t> *runs,
                         list_t<route_point_t> *run_points)
        {
            uint32_t obstacles_had = obstacles ? obstacles->length : 0;
            uint32_t connectors_had = connectors ? connectors->length : 0;
            uint32_t runs_had = runs ? runs->length : 0;
            uint32_t run_points_had = run_points ? run_points->length : 0;
            bool whole = true;
            uint32_t count = 0;
            const node_description_t *nodes = node_list(graph, &count);
            for (uint32_t index = 0; index < count && obstacles && whole; index++)
            {
                const node_description_t &node = nodes[index];
                if (node.is_frame)
                {
                    continue; // a frame is no obstacle, its title strip included
                }
                whole = list_push(obstacles, route_obstacle_t{node.id, node.x, node.y, (float64_t)node.width, (float64_t)node.height}) != nullptr;
            }
            const wire_description_t *wires = wire_list(graph, &count);
            for (uint32_t index = 0; index < count && connectors && whole; index++)
            {
                const wire_description_t &wire = wires[index];
                if (wire.shape != shape_t::orthogonal)
                {
                    continue;
                }
                route_connector_t connector = {};
                connector.id = wire.id;
                if (_graph_end(graph, wire.from, options.flow, &connector.from) && _graph_end(graph, wire.to, options.flow, &connector.to))
                {
                    whole = list_push(connectors, connector) != nullptr;
                }
            }
            if (whole && runs && run_points)
            {
                // the runs, each walked once: its points its ends' places and its bends', in order
                const _graph_t *state = graph._state;
                _latch_t latch = {};
                _latch_init(&latch, state ? state->allocator : allocator_default());
                allocator_t *allocator = &latch.rooms;
                map_t<uint64_t, bool> walked = {};
                map_init(&walked, allocator);
                list_t<uint64_t> pieces = {};
                list_t<uint64_t> stops = {};
                list_t<uint32_t> firsts = {}; // each run's first point in `run_points`, which may move while it grows
                list_init(&pieces, allocator);
                list_init(&stops, allocator);
                list_init(&firsts, allocator);
                uint32_t first_run = runs->length;
                for (uint32_t index = 0; index < count && whole && !latch.refused; index++)
                {
                    run_t run = {};
                    pieces.length = 0;
                    stops.length = 0;
                    if (wires[index].shape != shape_t::straight || map_has(&walked, wires[index].id) || !_run_walk(state, wires[index].id, &pieces, &stops, &run))
                    {
                        continue;
                    }
                    for (uint32_t at = 0; at < pieces.length; at++)
                    {
                        map_set(&walked, pieces.data[at], true);
                    }
                    uint32_t first = run_points->length;
                    bool placed = true;
                    for (uint32_t at = 0; at < stops.length && placed && whole; at++)
                    {
                        route_end_t end = {};
                        placed = _graph_end(graph, endpoint_t{stops.data[at]}, options.flow, &end);
                        whole = list_push(run_points, route_point_t{end.x, end.y}) != nullptr;
                    }
                    if (!placed)
                    {
                        list_truncate(run_points, first);
                        continue;
                    }
                    // a run and its first point are read by one index below: both rooms, or neither
                    whole = whole && list_reserve_more(&firsts, 1) && list_push(runs, route_run_t{run.id, run.from.id, run.to.id, nullptr, stops.length});
                    if (whole)
                    {
                        list_push_reserved(&firsts) = first;
                    }
                }
                whole = whole && !latch.refused; // a walk's scratch, or a set of `walked`: a run missed or walked twice
                for (uint32_t at = 0; whole && at < firsts.length; at++)
                {
                    runs->data[first_run + at].points = run_points->data + firsts.data[at];
                }
                list_free(&pieces);
                list_free(&stops);
                list_free(&firsts);
                map_free(&walked);
            }
            if (!whole)
            {
                if (obstacles)
                {
                    list_truncate(obstacles, obstacles_had);
                }
                if (connectors)
                {
                    list_truncate(connectors, connectors_had);
                }
                if (runs)
                {
                    list_truncate(runs, runs_had);
                }
                if (run_points)
                {
                    list_truncate(run_points, run_points_had);
                }
            }
            return whole;
        }

        // Its input on the router's own allocator, then route(). **Its input refused**, false with the
        // router as it was and its statistics saying refused.
        bool route(router_t *router, const graph_t &graph, const router_options_t &options)
        {
            allocator_t *allocator = router->allocator ? router->allocator : allocator_default();
            list_t<route_obstacle_t> obstacles = {};
            list_t<route_connector_t> connectors = {};
            list_t<route_run_t> runs = {};
            list_t<route_point_t> run_points = {};
            list_init(&obstacles, allocator);
            list_init(&connectors, allocator);
            list_init(&runs, allocator);
            list_init(&run_points, allocator);
            bool routed = false;
            if (route_input(graph, options, &obstacles, &connectors, &runs, &run_points))
            {
                routed = route(router, obstacles.data, obstacles.length, connectors.data, connectors.length, runs.data, runs.length, options);
            }
            else if (router->_state)
            {
                router->_state->statistics = {};
                router->_state->statistics.refused = true;
            }
            else
            {
                router->_refused = true;
            }
            list_free(&obstacles);
            list_free(&connectors);
            list_free(&runs);
            list_free(&run_points);
            return routed;
        }

        // ---- detecting ----------------------------------------------------------------------

        static uint32_t _find(uint32_t *parent, uint32_t item)
        {
            while (parent[item] != item)
            {
                parent[item] = parent[parent[item]];
                item = parent[item];
            }
            return item;
        }

        static void _union(uint32_t *parent, uint32_t a, uint32_t b)
        {
            a = _find(parent, a);
            b = _find(parent, b);
            if (a != b)
            {
                parent[a < b ? b : a] = a < b ? a : b;
            }
        }

        static int _overlap_order(const void *first, const void *second)
        {
            const overlap_t *a = (const overlap_t *)first;
            const overlap_t *b = (const overlap_t *)second;
            if (a->kind != b->kind)
            {
                return a->kind < b->kind ? -1 : 1;
            }
            if (a->first != b->first)
            {
                return a->first < b->first ? -1 : 1;
            }
            return a->second < b->second ? -1 : (a->second > b->second ? 1 : 0);
        }

        struct _plain_segment_t
        {
            uint32_t route;
            bool vertical;
            float64_t position, low, high;
            uint64_t lead_of[2]; // the obstacles it is its route's lead inside - its from end's, its to end's - and so no `through` of; 0 none
        };

        // **An end's lead, the router's rule**: a route whose end stands inside the obstacle
        // that end belongs to - a port on an outline, inside its node's footprint - leaves it along its
        // lead, which is no `through` of it. The pieces before the first point the from end's obstacle
        // does not hold, and after the last point the to end's does not hold, edge included.
        static bool _holds_closed(const route_obstacle_t &obstacle, const route_point_t &point)
        {
            return point.x >= obstacle.x && point.x <= obstacle.x + obstacle.width && point.y >= obstacle.y && point.y <= obstacle.y + obstacle.height;
        }

        struct _leads_t
        {
            uint32_t from_pieces; // pieces 0 .. from_pieces - 1 are the from end's lead
            uint32_t to_first;    // pieces to_first .. count - 2 are the to end's
        };

        static _leads_t _leads(const route_polyline_t &route, const route_obstacle_t *obstacles, const map_t<uint64_t, uint32_t> &obstacle_at)
        {
            _leads_t leads = {0, route.count};
            const uint32_t *from = route.from_obstacle ? map_get(&obstacle_at, route.from_obstacle) : nullptr;
            const uint32_t *to = route.to_obstacle ? map_get(&obstacle_at, route.to_obstacle) : nullptr;
            while (from && leads.from_pieces + 1 < route.count && _holds_closed(obstacles[*from], route.points[leads.from_pieces]))
            {
                leads.from_pieces++;
            }
            uint32_t held = 0;
            while (to && held + 1 < route.count && _holds_closed(obstacles[*to], route.points[route.count - 1 - held]))
            {
                held++;
            }
            leads.to_first = route.count - 1 - held;
            return leads;
        }

        static int _plain_order(const void *first, const void *second)
        {
            const _plain_segment_t *a = (const _plain_segment_t *)first;
            const _plain_segment_t *b = (const _plain_segment_t *)second;
            if (a->vertical != b->vertical)
            {
                return a->vertical ? -1 : 1;
            }
            if (a->position != b->position)
            {
                return a->position < b->position ? -1 : 1;
            }
            if (a->low != b->low)
            {
                return a->low < b->low ? -1 : 1;
            }
            return a->route < b->route ? -1 : (a->route > b->route ? 1 : 0);
        }

        void route_overlaps(const route_polyline_t *routes, uint32_t route_count, const route_obstacle_t *obstacles, uint32_t obstacle_count, list_t<overlap_t> *out)
        {
            allocator_t *allocator = out->allocator ? out->allocator : allocator_default();
            uint32_t first_out = out->length;
            // nets by shared end ids
            uint32_t *parent = allocate_array<uint32_t>(allocator, route_count ? route_count : 1);
            for (uint32_t index = 0; index < route_count; index++)
            {
                parent[index] = index;
            }
            map_t<uint64_t, uint32_t> at_end = {};
            map_init(&at_end, allocator);
            for (uint32_t index = 0; index < route_count; index++)
            {
                uint64_t ends[2] = {routes[index].from, routes[index].to};
                for (uint32_t side = 0; side < 2; side++)
                {
                    if (!ends[side])
                    {
                        continue;
                    }
                    const uint32_t *seen = map_get(&at_end, ends[side]);
                    if (seen)
                    {
                        _union(parent, *seen, index);
                    }
                    else
                    {
                        map_set(&at_end, ends[side], index);
                    }
                }
            }
            map_free(&at_end);
            map_t<uint64_t, uint32_t> obstacle_at = {}; // where each obstacle stands in the list, for the routes' ends'
            map_init(&obstacle_at, allocator);
            for (uint32_t route = 0; route < route_count && !obstacle_at.length; route++)
            {
                if (routes[route].from_obstacle || routes[route].to_obstacle)
                {
                    for (uint32_t obstacle = 0; obstacle < obstacle_count; obstacle++)
                    {
                        if (!map_get(&obstacle_at, obstacles[obstacle].id))
                        {
                            map_set(&obstacle_at, obstacles[obstacle].id, obstacle);
                        }
                    }
                }
            }
            list_t<_plain_segment_t> segments = {};
            list_init(&segments, allocator);
            for (uint32_t route = 0; route < route_count; route++)
            {
                _leads_t leads = _leads(routes[route], obstacles, obstacle_at);
                for (uint32_t index = 0; index + 1 < routes[route].count; index++)
                {
                    route_point_t a = routes[route].points[index];
                    route_point_t b = routes[route].points[index + 1];
                    uint64_t lead_from = index < leads.from_pieces ? routes[route].from_obstacle : 0;
                    uint64_t lead_to = index >= leads.to_first ? routes[route].to_obstacle : 0;
                    if (a.x == b.x && a.y != b.y)
                    {
                        list_push(&segments, _plain_segment_t{route, true, a.x, minimum(a.y, b.y), maximum(a.y, b.y), {lead_from, lead_to}});
                    }
                    else if (a.y == b.y && a.x != b.x)
                    {
                        list_push(&segments, _plain_segment_t{route, false, a.y, minimum(a.x, b.x), maximum(a.x, b.x), {lead_from, lead_to}});
                    }
                    else if (a.x != b.x || a.y != b.y)
                    {
                        // a slanted piece - a curve's or a straight wire's - shares no stretch on an axis, and goes through what its box crosses inside
                        for (uint32_t obstacle = 0; obstacle < obstacle_count; obstacle++)
                        {
                            const route_obstacle_t &o = obstacles[obstacle];
                            if ((lead_from && o.id == lead_from) || (lead_to && o.id == lead_to))
                            {
                                continue; // its lead out of its own end's obstacle
                            }
                            // the piece against the open rectangle: Liang-Barsky clipping
                            float64_t t0 = 0.0;
                            float64_t t1 = 1.0;
                            float64_t dx = b.x - a.x;
                            float64_t dy = b.y - a.y;
                            float64_t p[4] = {-dx, dx, -dy, dy};
                            float64_t q[4] = {a.x - o.x, o.x + o.width - a.x, a.y - o.y, o.y + o.height - a.y};
                            bool outside = false;
                            for (uint32_t edge = 0; edge < 4 && !outside; edge++)
                            {
                                if (p[edge] == 0.0)
                                {
                                    outside = q[edge] <= 0.0;
                                }
                                else
                                {
                                    float64_t t = q[edge] / p[edge];
                                    if (p[edge] < 0.0)
                                    {
                                        t0 = maximum(t0, t);
                                    }
                                    else
                                    {
                                        t1 = minimum(t1, t);
                                    }
                                }
                            }
                            if (!outside && t1 > t0)
                            {
                                list_push(out, overlap_t{overlap_kind_t::through, routes[route].id, o.id});
                            }
                        }
                    }
                }
            }
            if (segments.length > 1)
            {
                qsort(segments.data, segments.length, sizeof(_plain_segment_t), _plain_order);
            }
            for (uint32_t start = 0; start < segments.length;)
            {
                uint32_t end = start;
                while (end < segments.length && segments.data[end].vertical == segments.data[start].vertical && segments.data[end].position == segments.data[start].position)
                {
                    end++;
                }
                for (uint32_t i = start; i < end; i++)
                {
                    for (uint32_t j = i + 1; j < end; j++)
                    {
                        const _plain_segment_t &a = segments.data[i];
                        const _plain_segment_t &b = segments.data[j];
                        if (b.low >= a.high)
                        {
                            break;
                        }
                        if (minimum(a.high, b.high) - maximum(a.low, b.low) <= 0.0 || _find(parent, a.route) == _find(parent, b.route))
                        {
                            continue;
                        }
                        uint64_t first = routes[a.route].id;
                        uint64_t second = routes[b.route].id;
                        list_push(out, overlap_t{overlap_kind_t::shared, minimum(first, second), maximum(first, second)});
                    }
                }
                start = end;
            }
            for (uint32_t index = 0; index < segments.length; index++)
            {
                const _plain_segment_t &s = segments.data[index];
                for (uint32_t obstacle = 0; obstacle < obstacle_count; obstacle++)
                {
                    const route_obstacle_t &o = obstacles[obstacle];
                    if ((s.lead_of[0] && o.id == s.lead_of[0]) || (s.lead_of[1] && o.id == s.lead_of[1]))
                    {
                        continue; // its lead out of its own end's obstacle
                    }
                    float64_t cross_low = s.vertical ? o.x : o.y;
                    float64_t cross_high = s.vertical ? o.x + o.width : o.y + o.height;
                    float64_t along_low = s.vertical ? o.y : o.x;
                    float64_t along_high = s.vertical ? o.y + o.height : o.x + o.width;
                    if (cross_low < s.position && s.position < cross_high && maximum(s.low, along_low) < minimum(s.high, along_high))
                    {
                        list_push(out, overlap_t{overlap_kind_t::through, routes[s.route].id, o.id});
                    }
                }
            }
            list_free(&segments);
            map_free(&obstacle_at);
            free(allocator, parent, sizeof(uint32_t) * (route_count ? route_count : 1));
            uint32_t added = out->length - first_out;
            if (added > 1)
            {
                qsort(out->data + first_out, added, sizeof(overlap_t), _overlap_order);
            }
            uint32_t kept = first_out;
            for (uint32_t index = first_out; index < out->length; index++)
            {
                const overlap_t &overlap = out->data[index];
                if (kept > first_out)
                {
                    const overlap_t &last = out->data[kept - 1];
                    if (last.kind == overlap.kind && last.first == overlap.first && last.second == overlap.second)
                    {
                        continue;
                    }
                }
                out->data[kept++] = overlap;
            }
            out->length = kept;
        }
    } // namespace diagram
} // namespace pyco
