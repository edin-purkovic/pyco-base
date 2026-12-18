// pyco_base/src/diagram/separation.cpp - nodes that overlap moved apart.
//
// **Two passes, the shape Dwyer, Marriott and Stuckey made the standard** ("Fast Node Overlap
// Removal", Graph Drawing 2005), each the least weighted movement that meets the constraints a scan
// line generates, solved by vpsc.cpp. **Across**: a sweep down, each box kept apart from the
// neighbours in the line it overlaps less across than down, out to the first it does not overlap
// across, included - the paper's walk - and beside it **an order link between the centres of every
// two boxes an insertion makes adjacent** - two a removal leaves side by side are held by the links
// through the one that left - so that two boxes whose extents overlap down keep their order across
// whatever pushes them: the view's promise, which the paper's walk alone broke in three scenes of ten.
// **Down**, over the places across: a sweep across, every two free boxes an insertion makes adjacent
// kept apart - and **the fixed boxes out of the line**, each free box held clear of the fixed one
// before it that reaches furthest down and the one after it that reaches furthest up, found by a tree
// over the line's extents: two fixed boxes that overlap hold nothing apart between them, so a free box
// chained through them would be held clear of the nearer alone.
//
// **A free box the fixed boxes leave no room for is trapped**, decided before each solve so that
// every solve is met: its least place is its longest path of constraints from a fixed box on one side,
// through free ones too, and its most the same from the other; one whose least passes its most is
// **frozen where it stands** for that pass - a fixed box of it - and the pass generated again, until
// none is newly trapped. Frozen, it is met as any fixed box is, so what gives way clears it: taken
// out of the line instead, free boxes landed on it, and its constraints merely dropped, its two
// neighbours would stand unconstrained across it. Frozen across, a box is free again down; trapped
// down, it is left where it is against what trapped it, and node_overlaps says so. Two fixed boxes
// are never constrained to each other.
//
// **Ordered by geometry**: a pass's variables by their centres along it, then across, then their
// index, every constraint forward in that order - so the order is topological, the longest paths
// are one sweep each way, and boxes permuted come out the same but where two share a centre.
//
// **The margin is met exactly**, so a box that fits between two fixed ones with the margin either
// side stands there: the solve and the trapped test use the margin as it is, and the trapped test
// and node_overlaps share one slack, the VPSC's own "met" and the rounding of a place written as a
// float64 - so the query and the solver agree on what is met.

#include "internal.h"
#include <float.h>
#include <math.h>
#include <stdlib.h>

namespace pyco
{
    namespace diagram
    {
        static constexpr uint32_t _NONE = 0xffffffffu;
        static constexpr float64_t _MET = 1e-6;   // the VPSC's last check: a constraint unmet by less is met
        static constexpr float64_t _ULPS = 16.0;  // the rounding of a place written as a float64, in its last places
        static constexpr float32_t _GRID = 20.0f; // ROUTER_GRID: the margin {} says

        static float64_t _margin(const separation_options_t &options)
        {
            return options.margin > 0.0f ? (float64_t)options.margin : (float64_t)_GRID;
        }

        // What "met" is over places and extents that run to `magnitude`: the solver's and the query's.
        static float64_t _slack(float64_t magnitude)
        {
            return _MET + _ULPS * DBL_EPSILON * magnitude;
        }

        static float64_t _magnitude(const separation_box_t *boxes, uint32_t count, const separation_corner_t *corner)
        {
            float64_t magnitude = 0.0;
            for (uint32_t index = 0; index < count; index++)
            {
                const separation_box_t &box = boxes[index];
                magnitude = maximum(magnitude, maximum(fabs(box.x) + fabs(box.width), fabs(box.y) + fabs(box.height)));
            }
            if (corner)
            {
                magnitude = maximum(magnitude, maximum(fabs(corner->x), fabs(corner->y)));
            }
            return magnitude;
        }

        // ---- one pass ------------------------------------------------------------------------

        struct _key_t
        {
            float64_t along;  // the centre along, where the pass finds it
            float64_t across; // the centre across the box was given: a tie along is the input's to decide
            uint32_t box;
        };

        // ---- a radix sort --------------------------------------------------------------------
        // The passes' orders are made by a stable sort on a float64 key a byte at a time, least
        // significant first, where a sort by a comparator was most of a frame's work.

        uint64_t _separation_key(float64_t value)
        {
            value = value + 0.0; // -0.0 is +0.0's key: the two equal, as a comparison holds them, and the next key decides
            uint64_t bits = 0;
            memcpy(&bits, &value, sizeof(bits));
            return (bits >> 63) ? ~bits : bits | 0x8000000000000000ull;
        }

        // `order`'s items put in a stable order by their keys (`keys` by item), a pass a byte that tells
        // any of them apart.
        // **Its scratch refused**: false with `order` as it was - never read as sorted.
        static bool _radix_sort(allocator_t *allocator, const uint64_t *keys, uint32_t *order, uint32_t count)
        {
            if (count < 2)
            {
                return true;
            }
            if (count <= 32)
            {
                // a handful - a frame's members - in place, stably: what the passes a byte make of them,
                // without clearing a count of every byte for each
                for (uint32_t at = 1; at < count; at++)
                {
                    uint32_t item = order[at];
                    uint32_t place = at;
                    while (place > 0 && keys[order[place - 1]] > keys[item])
                    {
                        order[place] = order[place - 1];
                        place--;
                    }
                    order[place] = item;
                }
                return true;
            }
            uint32_t *other = allocate_array<uint32_t>(allocator, count);
            if (!other)
            {
                return false;
            }
            uint32_t *from = order;
            uint32_t *to = other;
            for (uint32_t shift = 0; shift < 64; shift += 8)
            {
                uint32_t counts[257] = {};
                for (uint32_t index = 0; index < count; index++)
                {
                    counts[((keys[from[index]] >> shift) & 255) + 1]++;
                }
                bool one_byte = false;
                for (uint32_t byte = 0; byte < 256 && !one_byte; byte++)
                {
                    one_byte = counts[byte + 1] == count;
                }
                if (one_byte)
                {
                    continue; // every key has this byte: nothing moves
                }
                for (uint32_t byte = 0; byte < 256; byte++)
                {
                    counts[byte + 1] += counts[byte];
                }
                for (uint32_t index = 0; index < count; index++)
                {
                    uint32_t item = from[index];
                    to[counts[(keys[item] >> shift) & 255]++] = item;
                }
                uint32_t *swapped = from;
                from = to;
                to = swapped;
            }
            if (from != order)
            {
                memcpy(order, from, sizeof(uint32_t) * count);
            }
            free(allocator, other, sizeof(uint32_t) * count);
            return true;
        }

        // A box as one pass sees it, by its rank in the pass's order.
        struct _ranked_t
        {
            uint32_t box;
            float64_t position;                       // its corner along the pass: the variable
            float64_t extent;                         // along the pass
            float64_t across_position, across_extent; // its corner and its extent across
            float64_t across_low, across_high;        // across, grown by half the margin: the line's extents
            bool fixed;
        };

        struct _event_t
        {
            float64_t position;
            uint32_t rank;
            uint32_t open; // 1 an open, 0 a close
        };

        // `right >= left + gap`, by rank
        struct _link_t
        {
            uint32_t left, right;
            float64_t gap;
        };

        static int _link_order(const void *first, const void *second)
        {
            const _link_t *a = (const _link_t *)first;
            const _link_t *b = (const _link_t *)second;
            if (a->left != b->left)
            {
                return a->left < b->left ? -1 : 1;
            }
            if (a->right != b->right)
            {
                return a->right < b->right ? -1 : 1;
            }
            return a->gap > b->gap ? -1 : (a->gap < b->gap ? 1 : 0); // the greater gap first, so it is the one kept
        }

        // The links in _link_order's order: counted out by their left ends - every link runs forward from
        // a rank under `count` - and each left's run then put in order by its right end, the greater gap
        // first. The comparator's own total order, made in time linear in the links where a sort of them
        // all was most of a frame's work.
        static void _links_sort(allocator_t *allocator, list_t<_link_t> *links, uint32_t count)
        {
            if (links->length < 2)
            {
                return;
            }
            uint32_t *first = allocate_array<uint32_t>(allocator, count + 1);
            _link_t *sorted = allocate_array<_link_t>(allocator, links->length);
            if (!first || !sorted)
            {
                free(allocator, first, sizeof(uint32_t) * (count + 1));
                free(allocator, sorted, sizeof(_link_t) * links->length);
                return; // refused: the links as they were, and the latch has it
            }
            memset(first, 0, sizeof(uint32_t) * (count + 1));
            for (uint32_t index = 0; index < links->length; index++)
            {
                first[links->data[index].left + 1]++;
            }
            for (uint32_t rank = 0; rank < count; rank++)
            {
                first[rank + 1] += first[rank];
            }
            for (uint32_t index = 0; index < links->length; index++)
            {
                sorted[first[links->data[index].left]++] = links->data[index];
            }
            // each run now ends where the next begins: first[rank] is where rank's ended
            uint32_t from = 0;
            for (uint32_t rank = 0; rank < count; rank++)
            {
                uint32_t to = first[rank];
                uint32_t length = to - from;
                if (length > 16)
                {
                    qsort(sorted + from, length, sizeof(_link_t), _link_order);
                }
                else
                {
                    for (uint32_t at = from + 1; at < to; at++)
                    {
                        _link_t link = sorted[at];
                        uint32_t place = at;
                        while (place > from && _link_order(&link, &sorted[place - 1]) < 0)
                        {
                            sorted[place] = sorted[place - 1];
                            place--;
                        }
                        sorted[place] = link;
                    }
                }
                from = to;
            }
            memcpy(links->data, sorted, sizeof(_link_t) * links->length);
            free(allocator, sorted, sizeof(_link_t) * links->length);
            free(allocator, first, sizeof(uint32_t) * (count + 1));
        }

        // How far two boxes reach into each other on one axis: their overlap where it is positive, the
        // gap between them where it is not - half their extents less the distance between their centres,
        // which is the difference of their places and their extents, and so exact where two boxes stand
        // near each other and the same wherever the scene stands. libvpsc measures from the two boxes'
        // grown ends, which rounds at the scene's magnitude: a tie the input holds exactly was decided
        // by that rounding, one way at the origin and another far from it.
        static float64_t _reach(float64_t first_position, float64_t first_extent, float64_t second_position, float64_t second_extent)
        {
            return (first_extent + second_extent) * 0.5 - fabs((second_position - first_position) + (second_extent - first_extent) * 0.5);
        }

        // The line: ranks kept sorted, a box inserted and removed by a binary search.
        static uint32_t _line_find(const list_t<uint32_t> &line, uint32_t rank)
        {
            uint32_t low = 0;
            uint32_t high = line.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (line.data[middle] < rank)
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

        // **Into room had**: the walk reserves the line for every rank before it begins - a rank stands
        // in it once at most - so the insert is never refused, and `list_insert_reserved` stops in every
        // build past that room. A push then a move from the old length once wrote past the block on an empty line, and
        // lost the last rank on another.
        static uint32_t _line_insert(list_t<uint32_t> *line, uint32_t rank)
        {
            uint32_t at = _line_find(*line, rank);
            list_insert_reserved(line, at, rank);
            return at;
        }

        // The line's events in order: by place, a close before an open - two boxes that only touch never
        // stand in the line together - and then by rank. Made closes first and opens after, each in rank
        // order, and put in order of place by a stable sort, which leaves the rest of the order as it was
        // made. A box whose extent across is empty stands in no line: it can share no stretch with another.
        static void _events(allocator_t *allocator, const _ranked_t *ranked, uint32_t count, bool free_only, list_t<_event_t> *events)
        {
            // **Whole or none**: a line's events come in pairs, an open and a close a rank, and the walk
            // removes at a close what its open put in - so every room first, and refused, no events at all (the latch has
            // it). A close without its open once removed a rank never put in, a move from past the line's end.
            list_t<_event_t> made = {};
            list_init(&made, allocator);
            uint32_t made_count = 0;
            for (uint32_t rank = 0; rank < count; rank++)
            {
                made_count += (free_only && ranked[rank].fixed) || !(ranked[rank].across_low < ranked[rank].across_high) ? 0 : 2;
            }
            uint64_t *keys = allocate_array<uint64_t>(allocator, made_count ? made_count : 1);
            uint32_t *order = allocate_array<uint32_t>(allocator, made_count ? made_count : 1);
            bool whole = keys && order && list_reserve(&made, made_count) && list_reserve_more(events, made_count);
            for (uint32_t open = 0; whole && open < 2; open++)
            {
                for (uint32_t rank = 0; rank < count; rank++)
                {
                    if ((free_only && ranked[rank].fixed) || !(ranked[rank].across_low < ranked[rank].across_high))
                    {
                        continue;
                    }
                    list_push_reserved(&made) = _event_t{open ? ranked[rank].across_low : ranked[rank].across_high, rank, open};
                }
            }
            for (uint32_t index = 0; whole && index < made.length; index++)
            {
                keys[index] = _separation_key(made.data[index].position);
                order[index] = index;
            }
            whole = whole && _radix_sort(allocator, keys, order, made.length); // unsorted, a close would come before its open
            for (uint32_t index = 0; whole && index < made.length; index++)
            {
                // reserved above, and the callers' hint is already the most there can be (two a rank): a wrong count traps,
                // never a pair cut in two
                list_push_reserved(events) = made.data[order[index]];
            }
            free(allocator, keys, sizeof(uint64_t) * (made_count ? made_count : 1));
            free(allocator, order, sizeof(uint32_t) * (made_count ? made_count : 1));
            list_free(&made);
        }

        static void _separate_pair(const _ranked_t *ranked, uint32_t left, uint32_t right, float64_t margin, list_t<_link_t> *links)
        {
            list_push(links, _link_t{left, right, ranked[left].extent + margin});
        }

        // The left box's centre at or before the right one's.
        static void _order_pair(const _ranked_t *ranked, uint32_t left, uint32_t right, list_t<_link_t> *links)
        {
            list_push(links, _link_t{left, right, (ranked[left].extent - ranked[right].extent) * 0.5});
        }

        // **Across**: the paper's walk, and an order link between every two an insertion makes adjacent.
        // Two a removal leaves side by side need none of their own: each is linked to the box that left,
        // or through it to one that is, and the links of that chain add up to theirs - so the room it
        // leaves them is what a link would leave, and a bound past what is possible is not carried past
        // a fixed box.
        static void _across_links(allocator_t *allocator, const _ranked_t *ranked, uint32_t count, float64_t margin, float64_t apart, list_t<_link_t> *links)
        {
            list_t<_event_t> events = {};
            list_init(&events, allocator, count * 2); // a hint, the most there can be: `_events` asks its own room
            _events(allocator, ranked, count, false, &events);
            list_t<uint32_t> line = {};
            list_init(&line, allocator);
            if (!list_reserve(&line, count))
            {
                events.length = 0; // refused: no walk, and the latch has it
            }
            for (uint32_t index = 0; index < events.length; index++)
            {
                const _event_t &event = events.data[index];
                uint32_t v = event.rank;
                const _ranked_t &box = ranked[v];
                if (event.open)
                {
                    uint32_t at = _line_insert(&line, v);
                    if (at > 0)
                    {
                        _order_pair(ranked, line.data[at - 1], v, links);
                    }
                    if (at + 1 < line.length)
                    {
                        _order_pair(ranked, v, line.data[at + 1], links);
                    }
                    // the neighbours it reaches into less across than down, out to the first it stands
                    // apart from across, that one included. The growth by half the margin both reaches
                    // would take cancels, so a tie the input holds exactly is a tie here, and goes across
                    for (uint32_t step = at; step > 0;)
                    {
                        step--;
                        const _ranked_t &u = ranked[line.data[step]];
                        float64_t along = _reach(u.position, u.extent, box.position, box.extent);
                        if (along <= -apart)
                        {
                            _separate_pair(ranked, line.data[step], v, margin, links);
                            break;
                        }
                        if (along <= _reach(u.across_position, u.across_extent, box.across_position, box.across_extent))
                        {
                            _separate_pair(ranked, line.data[step], v, margin, links);
                        }
                    }
                    for (uint32_t step = at + 1; step < line.length; step++)
                    {
                        const _ranked_t &u = ranked[line.data[step]];
                        float64_t along = _reach(box.position, box.extent, u.position, u.extent);
                        if (along <= -apart)
                        {
                            _separate_pair(ranked, v, line.data[step], margin, links);
                            break;
                        }
                        if (along <= _reach(box.across_position, box.across_extent, u.across_position, u.across_extent))
                        {
                            _separate_pair(ranked, v, line.data[step], margin, links);
                        }
                    }
                }
                else
                {
                    list_remove_ordered(&line, _line_find(line, v));
                }
            }
            list_free(&line);
            list_free(&events);
        }

        // ---- the fixed boxes' extremes, down ---------------------------------------------------
        // A tree over the elementary stretches of the line's extents: an extent inserted with a
        // value onto the stretches it covers, and the greatest value of any extent covering a
        // stretch of a range asked. Two extents share a stretch exactly where they overlap by a
        // positive length.

        struct _extreme_t
        {
            float64_t value;
            uint32_t rank; // _NONE none
        };

        static bool _greater(const _extreme_t &candidate, const _extreme_t &held) // the first of equals stands
        {
            return candidate.rank != _NONE && (held.rank == _NONE || candidate.value > held.value);
        }

        struct _tree_t
        {
            uint32_t leaves;
            _extreme_t *whole; // the greatest inserted over the whole of a node
            _extreme_t *under; // the greatest anywhere under a node, its own included
        };

        static void _tree_insert(_tree_t *tree, uint32_t node, uint32_t low, uint32_t high, uint32_t from, uint32_t to, _extreme_t value)
        {
            if (to <= low || high <= from)
            {
                return;
            }
            if (from <= low && high <= to)
            {
                if (_greater(value, tree->whole[node]))
                {
                    tree->whole[node] = value;
                }
                if (_greater(value, tree->under[node]))
                {
                    tree->under[node] = value;
                }
                return;
            }
            uint32_t middle = low + (high - low) / 2;
            _tree_insert(tree, node * 2, low, middle, from, to, value);
            _tree_insert(tree, node * 2 + 1, middle, high, from, to, value);
            _extreme_t best = tree->whole[node];
            if (_greater(tree->under[node * 2], best))
            {
                best = tree->under[node * 2];
            }
            if (_greater(tree->under[node * 2 + 1], best))
            {
                best = tree->under[node * 2 + 1];
            }
            tree->under[node] = best;
        }

        static _extreme_t _tree_query(const _tree_t *tree, uint32_t node, uint32_t low, uint32_t high, uint32_t from, uint32_t to)
        {
            if (to <= low || high <= from)
            {
                return _extreme_t{0.0, _NONE};
            }
            if (from <= low && high <= to)
            {
                return tree->under[node];
            }
            uint32_t middle = low + (high - low) / 2;
            _extreme_t best = tree->whole[node];
            _extreme_t left = _tree_query(tree, node * 2, low, middle, from, to);
            _extreme_t right = _tree_query(tree, node * 2 + 1, middle, high, from, to);
            if (_greater(left, best))
            {
                best = left;
            }
            if (_greater(right, best))
            {
                best = right;
            }
            return best;
        }

        static int _coordinate_order(const void *first, const void *second)
        {
            float64_t a = *(const float64_t *)first;
            float64_t b = *(const float64_t *)second;
            return a < b ? -1 : (a > b ? 1 : 0);
        }

        static uint32_t _coordinate_index(const float64_t *coordinates, uint32_t count, float64_t value)
        {
            uint32_t low = 0;
            uint32_t high = count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (coordinates[middle] < value)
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

        // Each free box held clear of the fixed box before it whose extent across overlaps its own and
        // that reaches furthest down, and of the one after it that reaches furthest up: what keeps it
        // clear of every fixed box on that side.
        static void _fixed_extremes(allocator_t *allocator, const _ranked_t *ranked, uint32_t count, float64_t margin, const list_t<_event_t> &events, list_t<_link_t> *links)
        {
            bool any_fixed = false;
            bool any_free = false;
            for (uint32_t rank = 0; rank < count; rank++)
            {
                any_fixed = any_fixed || ranked[rank].fixed;
                any_free = any_free || !ranked[rank].fixed;
            }
            if (!any_fixed || !any_free)
            {
                return;
            }
            // the stretches' ends: the free boxes' in the line's events, already in order, and the
            // fixed ones' - few - put in order and merged with them
            uint32_t fixed_count = 0;
            for (uint32_t rank = 0; rank < count; rank++)
            {
                fixed_count += ranked[rank].fixed ? 1 : 0;
            }
            float64_t *fixed_ends = allocate_array<float64_t>(allocator, fixed_count * 2);
            if (!fixed_ends)
            {
                return; // refused: no extremes, and the latch has it
            }
            uint32_t fixed_end = 0;
            for (uint32_t rank = 0; rank < count; rank++)
            {
                if (ranked[rank].fixed)
                {
                    fixed_ends[fixed_end++] = ranked[rank].across_low;
                    fixed_ends[fixed_end++] = ranked[rank].across_high;
                }
            }
            qsort(fixed_ends, fixed_end, sizeof(float64_t), _coordinate_order);
            uint32_t coordinate_count = events.length + fixed_end;
            float64_t *coordinates = allocate_array<float64_t>(allocator, coordinate_count);
            if (!coordinates)
            {
                free(allocator, fixed_ends, sizeof(float64_t) * fixed_count * 2);
                return; // refused: no extremes, and the latch has it
            }
            uint32_t from_events = 0;
            uint32_t from_fixed = 0;
            for (uint32_t index = 0; index < coordinate_count; index++)
            {
                bool take_event = from_fixed >= fixed_end || (from_events < events.length && events.data[from_events].position <= fixed_ends[from_fixed]);
                coordinates[index] = take_event ? events.data[from_events++].position : fixed_ends[from_fixed++];
            }
            free(allocator, fixed_ends, sizeof(float64_t) * fixed_count * 2);
            uint32_t unique = 0;
            for (uint32_t index = 0; index < coordinate_count; index++)
            {
                if (!unique || coordinates[index] != coordinates[unique - 1])
                {
                    coordinates[unique++] = coordinates[index];
                }
            }
            _tree_t tree = {};
            tree.leaves = unique > 1 ? unique - 1 : 1;
            uint32_t nodes = tree.leaves * 4;
            tree.whole = allocate_array<_extreme_t>(allocator, nodes);
            tree.under = allocate_array<_extreme_t>(allocator, nodes);
            for (uint32_t pass = 0; pass < 2 && tree.whole && tree.under; pass++) // refused, no tree: no extremes, and the latch has it
            {
                for (uint32_t node = 0; node < nodes; node++)
                {
                    tree.whole[node] = _extreme_t{0.0, _NONE};
                    tree.under[node] = _extreme_t{0.0, _NONE};
                }
                // before: ranks up, the bottom furthest down; after: ranks down, the top furthest up
                for (uint32_t step = 0; step < count; step++)
                {
                    uint32_t rank = pass == 0 ? step : count - 1 - step;
                    const _ranked_t &box = ranked[rank];
                    uint32_t from = _coordinate_index(coordinates, unique, box.across_low);
                    uint32_t to = _coordinate_index(coordinates, unique, box.across_high);
                    if (box.fixed)
                    {
                        float64_t value = pass == 0 ? box.position + box.extent : -box.position;
                        _tree_insert(&tree, 1, 0, tree.leaves, from, to, _extreme_t{value, rank});
                        continue;
                    }
                    _extreme_t found = _tree_query(&tree, 1, 0, tree.leaves, from, to);
                    if (found.rank == _NONE)
                    {
                        continue;
                    }
                    if (pass == 0)
                    {
                        _separate_pair(ranked, found.rank, rank, margin, links);
                    }
                    else
                    {
                        _separate_pair(ranked, rank, found.rank, margin, links);
                    }
                }
            }
            free(allocator, tree.whole, sizeof(_extreme_t) * nodes);
            free(allocator, tree.under, sizeof(_extreme_t) * nodes);
            free(allocator, coordinates, sizeof(float64_t) * coordinate_count);
        }

        // **Down**: every two free boxes an insertion makes adjacent kept apart, and the fixed ones'
        // extremes. Two a removal leaves side by side are kept apart by the chain through the one that
        // left, further than a link of their own would.
        static void _down_links(allocator_t *allocator, const _ranked_t *ranked, uint32_t count, float64_t margin, list_t<_link_t> *links)
        {
            list_t<_event_t> events = {};
            list_init(&events, allocator, count * 2); // a hint, the most there can be: `_events` asks its own room
            _events(allocator, ranked, count, true, &events);
            list_t<uint32_t> line = {};
            list_init(&line, allocator);
            if (!list_reserve(&line, count))
            {
                events.length = 0; // refused: no walk, and the latch has it
            }
            for (uint32_t index = 0; index < events.length; index++)
            {
                const _event_t &event = events.data[index];
                uint32_t v = event.rank;
                if (event.open)
                {
                    uint32_t at = _line_insert(&line, v);
                    if (at > 0)
                    {
                        _separate_pair(ranked, line.data[at - 1], v, margin, links);
                    }
                    if (at + 1 < line.length)
                    {
                        _separate_pair(ranked, v, line.data[at + 1], margin, links);
                    }
                }
                else
                {
                    list_remove_ordered(&line, _line_find(line, v));
                }
            }
            list_free(&line);
            _fixed_extremes(allocator, ranked, count, margin, events, links);
            list_free(&events);
        }

        struct _level_t
        {
            allocator_t *allocator; // the latch's rooms
            const _latch_t *latch;  // the door's: a pass stops at a refusal, and the level answers false
            const separation_box_t *boxes;
            uint32_t count;
            float64_t margin;
            float64_t slack;
            const separation_corner_t *corner;
            float64_t *x, *y; // where each box stands, each pass writing its own
            bool *trapped_x, *trapped_y;
        };

        // One pass, until no box is newly trapped, then solved - and, where asked, written down as it was.
        static void _pass(_level_t *level, bool down, _separation_pass_t *trace)
        {
            allocator_t *allocator = level->allocator;
            bool *trapped = down ? level->trapped_y : level->trapped_x;
            float64_t *along = down ? level->y : level->x;
            const float64_t *across = down ? level->x : level->y;
            // the line's extents grown by half the margin less the slack: a gap met within the slack is no
            // overlap to the line either, so what a separation left, separated again, moves nothing
            float64_t half = (level->margin - level->slack) * 0.5;
            float64_t wall = level->corner ? (down ? level->corner->y : level->corner->x) : 0.0;
            uint32_t first = level->corner ? 1 : 0; // the corner's wall is variable 0
            list_t<_key_t> keys = {};
            list_t<_ranked_t> ranked = {};
            list_t<_link_t> links = {};
            list_init(&keys, allocator);
            list_init(&ranked, allocator);
            list_init(&links, allocator);
            // `keys` and `ranked` are read by rank, every rank under the count: their rooms first
            bool had = list_reserve(&keys, level->count) && list_reserve(&ranked, level->count);
            for (; had;)
            {
                list_clear(&keys);
                for (uint32_t box = 0; box < level->count; box++)
                {
                    const separation_box_t &b = level->boxes[box];
                    float64_t extent = down ? b.height : b.width;
                    float64_t across_extent = down ? b.width : b.height;
                    list_push_reserved(&keys) = _key_t{along[box] + extent * 0.5, (down ? b.x : b.y) + across_extent * 0.5, box};
                }
                // in order of their centres along, then of the centres across they were given, then index:
                // made in index order and put in order across and then along by a stable sort. A tie along
                // is broken by the input and never by the pass across's solve, whose last place is not the
                // same near the origin and far from it - and which leaves two boxes a tight order link holds
                // at one centre
                if (keys.length > 1)
                {
                    uint64_t *by_across = allocate_array<uint64_t>(allocator, keys.length);
                    uint64_t *by_along = allocate_array<uint64_t>(allocator, keys.length);
                    uint32_t *order = allocate_array<uint32_t>(allocator, keys.length);
                    list_t<_key_t> sorted = {};
                    list_init(&sorted, allocator);
                    // `sorted` is copied back whole over `keys`: its room first, or nothing is sorted
                    bool sortable = by_across && by_along && order && list_reserve(&sorted, keys.length);
                    for (uint32_t index = 0; sortable && index < keys.length; index++)
                    {
                        by_across[index] = _separation_key(keys.data[index].across);
                        by_along[index] = _separation_key(keys.data[index].along);
                        order[index] = index;
                    }
                    // each sort's scratch asked: an order half sorted is never copied back over the keys
                    if (sortable && _radix_sort(allocator, by_across, order, keys.length) && _radix_sort(allocator, by_along, order, keys.length))
                    {
                        for (uint32_t index = 0; index < keys.length; index++)
                        {
                            list_push_reserved(&sorted) = keys.data[order[index]];
                        }
                        memcpy(keys.data, sorted.data, sizeof(_key_t) * keys.length);
                    }
                    list_free(&sorted);
                    free(allocator, by_across, sizeof(uint64_t) * keys.length);
                    free(allocator, by_along, sizeof(uint64_t) * keys.length);
                    free(allocator, order, sizeof(uint32_t) * keys.length);
                    if (level->latch->refused)
                    {
                        break; // the sort's scratch refused: no order to rank by
                    }
                }
                uint32_t count = keys.length;
                list_clear(&ranked);
                for (uint32_t rank = 0; rank < count; rank++)
                {
                    uint32_t box = keys.data[rank].box;
                    const separation_box_t &b = level->boxes[box];
                    _ranked_t r = {};
                    r.box = box;
                    r.position = along[box];
                    r.extent = down ? b.height : b.width;
                    r.across_position = across[box];
                    r.across_extent = down ? b.width : b.height;
                    r.across_low = across[box] - half;
                    r.across_high = across[box] + r.across_extent + half;
                    r.fixed = b.fixed || trapped[box]; // a box trapped on this axis is frozen where it stands: what gives way clears it
                    list_push_reserved(&ranked) = r;
                }
                list_clear(&links);
                if (down)
                {
                    _down_links(allocator, ranked.data, count, level->margin, &links);
                }
                else
                {
                    _across_links(allocator, ranked.data, count, level->margin, level->margin - level->slack, &links);
                }
                // each pair once, its greatest gap, and none between two fixed boxes
                _links_sort(allocator, &links, count);
                if (level->latch->refused)
                {
                    break; // a walk's room, the links', the tree's or the sort's: the links may be short of some
                }
                uint32_t kept = 0;
                for (uint32_t index = 0; index < links.length; index++)
                {
                    const _link_t &link = links.data[index];
                    if (ranked.data[link.left].fixed && ranked.data[link.right].fixed)
                    {
                        continue;
                    }
                    if (kept && links.data[kept - 1].left == link.left && links.data[kept - 1].right == link.right)
                    {
                        continue;
                    }
                    links.data[kept++] = link;
                }
                links.length = kept;
                // the variables: the corner's wall, then the boxes by rank
                uint32_t variable_count = count + first;
                list_t<_vpsc_constraint_t> constraints = {};
                list_init(&constraints, allocator, links.length + (first ? count : 0));
                for (uint32_t rank = 0; first && rank < count; rank++)
                {
                    if (!ranked.data[rank].fixed)
                    {
                        list_push(&constraints, _vpsc_constraint_t{0, rank + first, level->margin});
                    }
                }
                for (uint32_t index = 0; index < links.length; index++)
                {
                    list_push(&constraints, _vpsc_constraint_t{links.data[index].left + first, links.data[index].right + first, links.data[index].gap});
                }
                _vpsc_variable_t *variables = allocate_array<_vpsc_variable_t>(allocator, variable_count ? variable_count : 1);
                float64_t *least = allocate_array<float64_t>(allocator, variable_count ? variable_count : 1);
                float64_t *most = allocate_array<float64_t>(allocator, variable_count ? variable_count : 1);
                if (!variables || !least || !most || level->latch->refused) // the constraints' pushes too
                {
                    free(allocator, variables, sizeof(_vpsc_variable_t) * (variable_count ? variable_count : 1));
                    free(allocator, least, sizeof(float64_t) * (variable_count ? variable_count : 1));
                    free(allocator, most, sizeof(float64_t) * (variable_count ? variable_count : 1));
                    list_free(&constraints);
                    break;
                }
                if (first)
                {
                    variables[0] = _vpsc_variable_t{wall, INFINITY};
                }
                for (uint32_t rank = 0; rank < count; rank++)
                {
                    variables[rank + first] = _vpsc_variable_t{ranked.data[rank].position, ranked.data[rank].fixed ? INFINITY : 1.0};
                }
                // **trapped**: each free variable's least and most places, the longest paths from the
                // fixed ones either side - forward in the order, since every constraint is
                float64_t reference = variable_count ? variables[0].desired : 0.0;
                for (uint32_t variable = 0; variable < variable_count; variable++)
                {
                    bool fixed = isinf(variables[variable].weight);
                    least[variable] = fixed ? variables[variable].desired - reference : -INFINITY;
                    most[variable] = fixed ? variables[variable].desired - reference : INFINITY;
                }
                // sorted by left: what comes into a variable comes from before it, and is done first
                for (uint32_t index = 0; index < constraints.length; index++)
                {
                    const _vpsc_constraint_t &c = constraints.data[index];
                    if (!isinf(variables[c.right].weight) && least[c.left] > -INFINITY)
                    {
                        least[c.right] = maximum(least[c.right], least[c.left] + c.gap);
                    }
                }
                // and back: what leaves a variable goes after it, and is done first
                for (uint32_t index = constraints.length; index > 0;)
                {
                    index--;
                    const _vpsc_constraint_t &c = constraints.data[index];
                    if (!isinf(variables[c.left].weight) && most[c.right] < INFINITY)
                    {
                        most[c.left] = minimum(most[c.left], most[c.right] - c.gap);
                    }
                }
                uint32_t newly = 0;
                for (uint32_t rank = 0; rank < count; rank++)
                {
                    uint32_t variable = rank + first;
                    if (!ranked.data[rank].fixed && least[variable] - most[variable] > level->slack)
                    {
                        trapped[ranked.data[rank].box] = true;
                        newly++;
                    }
                }
                free(allocator, least, sizeof(float64_t) * (variable_count ? variable_count : 1));
                free(allocator, most, sizeof(float64_t) * (variable_count ? variable_count : 1));
                float64_t *positions = newly ? nullptr : allocate_array<float64_t>(allocator, variable_count ? variable_count : 1);
                if (!newly && !positions)
                {
                    free(allocator, variables, sizeof(_vpsc_variable_t) * (variable_count ? variable_count : 1));
                    list_free(&constraints);
                    break; // refused: no places, and the latch has it
                }
                if (!newly)
                {
                    for (uint32_t variable = 0; variable < variable_count; variable++)
                    {
                        positions[variable] = variables[variable].desired;
                    }
                    if (constraints.length)
                    {
                        bool refused = false;
                        bool met = _vpsc_solve(allocator, variables, variable_count, constraints.data, constraints.length, positions, nullptr, &refused);
                        PYCO_ASSERT(met || refused); // every pass solved can be met: what could not be is trapped and frozen before it
                        PYCO_UNUSED(met);            // read by the assert alone
                        // **The solve's room refused**: it is the latch's - the level answers false and
                        // the door with it, and nothing is placed; the view says it, once
                    }
                    // a fixed box is moved by nobody: where it stands is its input, never the solve's
                    for (uint32_t rank = 0; rank < count; rank++)
                    {
                        if (!ranked.data[rank].fixed)
                        {
                            along[ranked.data[rank].box] = positions[rank + first];
                        }
                    }
                    // the trace's three lists are read in step, a variable each: every room first, or this
                    // pass is not traced - never one list a variable short of the others
                    if (trace && list_reserve_more(&trace->variables, variable_count) && list_reserve_more(&trace->solved, variable_count) &&
                        list_reserve_more(&trace->box, variable_count) && list_reserve_more(&trace->constraints, constraints.length))
                    {
                        for (uint32_t variable = 0; variable < variable_count; variable++)
                        {
                            list_push_reserved(&trace->variables) = variables[variable];
                            list_push_reserved(&trace->solved) = positions[variable];
                            list_push_reserved(&trace->box) = variable < first ? _SEPARATION_WALL : ranked.data[variable - first].box;
                        }
                        for (uint32_t index = 0; index < constraints.length; index++)
                        {
                            list_push_reserved(&trace->constraints) = constraints.data[index];
                        }
                    }
                }
                free(allocator, positions, sizeof(float64_t) * (variable_count ? variable_count : 1));
                free(allocator, variables, sizeof(_vpsc_variable_t) * (variable_count ? variable_count : 1));
                list_free(&constraints);
                if (!newly || level->latch->refused)
                {
                    break; // solved - or the solve's room refused, its places the boxes' own: the level answers false
                }
            }
            list_free(&links);
            list_free(&ranked);
            list_free(&keys);
        }

        // One level separated into `out`, a place a box. **Refused** - a room of the latch's, here or under
        // it - false with `out` unwritten.
        static bool _separate_level(_latch_t *latch, const separation_box_t *boxes, uint32_t count, float64_t margin, float64_t slack, const separation_corner_t *corner,
                                    separation_place_t *out, _separation_trace_t *trace)
        {
            if (!count)
            {
                return !latch->refused;
            }
            allocator_t *allocator = &latch->rooms;
            _level_t level = {};
            level.allocator = allocator;
            level.latch = latch;
            level.boxes = boxes;
            level.count = count;
            level.margin = margin;
            level.slack = slack;
            level.corner = corner;
            level.x = allocate_array<float64_t>(allocator, count);
            level.y = allocate_array<float64_t>(allocator, count);
            level.trapped_x = allocate_array<bool>(allocator, count);
            level.trapped_y = allocate_array<bool>(allocator, count);
            bool had = level.x && level.y && level.trapped_x && level.trapped_y;
            for (uint32_t box = 0; had && box < count; box++)
            {
                level.x[box] = boxes[box].x;
                level.y[box] = boxes[box].y;
                level.trapped_x[box] = false;
                level.trapped_y[box] = false;
            }
            if (had)
            {
                _pass(&level, false, trace ? &trace->across : nullptr);
            }
            if (had && !latch->refused)
            {
                _pass(&level, true, trace ? &trace->down : nullptr);
            }
            bool whole = had && !latch->refused;
            for (uint32_t box = 0; whole && box < count; box++)
            {
                out[box] = separation_place_t{level.x[box], level.y[box], level.trapped_x[box], level.trapped_y[box]};
            }
            free(allocator, level.x, sizeof(float64_t) * count);
            free(allocator, level.y, sizeof(float64_t) * count);
            free(allocator, level.trapped_x, sizeof(bool) * count);
            free(allocator, level.trapped_y, sizeof(bool) * count);
            return whole;
        }

        // **The boxes' door**: its scratch on a latch of its own; refused, false with `out` each box where
        // it was given, untrapped - a caller that does not ask moves nothing.
        bool separate(const separation_box_t *boxes, uint32_t count, const separation_options_t &options, separation_place_t *out, const separation_corner_t *corner, allocator_t *allocator)
        {
            _latch_t latch = {};
            _latch_init(&latch, allocator);
            if (_separate_level(&latch, boxes, count, _margin(options), _slack(_magnitude(boxes, count, corner)), corner, out, nullptr))
            {
                return true;
            }
            for (uint32_t box = 0; box < count; box++)
            {
                out[box] = separation_place_t{boxes[box].x, boxes[box].y, false, false};
            }
            return false;
        }

        float64_t _separation_slack(const separation_box_t *boxes, uint32_t count, const separation_corner_t *corner)
        {
            return _slack(_magnitude(boxes, count, corner));
        }

        static void _pass_init(_separation_pass_t *pass, allocator_t *allocator)
        {
            list_init(&pass->variables, allocator);
            list_init(&pass->constraints, allocator);
            list_init(&pass->solved, allocator);
            list_init(&pass->box, allocator);
        }

        static void _pass_free(_separation_pass_t *pass)
        {
            list_free(&pass->variables);
            list_free(&pass->constraints);
            list_free(&pass->solved);
            list_free(&pass->box);
        }

        void _separate_traced(const separation_box_t *boxes, uint32_t count, const separation_options_t &options, const separation_corner_t *corner, allocator_t *allocator,
                              separation_place_t *out, _separation_trace_t *trace)
        {
            allocator = allocator ? allocator : allocator_default();
            _pass_init(&trace->across, allocator); // the trace is the caller's: on its allocator, never the latch's
            _pass_init(&trace->down, allocator);
            _latch_t latch = {};
            _latch_init(&latch, allocator);
            _separate_level(&latch, boxes, count, _margin(options), _slack(_magnitude(boxes, count, corner)), corner, out, trace);
        }

        void _separation_trace_free(_separation_trace_t *trace)
        {
            _pass_free(&trace->across);
            _pass_free(&trace->down);
        }

        // ---- a graph's levels ------------------------------------------------------------------

        // What the separation sees of a node: its open footprint where it is open and holds one,
        // else its footprint; a frame's its own.
        static void _footprint(const node_description_t &node, float64_t *width, float64_t *height)
        {
            bool open = !node.is_frame && !node.collapsed && (node.open_width != 0.0f || node.open_height != 0.0f);
            *width = (float64_t)(open ? node.open_width : node.width);
            *height = (float64_t)(open ? node.open_height : node.height);
        }

        // The nodes as levels: each node's parent's index (_NONE at the top) and its depth, and every
        // level's nodes in id order - the top's first, then each frame's.
        struct _levels_t
        {
            allocator_t *allocator;
            const node_description_t *nodes;
            uint32_t count;
            uint32_t *parent;
            uint32_t *depth;
            uint32_t *first;           // a node's members start here in `members`, a frame's; the top at `count`
            uint32_t *members;         // node indices, a level after another
            float64_t *width, *height; // the footprints
            float64_t magnitude;
        };

        // A record's index among records in id order, by a binary search; _NONE where it is not there.
        static uint32_t _record_index(const node_description_t *nodes, uint32_t count, uint64_t id)
        {
            uint32_t low = 0;
            uint32_t high = count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (nodes[middle].id < id)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low < count && nodes[low].id == id ? low : _NONE;
        }

        // The levels of the records. **Refused**, false: what was had is the levels' still, for
        // _levels_free.
        static bool _levels_make(const node_description_t *nodes, uint32_t node_count, allocator_t *allocator, _levels_t *levels)
        {
            *levels = {};
            levels->allocator = allocator;
            levels->nodes = nodes;
            levels->count = node_count;
            uint32_t count = levels->count;
            if (!count)
            {
                return true;
            }
            levels->parent = allocate_array<uint32_t>(allocator, count);
            levels->depth = allocate_array<uint32_t>(allocator, count);
            levels->first = allocate_array<uint32_t>(allocator, count + 2);
            levels->members = allocate_array<uint32_t>(allocator, count);
            levels->width = allocate_array<float64_t>(allocator, count);
            levels->height = allocate_array<float64_t>(allocator, count);
            if (!levels->parent || !levels->depth || !levels->first || !levels->members || !levels->width || !levels->height)
            {
                return false;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                const node_description_t &node = levels->nodes[index];
                levels->parent[index] = node.frame.id ? _record_index(nodes, count, node.frame.id) : _NONE;
                levels->depth[index] = _NONE;
                _footprint(node, &levels->width[index], &levels->height[index]);
                levels->magnitude = maximum(levels->magnitude, maximum(fabs(node.x) + levels->width[index], fabs(node.y) + levels->height[index]));
            }
            // depth: a chain of frames walked up to a node whose depth is known, then written down it
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t walk = index;
                uint32_t steps = 0;
                while (walk != _NONE && levels->depth[walk] == _NONE)
                {
                    walk = levels->parent[walk];
                    steps++;
                }
                uint32_t base = walk == _NONE ? 0 : levels->depth[walk] + 1;
                walk = index;
                for (uint32_t step = 0; step < steps; step++)
                {
                    levels->depth[walk] = base + steps - 1 - step;
                    walk = levels->parent[walk];
                }
            }
            // members grouped by parent: a frame's at its own index, the top's at `count`
            memset(levels->first, 0, sizeof(uint32_t) * (count + 2));
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t parent = levels->parent[index] == _NONE ? count : levels->parent[index];
                levels->first[parent + 1]++;
            }
            for (uint32_t index = 0; index < count + 1; index++)
            {
                levels->first[index + 1] += levels->first[index];
            }
            uint32_t *fill = allocate_array<uint32_t>(allocator, count + 1);
            if (!fill)
            {
                return false;
            }
            memcpy(fill, levels->first, sizeof(uint32_t) * (count + 1));
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t parent = levels->parent[index] == _NONE ? count : levels->parent[index];
                levels->members[fill[parent]++] = index;
            }
            free(allocator, fill, sizeof(uint32_t) * (count + 1));
            return true;
        }

        static void _levels_free(_levels_t *levels)
        {
            uint32_t count = levels->count;
            if (!count)
            {
                return;
            }
            allocator_t *allocator = levels->allocator; // each array freed whether it came or not: a refused one is null
            free(allocator, levels->parent, sizeof(uint32_t) * count);
            free(allocator, levels->depth, sizeof(uint32_t) * count);
            free(allocator, levels->first, sizeof(uint32_t) * (count + 2));
            free(allocator, levels->members, sizeof(uint32_t) * count);
            free(allocator, levels->width, sizeof(float64_t) * count);
            free(allocator, levels->height, sizeof(float64_t) * count);
        }

        // ---- the plan ----------------------------------------------------------------------------

        struct _ordered_t
        {
            uint32_t depth;
            uint64_t id;
            uint32_t index;
        };

        static int _deepest_first(const void *first, const void *second)
        {
            const _ordered_t *a = (const _ordered_t *)first;
            const _ordered_t *b = (const _ordered_t *)second;
            if (a->depth != b->depth)
            {
                return a->depth > b->depth ? -1 : 1;
            }
            return a->id < b->id ? -1 : (a->id > b->id ? 1 : 0);
        }

        // What a side lacks to hold its members: nothing where it lacks no more than what is met, so a
        // frame a separation grew, separated again, grows no further by the rounding of its edge.
        static float64_t _lacking(float64_t lack, float64_t slack)
        {
            return lack > slack ? lack : 0.0;
        }

        // A size grown to hold what it was asked to, as a float32 no smaller.
        static float32_t _size_up(float64_t size)
        {
            float32_t rounded = (float32_t)size;
            if ((float64_t)rounded < size)
            {
                rounded = nextafterf(rounded, INFINITY);
            }
            return rounded;
        }

        // A frame's size from its near edge, `low`, to the far edge it must reach, `high`: rounded up, and
        // up again until the float64 sum a record is read with reaches it. A size made of the growths
        // rounds at the size's magnitude while the near edge rounds at its own, so a frame grown on one
        // side alone came short on the other by an ulp; reached, the other edge stands or goes out.
        static float32_t _size_reaching(float64_t low, float64_t high)
        {
            float32_t size = _size_up(high - low);
            while (low + (float64_t)size < high)
            {
                size = nextafterf(size, INFINITY);
            }
            return size;
        }

        // **The plan, over records**: a graph's node and joint records in id order, as its lists hold
        // them - the graph's doors hand their own, which hold together by the value's invariants, and
        // the records door hands what it was given once it has asked them to (_records_refused).
        // **Refused** - any room of the latch's, or `out`'s own - false with `out` at the length it had and
        // the report emptied: nothing planned is answered, so nothing between two plans is placed.
        static bool _plan(const node_description_t *nodes, uint32_t node_count, const joint_description_t *joints, uint32_t joint_count, const node_t *held, uint32_t held_count,
                          const separation_options_t &options, _latch_t *latch, list_t<separation_move_t> *out, _separation_report_t *report)
        {
            allocator_t *allocator = &latch->rooms;
            _levels_t levels = {};
            bool whole = _levels_make(nodes, node_count, allocator, &levels);
            uint32_t count = levels.count;
            if (!count || !whole)
            {
                _levels_free(&levels);
                return whole && !latch->refused;
            }
            float64_t margin = _margin(options);
            float64_t header = options.header > 0.0f ? (float64_t)options.header : 0.0;
            float64_t slack = _slack(levels.magnitude);
            // each node's box as its level sees it - a frame's grown - and where its level puts it
            float64_t *box_x = allocate_array<float64_t>(allocator, count);
            float64_t *box_y = allocate_array<float64_t>(allocator, count);
            float32_t *box_width = allocate_array<float32_t>(allocator, count);
            float32_t *box_height = allocate_array<float32_t>(allocator, count);
            float64_t *placed_x = allocate_array<float64_t>(allocator, count);
            float64_t *placed_y = allocate_array<float64_t>(allocator, count);
            bool *fixed = allocate_array<bool>(allocator, count); // held or pinned
            bool *holds = allocate_array<bool>(allocator, count); // a frame holding a held or pinned node at any depth
            whole = box_x && box_y && box_width && box_height && placed_x && placed_y && fixed && holds;
            for (uint32_t index = 0; whole && index < count; index++)
            {
                const node_description_t &node = nodes[index];
                box_x[index] = node.x;
                box_y[index] = node.y;
                box_width[index] = node.is_frame ? node.width : (float32_t)levels.width[index];
                box_height[index] = node.is_frame ? node.height : (float32_t)levels.height[index];
                placed_x[index] = node.x;
                placed_y[index] = node.y;
                fixed[index] = node.pinned;
                holds[index] = false;
            }
            for (uint32_t index = 0; whole && index < held_count; index++)
            {
                uint32_t found = _record_index(nodes, count, held[index].id);
                if (found != _NONE)
                {
                    fixed[found] = true;
                }
            }
            // a frame holds what its members are or hold: deepest first, so a member frame is decided
            list_t<_ordered_t> frames = {};
            list_init(&frames, allocator);
            whole = whole && list_reserve(&frames, count);
            for (uint32_t index = 0; whole && index < count; index++)
            {
                if (nodes[index].is_frame)
                {
                    list_push_reserved(&frames) = _ordered_t{levels.depth[index], nodes[index].id, index};
                }
            }
            if (whole && frames.length > 1)
            {
                qsort(frames.data, frames.length, sizeof(_ordered_t), _deepest_first);
            }
            for (uint32_t step = 0; whole && step < frames.length; step++)
            {
                uint32_t frame = frames.data[step].index;
                for (uint32_t at = levels.first[frame]; at < levels.first[frame + 1]; at++)
                {
                    uint32_t member = levels.members[at];
                    holds[frame] = holds[frame] || fixed[member] || holds[member];
                }
            }
            // `boxes` and `places` are read by a member's place in its level: both rooms each level, or no level is
            // separated. Both are the latch's, so these asks are an early exit under its rule, not the
            // guard: `_separate_level` writes `places` only with the latch whole, and a level it refused breaks the walk
            // below before `places` is read
            list_t<separation_box_t> boxes = {};
            list_init(&boxes, allocator);
            list_t<separation_place_t> places = {};
            list_init(&places, allocator);
            // **each level**: every frame's members innermost first, the frame grown after, then the top
            for (uint32_t step = 0; whole && step <= frames.length; step++)
            {
                uint32_t frame = step < frames.length ? frames.data[step].index : _NONE;
                uint32_t level = frame == _NONE ? count : frame;
                uint32_t members = levels.first[level + 1] - levels.first[level];
                list_clear(&boxes);
                if (!list_reserve(&boxes, members) || !list_resize(&places, members))
                {
                    whole = false;
                    break;
                }
                for (uint32_t at = levels.first[level]; at < levels.first[level + 1]; at++)
                {
                    uint32_t member = levels.members[at];
                    bool fixed_here = fixed[member] || holds[member];
                    list_push_reserved(&boxes) = separation_box_t{nodes[member].id, box_x[member], box_y[member], (float64_t)box_width[member], (float64_t)box_height[member], fixed_here};
                }
                separation_corner_t corner = {};
                bool cornered = frame != _NONE && nodes[frame].pinned;
                if (cornered)
                {
                    corner = separation_corner_t{nodes[frame].x, nodes[frame].y + header};
                }
                if (!_separate_level(latch, boxes.data, boxes.length, margin, slack, cornered ? &corner : nullptr, places.data, nullptr))
                {
                    whole = false;
                    break;
                }
                for (uint32_t box = 0; report && box < boxes.length; box++)
                {
                    // the report is the caller's, on `out`'s allocator: each push asked
                    if ((places.data[box].trapped_x && !list_push(&report->trapped_across, boxes.data[box].id)) ||
                        (places.data[box].trapped_y && !list_push(&report->trapped_down, boxes.data[box].id)) || (boxes.data[box].fixed && !list_push(&report->fixed, boxes.data[box].id)))
                    {
                        whole = false;
                    }
                }
                float64_t left = INFINITY, top = INFINITY, right = -INFINITY, bottom = -INFINITY;
                for (uint32_t at = levels.first[level]; at < levels.first[level + 1]; at++)
                {
                    uint32_t member = levels.members[at];
                    const separation_place_t &place = places.data[at - levels.first[level]];
                    placed_x[member] = place.x;
                    placed_y[member] = place.y;
                    left = minimum(left, place.x - margin);
                    top = minimum(top, place.y - margin - header);
                    right = maximum(right, place.x + (float64_t)box_width[member] + margin);
                    bottom = maximum(bottom, place.y + (float64_t)box_height[member] + margin);
                }
                if (frame == _NONE || !members)
                {
                    continue;
                }
                // **the frame grown** to hold each member the margin inside it and clear of its header
                // - a pinned frame right and down alone - each side by what it lacks, so a frame that
                // lacks nothing keeps its numbers to the bit
                const node_description_t &record = nodes[frame];
                float64_t grow_left = record.pinned ? 0.0 : _lacking(record.x - left, slack);
                float64_t grow_top = record.pinned ? 0.0 : _lacking(record.y - top, slack);
                float64_t grow_right = _lacking(right - (record.x + (float64_t)record.width), slack);
                float64_t grow_bottom = _lacking(bottom - (record.y + (float64_t)record.height), slack);
                if (grow_left > 0.0 || grow_right > 0.0)
                {
                    box_x[frame] = record.x - grow_left;
                    box_width[frame] = _size_reaching(box_x[frame], grow_right > 0.0 ? right : record.x + (float64_t)record.width);
                }
                if (grow_top > 0.0 || grow_bottom > 0.0)
                {
                    box_y[frame] = record.y - grow_top;
                    box_height[frame] = _size_reaching(box_y[frame], grow_bottom > 0.0 ? bottom : record.y + (float64_t)record.height);
                }
                placed_x[frame] = box_x[frame];
                placed_y[frame] = box_y[frame];
            }
            // **where everything stands**: a node where its level put it, carried by every frame above it
            // by what its level moved that frame
            float64_t *carry_x = allocate_array<float64_t>(allocator, count);
            float64_t *carry_y = allocate_array<float64_t>(allocator, count);
            whole = whole && carry_x && carry_y;
            for (uint32_t step = frames.length; whole && step > 0;)
            {
                step--;
                uint32_t frame = frames.data[step].index; // shallowest first
                uint32_t parent = levels.parent[frame];
                float64_t above_x = parent == _NONE ? 0.0 : carry_x[parent];
                float64_t above_y = parent == _NONE ? 0.0 : carry_y[parent];
                carry_x[frame] = (placed_x[frame] - box_x[frame]) + above_x;
                carry_y[frame] = (placed_y[frame] - box_y[frame]) + above_y;
            }
            // the moves: a node's or a joint's each at most - their room first
            list_t<separation_move_t> moves = {};
            list_init(&moves, allocator);
            whole = whole && list_reserve(&moves, count + joint_count);
            for (uint32_t index = 0; whole && index < count; index++)
            {
                const node_description_t &node = nodes[index];
                uint32_t parent = levels.parent[index];
                float64_t x = placed_x[index];
                float64_t y = placed_y[index];
                if (parent != _NONE && carry_x[parent] != 0.0)
                {
                    x += carry_x[parent];
                }
                if (parent != _NONE && carry_y[parent] != 0.0)
                {
                    y += carry_y[parent];
                }
                float32_t width = node.is_frame ? box_width[index] : node.width;
                float32_t height = node.is_frame ? box_height[index] : node.height;
                if (x != node.x || y != node.y || width != node.width || height != node.height)
                {
                    list_push_reserved(&moves) = separation_move_t{node.id, x + 0.0, y + 0.0, width, height}; // + 0.0: no -0.0 written
                }
            }
            uint32_t node_moves = moves.length;
            for (uint32_t index = 0; whole && index < joint_count; index++)
            {
                const joint_description_t &joint = joints[index];
                uint32_t frame = joint.frame.id ? _record_index(nodes, count, joint.frame.id) : _NONE;
                if (frame == _NONE)
                {
                    continue;
                }
                float64_t dx = carry_x[frame];
                float64_t dy = carry_y[frame];
                if (dx != 0.0 || dy != 0.0)
                {
                    float64_t x = dx != 0.0 ? joint.x + dx : joint.x;
                    float64_t y = dy != 0.0 ? joint.y + dy : joint.y;
                    list_push_reserved(&moves) = separation_move_t{joint.id, x + 0.0, y + 0.0, 0.0f, 0.0f};
                }
            }
            // in id order: the nodes' and the joints' each are, so a merge - into `out` whole or not at all, its room first
            whole = whole && !latch->refused && list_reserve_more(out, moves.length);
            uint32_t from_nodes = 0;
            uint32_t from_joints = node_moves;
            while (whole && (from_nodes < node_moves || from_joints < moves.length))
            {
                bool take_node = from_joints >= moves.length || (from_nodes < node_moves && moves.data[from_nodes].id < moves.data[from_joints].id);
                list_push_reserved(out) = moves.data[take_node ? from_nodes++ : from_joints++];
            }
            if (!whole && report)
            {
                list_clear(&report->trapped_across);
                list_clear(&report->trapped_down);
                list_clear(&report->fixed);
            }
            list_free(&moves);
            free(allocator, carry_x, sizeof(float64_t) * count);
            free(allocator, carry_y, sizeof(float64_t) * count);
            list_free(&places);
            list_free(&boxes);
            list_free(&frames);
            free(allocator, box_x, sizeof(float64_t) * count);
            free(allocator, box_y, sizeof(float64_t) * count);
            free(allocator, box_width, sizeof(float32_t) * count);
            free(allocator, box_height, sizeof(float32_t) * count);
            free(allocator, placed_x, sizeof(float64_t) * count);
            free(allocator, placed_y, sizeof(float64_t) * count);
            free(allocator, fixed, sizeof(bool) * count);
            free(allocator, holds, sizeof(bool) * count);
            _levels_free(&levels);
            return whole;
        }

        // The graph's door over its own lists: the plan over records, with no records to refuse - its rooms on a latch of
        // its own, over `allocator`.
        static bool _plan_graph(const graph_t &graph, const node_t *held, uint32_t held_count, const separation_options_t &options, allocator_t *allocator, list_t<separation_move_t> *out,
                                _separation_report_t *report)
        {
            uint32_t node_count = 0;
            uint32_t joint_count = 0;
            const node_description_t *nodes = node_list(graph, &node_count);
            const joint_description_t *joints = joint_list(graph, &joint_count);
            _latch_t latch = {};
            _latch_init(&latch, allocator);
            return _plan(nodes, node_count, joints, joint_count, held, held_count, options, &latch, out, report);
        }

        bool separation_plan(const graph_t &graph, const node_t *held, uint32_t held_count, const separation_options_t &options, list_t<separation_move_t> *out)
        {
            allocator_t *allocator = out->allocator ? out->allocator : (graph.allocator ? graph.allocator : allocator_default());
            return _plan_graph(graph, held, held_count, options, allocator, out, nullptr);
        }

        // **What records no graph could hold are**, asked in O(n) before anything is planned: the
        // depth walk follows frames upward and a cycle would never end it. Null where they hold together.
        static const char *_records_refused(const node_description_t *nodes, uint32_t node_count, const joint_description_t *joints, uint32_t joint_count, allocator_t *allocator)
        {
            for (uint32_t index = 0; index < node_count; index++)
            {
                if (!nodes[index].id)
                {
                    return "a node's id is 0";
                }
                if (index && nodes[index].id <= nodes[index - 1].id)
                {
                    return "the nodes are not in increasing id order";
                }
            }
            for (uint32_t index = 0; index < joint_count; index++)
            {
                if (!joints[index].id)
                {
                    return "a joint's id is 0";
                }
                if (index && joints[index].id <= joints[index - 1].id)
                {
                    return "the joints are not in increasing id order";
                }
            }
            // one id space: an id is a node's or a joint's, never both - the moves are merged in id order
            for (uint32_t node = 0, joint = 0; node < node_count && joint < joint_count;)
            {
                if (nodes[node].id == joints[joint].id)
                {
                    return "an id is a node's and a joint's";
                }
                if (nodes[node].id < joints[joint].id)
                {
                    node++;
                }
                else
                {
                    joint++;
                }
            }
            for (uint32_t index = 0; index < node_count; index++)
            {
                uint64_t frame = nodes[index].frame.id;
                uint32_t found = frame ? _record_index(nodes, node_count, frame) : _NONE;
                if (frame && (found == _NONE || !nodes[found].is_frame))
                {
                    return "a node's frame is not among the records, or is no frame";
                }
            }
            for (uint32_t index = 0; index < joint_count; index++)
            {
                uint64_t frame = joints[index].frame.id;
                uint32_t found = frame ? _record_index(nodes, node_count, frame) : _NONE;
                if (frame && (found == _NONE || !nodes[found].is_frame))
                {
                    return "a joint's frame is not among the records, or is no frame";
                }
            }
            // no cycle of frames: each walk upward marks its way and stops where a walk already ended,
            // so every record is walked once - and one met again on the way it is walking is a cycle
            const char *refused = nullptr;
            if (node_count)
            {
                uint8_t *mark = allocate_array<uint8_t>(allocator, node_count); // 0 not walked, 1 on this walk, 2 done
                if (!mark)
                {
                    return nullptr; // refused: not judged - the latch has it, and the door ends before any plan
                }
                memset(mark, 0, node_count);
                for (uint32_t index = 0; index < node_count && !refused; index++)
                {
                    uint32_t walk = index;
                    while (walk != _NONE && mark[walk] == 0)
                    {
                        mark[walk] = 1;
                        walk = nodes[walk].frame.id ? _record_index(nodes, node_count, nodes[walk].frame.id) : _NONE;
                    }
                    if (walk != _NONE && mark[walk] == 1)
                    {
                        refused = "the frames are in a cycle";
                    }
                    for (walk = index; walk != _NONE && mark[walk] == 1;)
                    {
                        mark[walk] = 2;
                        walk = nodes[walk].frame.id ? _record_index(nodes, node_count, nodes[walk].frame.id) : _NONE;
                    }
                }
                free(allocator, mark, node_count);
            }
            return refused;
        }

        bool separation_plan(const node_description_t *nodes, uint32_t node_count, const joint_description_t *joints, uint32_t joint_count, const node_t *held, uint32_t held_count,
                             const separation_options_t &options, list_t<separation_move_t> *out)
        {
            allocator_t *allocator = out->allocator ? out->allocator : allocator_default();
            _latch_t latch = {};
            _latch_init(&latch, allocator);
            const char *refused = _records_refused(nodes, node_count, joints, joint_count, &latch.rooms);
            if (refused)
            {
                set_error("diagram::separation_plan: refused: %s", refused);
                return false;
            }
            if (latch.refused)
            {
                return false; // the records' walk's room: not judged, so nothing planned
            }
            return _plan(nodes, node_count, joints, joint_count, held, held_count, options, &latch, out, nullptr);
        }

        bool _separation_plan_reported(const graph_t &graph, const node_t *held, uint32_t held_count, const separation_options_t &options, list_t<separation_move_t> *out,
                                       _separation_report_t *report)
        {
            allocator_t *allocator = out->allocator ? out->allocator : (graph.allocator ? graph.allocator : allocator_default());
            list_init(&report->trapped_across, allocator);
            list_init(&report->trapped_down, allocator);
            list_init(&report->fixed, allocator);
            return _plan_graph(graph, held, held_count, options, allocator, out, report);
        }

        // **A refused plan makes no edit**: false, the graph as it was. `_place`'s own rooms are the graph
        // edits'.
        bool separate(graph_t *graph, const node_t *held, uint32_t held_count, const separation_options_t &options, list_t<edit_t> *edits)
        {
            allocator_t *allocator = graph->allocator ? graph->allocator : allocator_default();
            list_t<separation_move_t> moves = {};
            list_init(&moves, allocator);
            bool planned = _plan_graph(*graph, held, held_count, options, allocator, &moves, nullptr);
            if (planned)
            {
                _place(graph, moves.data, moves.length, options.flow, edits);
            }
            list_free(&moves);
            return planned;
        }

        // ---- the query -----------------------------------------------------------------------------

        struct _swept_t
        {
            float64_t x, y, right, bottom;
            uint64_t id;
        };

        static int _swept_order(const void *first, const void *second)
        {
            const _swept_t *a = (const _swept_t *)first;
            const _swept_t *b = (const _swept_t *)second;
            if (a->x != b->x)
            {
                return a->x < b->x ? -1 : 1;
            }
            return a->id < b->id ? -1 : (a->id > b->id ? 1 : 0);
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

        // **Whole or none**: its scratch on a latch of its own, every push into `out` asked; refused, false
        // with `out` at the length it had.
        bool node_overlaps(const graph_t &graph, float32_t margin, list_t<overlap_t> *out)
        {
            allocator_t *backing = out->allocator ? out->allocator : (graph.allocator ? graph.allocator : allocator_default());
            _latch_t latch = {};
            _latch_init(&latch, backing);
            allocator_t *allocator = &latch.rooms;
            uint32_t node_count = 0;
            const node_description_t *nodes = node_list(graph, &node_count);
            _levels_t levels = {};
            bool whole = _levels_make(nodes, node_count, allocator, &levels);
            uint32_t count = levels.count;
            if (!count || !whole)
            {
                _levels_free(&levels);
                return whole;
            }
            // nearer than the margin by more than what the solver calls met
            float64_t nearer = (float64_t)margin - _slack(levels.magnitude);
            uint32_t first_out = out->length;
            list_t<_swept_t> swept = {};
            list_init(&swept, allocator);
            whole = list_reserve(&swept, count); // a level's members, at most every node
            for (uint32_t level = 0; whole && level <= count; level++)
            {
                if (level < count && !levels.nodes[level].is_frame)
                {
                    continue;
                }
                list_clear(&swept);
                for (uint32_t at = levels.first[level]; at < levels.first[level + 1]; at++)
                {
                    uint32_t member = levels.members[at];
                    const node_description_t &node = levels.nodes[member];
                    list_push_reserved(&swept) = _swept_t{node.x, node.y, node.x + levels.width[member], node.y + levels.height[member], node.id};
                }
                if (swept.length > 1)
                {
                    qsort(swept.data, swept.length, sizeof(_swept_t), _swept_order);
                }
                for (uint32_t index = 0; whole && index < swept.length; index++)
                {
                    const _swept_t &a = swept.data[index];
                    for (uint32_t other = index + 1; other < swept.length; other++)
                    {
                        const _swept_t &b = swept.data[other];
                        if (b.x - a.right >= nearer)
                        {
                            break; // every box after stands at least as far across
                        }
                        float64_t gap_x = maximum(a.x, b.x) - minimum(a.right, b.right);
                        float64_t gap_y = maximum(a.y, b.y) - minimum(a.bottom, b.bottom);
                        if (gap_x < nearer && gap_y < nearer && !list_push(out, overlap_t{overlap_kind_t::nodes, minimum(a.id, b.id), maximum(a.id, b.id)}))
                        {
                            whole = false;
                            break;
                        }
                    }
                }
            }
            list_free(&swept);
            _levels_free(&levels);
            if (!whole)
            {
                list_truncate(out, first_out);
                return false;
            }
            uint32_t added = out->length - first_out;
            if (added > 1)
            {
                qsort(out->data + first_out, added, sizeof(overlap_t), _overlap_order);
            }
            return true;
        }
    } // namespace diagram
} // namespace pyco
