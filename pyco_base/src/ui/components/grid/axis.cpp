// pyco_base/src/ui/components/grid/axis.cpp - the prefix sum is over the resized
// entries, not over the entries.
//
// This is the file the whole grid rests on. A grid has to answer four questions about an axis
// of a billion entries - where does entry i start, which entry is at point y, which entries does a
// viewport intersect, and which is the next visible one - in a time that does not depend on a
// billion. It does that by storing only the entries whose size *differs* from the axis's default
// and summing over those:
//
//     position(i) = i * default + sum of (size(o) - default) for every override o with o.index < i
//
// so a million rows nobody resized cost no memory at all and one multiply to address, and k in
// every complexity below is the number of entries an app has resized or hidden - never the number
// of rows. The sum is a Fenwick tree over the override array, which is what makes the second term
// O(log k) rather than a walk. (`grid_axis_at` is O(log^2 k) and not O(log k), stated exactly
// because it is the one that is not: its bisection over the overrides asks the prefix sum at each
// probe. At the capacity case's two thousand overrides that is eleven probes of eleven steps, and
// buying the square back would mean a descent through the tree itself - a second traversal to keep
// in step with the first for a cost nothing has measured.)
//
// The inverse searches the overrides too, and not the entries: between two consecutive overrides
// every entry is exactly `default_size` tall, so the index inside a gap is arithmetic. No step of
// grid_axis_at depends on `count`, which is the property the capacity case asserts by counting
// probes at a thousand, a million and a billion entries and finding the same number.
//
// Context-free arithmetic - no builder, no context, nothing drawn - so all of it is checked
// headlessly, and a tool with no ui at all can lay out a sheet with it.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        float32_t _axis_default(const grid_axis_t &axis)
        {
            // Never 0: an axis whose default a grid_view has not resolved yet still has to answer,
            // and the inverse divides by this.
            return axis.default_size > 0.0f ? axis.default_size : GRID_DEFAULT_SIZE;
        }

        float32_t _axis_minimum(const grid_axis_t &axis)
        {
            return axis.minimum_size > 0.0f ? axis.minimum_size : GRID_MINIMUM_SIZE;
        }

        // The lowest set bit, which is how a Fenwick tree walks. Written without a signed
        // conversion: `-(int32_t)slot` is the usual spelling and is a trap at 0x80000000.
        static uint32_t _low_bit(uint32_t value)
        {
            return value & (~value + 1u);
        }

        static float64_t _override_delta(const grid_axis_override_t &entry, float32_t default_size)
        {
            float32_t size = entry.hidden ? 0.0f : entry.size;
            return (float64_t)size - (float64_t)default_size;
        }

        uint32_t _axis_lower_bound(const grid_axis_t &axis, uint32_t index)
        {
            uint32_t low = 0;
            uint32_t high = axis.overrides.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (axis.overrides.data[middle].index < index)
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

        // The override at exactly `index`, or the override count when there is none.
        static uint32_t _override_at(const grid_axis_t &axis, uint32_t index)
        {
            uint32_t slot = _axis_lower_bound(axis, index);
            if (slot < axis.overrides.length && axis.overrides.data[slot].index == index)
            {
                return slot;
            }
            return axis.overrides.length;
        }

        static void _axis_lists(grid_axis_t *axis)
        {
            if (!axis->allocator)
            {
                axis->allocator = allocator_default();
            }
            if (!axis->overrides.allocator)
            {
                axis->overrides.allocator = axis->allocator;
            }
            if (!axis->_tree.allocator)
            {
                axis->_tree.allocator = axis->allocator;
            }
        }

        // **Keyed on everything it derives from**, which is the override array *and* the default:
        // the tree holds `size - default` per override, so a default that moves makes every delta
        // in it a delta against a number that is gone. Nothing an app does to `default_size` passes
        // through a mutator that could mark the tree stale - and grid_view writing a resolved
        // default over a 0 on its first frame is exactly that happening - so the tree remembers
        // what it was built against rather than trusting a flag somebody else must set. The fold
        // index's rule, said for a second derived structure.
        bool _axis_ensure_tree(grid_axis_t *axis)
        {
            uint32_t count = axis->overrides.length;
            float32_t default_size = _axis_default(*axis);
            if (!axis->_tree_stale && axis->_tree.length == count && axis->_tree_default == default_size)
            {
                return true;
            }
            _axis_lists(axis);
            if (!list_resize(&axis->_tree, count))
            {
                axis->_tree_stale = true; // never read, never added to: built when its room is had
                if (!axis->_tree_refused)
                {
                    // Said once, not at every query: a grid frame asks the prefix for every visible row and column.
                    set_error("ui: grid: the room for an axis's prefix tree of %u overrides was refused: its positions are summed from the overrides", count);
                    axis->_tree_refused = true;
                }
                return false;
            }
            // A Fenwick tree, 1-based over the array: tree[i] holds the sum of the deltas in the
            // range it covers. Built in place in O(k) - each node pushed into its parent - rather
            // than by k updates of O(log k).
            for (uint32_t slot = 0; slot < count; slot++)
            {
                axis->_tree.data[slot] = _override_delta(axis->overrides.data[slot], default_size);
            }
            for (uint32_t slot = 1; slot <= count; slot++)
            {
                uint32_t parent = slot + _low_bit(slot);
                if (parent <= count)
                {
                    axis->_tree.data[parent - 1] += axis->_tree.data[slot - 1];
                }
            }
            axis->_tree_default = default_size;
            axis->_tree_stale = false;
            axis->_tree_refused = false; // a later refusal is said again
            return true;
        }

        // The sum of the first `overrides_below` deltas. **The tree's room refused**, the same sum is walked
        // from the override array it is built from - exact, in O(k) for this call - and the tree is built again at the
        // next query. The refusal is said by _axis_ensure_tree, once until a build.
        float64_t _axis_prefix(grid_axis_t *axis, uint32_t overrides_below)
        {
            float64_t sum = 0.0;
            if (!_axis_ensure_tree(axis))
            {
                float32_t default_size = _axis_default(*axis);
                for (uint32_t slot = 0; slot < overrides_below && slot < axis->overrides.length; slot++)
                {
                    sum += _override_delta(axis->overrides.data[slot], default_size);
                }
                return sum;
            }
            uint32_t slot = overrides_below;
            while (slot > 0)
            {
                sum += axis->_tree.data[slot - 1];
                slot -= _low_bit(slot);
            }
            return sum;
        }

        // One delta changed in place: the tree stays current, which is what a resize drag needs.
        static void _axis_tree_add(grid_axis_t *axis, uint32_t slot, float64_t change)
        {
            if (axis->_tree_stale || axis->_tree_default != _axis_default(*axis))
            {
                return; // it is about to be rebuilt from the array, which already holds the change
            }
            uint32_t count = axis->_tree.length;
            for (uint32_t node = slot + 1; node <= count; node += _low_bit(node))
            {
                axis->_tree.data[node - 1] += change;
            }
        }

        // ---- the mutators --------------------------------------------------------------------

        // Null, the axis as it was, when the room is refused: `list_insert` has it before anything moves.
        static grid_axis_override_t *_axis_insert(grid_axis_t *axis, uint32_t index)
        {
            _axis_lists(axis);
            uint32_t slot = _axis_lower_bound(*axis, index);
            grid_axis_override_t *entry = list_insert(&axis->overrides, slot, grid_axis_override_t{index, _axis_default(*axis), false});
            if (!entry)
            {
                set_error("ui: grid: the room for an axis's override at %u was refused: the axis is as it was", index);
                return nullptr;
            }
            axis->_tree_stale = true; // the tree is defined by the indices it covers
            return entry;
        }

        // A size of 0 **is** hiding, and goes through the hidden flag rather than storing a zero.
        // Otherwise the two ways of making an entry take no room produce two different records -
        // one that gives its size back when it is shown and one that has forgotten it - and the
        // header's claim that hiding and resizing are one mechanism would be false for the path
        // nobody tested. It is also what a sheet format means by a row height of zero.
        bool grid_axis_set_size(grid_axis_t *axis, uint32_t index, float32_t size)
        {
            if (!axis)
            {
                return true;
            }
            if (size <= 0.0f)
            {
                return grid_axis_show(axis, index, index + 1, false);
            }
            float32_t default_size = _axis_default(*axis);
            uint32_t slot = _override_at(*axis, index);
            if (slot < axis->overrides.length)
            {
                grid_axis_override_t *entry = &axis->overrides.data[slot];
                float64_t before = _override_delta(*entry, default_size);
                entry->size = size;
                entry->hidden = false; // a size is what "set this to 20 points" means
                _axis_tree_add(axis, slot, _override_delta(*entry, default_size) - before);
                return true;
            }
            grid_axis_override_t *entry = _axis_insert(axis, index);
            if (!entry)
            {
                return false;
            }
            entry->size = size;
            return true;
        }

        // **A splice's room, had before anything moves**. A range of `added` entries holds at most that many
        // overrides, one an index, so a splice never shortens the array; refused: false, said, the axis as it was.
        static bool _axis_splice_room(grid_axis_t *axis, uint32_t length)
        {
            PYCO_ASSERT(length >= axis->overrides.length);
            if (list_resize(&axis->overrides, length))
            {
                return true;
            }
            set_error("ui: grid: the room for an axis's %u overrides was refused: the axis is as it was", length);
            return false;
        }

        // One splice rather than a set per entry: the overrides inside the range are replaced and
        // the tail moves once, so this is O(k + range) instead of the O(k * range) that inserting
        // one at a time would cost - the shape a header's "make these five columns the same width"
        // takes, and the one a person hiding a block of rows takes.
        bool grid_axis_set_range_size(grid_axis_t *axis, uint32_t begin, uint32_t end, float32_t size)
        {
            if (!axis || end <= begin)
            {
                return true;
            }
            if (size <= 0.0f)
            {
                return grid_axis_show(axis, begin, end, false); // a size of 0 is hiding, for a run as for one
            }
            _axis_lists(axis);
            uint32_t low = _axis_lower_bound(*axis, begin);
            uint32_t high = _axis_lower_bound(*axis, end);
            uint32_t replaced = high - low;
            uint32_t added = end - begin;
            uint32_t was = axis->overrides.length;
            uint32_t tail = was - high;
            if (!_axis_splice_room(axis, was - replaced + added))
            {
                return false;
            }
            if (tail && added != replaced)
            {
                memmove((void *)&axis->overrides.data[low + added], (void *)&axis->overrides.data[high],
                        tail * sizeof(grid_axis_override_t));
            }
            for (uint32_t offset = 0; offset < added; offset++)
            {
                axis->overrides.data[low + offset] = {begin + offset, size, false};
            }
            axis->_tree_stale = true;
            return true;
        }

        void grid_axis_reset(grid_axis_t *axis, uint32_t index)
        {
            if (!axis)
            {
                return;
            }
            uint32_t slot = _override_at(*axis, index);
            if (slot < axis->overrides.length)
            {
                list_remove_ordered(&axis->overrides, slot);
                axis->_tree_stale = true;
            }
        }

        void grid_axis_reset_all(grid_axis_t *axis)
        {
            if (!axis)
            {
                return;
            }
            list_clear(&axis->overrides);
            axis->_tree_stale = true;
        }

        // **One splice, exactly as `grid_axis_set_range_size` is**, and for the reason that
        // function's own comment gives: inserting one override at a time is O(k) of memmove per
        // entry, so hiding a run costs O(k x range) - and hiding a run is what a *filter* is, the
        // commonest reason a sheet hides anything and the one that does it to a hundred thousand
        // rows at once. It was once written entry by entry, which made the path the
        // header names as the shape to avoid the only one that took it.
        //
        // Showing is not the mirror of hiding and does not splice: an entry with no override is
        // already shown, so only the overrides *inside* the range are touched, and there are at
        // most k of them however long the range is.
        bool grid_axis_show(grid_axis_t *axis, uint32_t begin, uint32_t end, bool shown)
        {
            if (!axis || end <= begin)
            {
                return true;
            }
            float32_t default_size = _axis_default(*axis);
            uint32_t low = _axis_lower_bound(*axis, begin);
            uint32_t high = _axis_lower_bound(*axis, end);
            if (shown)
            {
                for (uint32_t slot = low; slot < high; slot++)
                {
                    grid_axis_override_t *entry = &axis->overrides.data[slot];
                    if (!entry->hidden)
                    {
                        continue;
                    }
                    float64_t before = _override_delta(*entry, default_size);
                    entry->hidden = false;
                    // An entry hidden with no size of its own remembers the default it was hidden
                    // at, which is what makes showing it give back the size it had.
                    if (entry->size <= 0.0f)
                    {
                        entry->size = default_size;
                    }
                    _axis_tree_add(axis, slot, _override_delta(*entry, default_size) - before);
                }
                return true; // nothing grows: showing touches only the overrides already there
            }
            _axis_lists(axis);
            uint32_t replaced = high - low;
            uint32_t added = end - begin;
            uint32_t was = axis->overrides.length;
            uint32_t tail = was - high;
            if (!_axis_splice_room(axis, was - replaced + added))
            {
                return false;
            }
            if (tail && added != replaced)
            {
                memmove((void *)&axis->overrides.data[low + added], (void *)&axis->overrides.data[high],
                        tail * sizeof(grid_axis_override_t));
            }
            // Filled **backwards**, which is what lets the old overrides be read out of the array
            // they are being written over: there are never more of them than there are entries in
            // the range, so the write cursor is always at or ahead of the read cursor and an
            // entry's remembered size survives being hidden a second time.
            uint32_t read = low + replaced;
            for (uint32_t offset = added; offset > 0; offset--)
            {
                uint32_t index = begin + offset - 1;
                float32_t size = default_size;
                if (read > low && axis->overrides.data[read - 1].index == index)
                {
                    read--;
                    size = axis->overrides.data[read].size > 0.0f ? axis->overrides.data[read].size : default_size;
                }
                axis->overrides.data[low + offset - 1] = {index, size, true};
            }
            axis->_tree_stale = true;
            return true;
        }

        void free_grid_axis(grid_axis_t *axis)
        {
            if (!axis)
            {
                return;
            }
            list_free(&axis->overrides);
            list_free(&axis->_tree);
            *axis = {};
        }

        // ---- the reads that need no prefix sum -------------------------------------------------

        float32_t grid_axis_size(const grid_axis_t &axis, uint32_t index)
        {
            uint32_t slot = _override_at(axis, index);
            if (slot < axis.overrides.length)
            {
                const grid_axis_override_t &entry = axis.overrides.data[slot];
                return entry.hidden ? 0.0f : entry.size;
            }
            return _axis_default(axis);
        }

        bool grid_axis_visible(const grid_axis_t &axis, uint32_t index)
        {
            return index < axis.count && grid_axis_size(axis, index) > 0.0f;
        }

        uint32_t grid_axis_next_visible(const grid_axis_t &axis, uint32_t index, int32_t step)
        {
            if (step == 0 || axis.count == 0)
            {
                return axis.count;
            }
            // Every hidden entry is an override, so a hidden run is walked in the override array
            // beside the index rather than entry by entry with a binary search apiece.
            if (step > 0)
            {
                uint32_t next = index + 1;
                if (index >= axis.count || next >= axis.count)
                {
                    return axis.count;
                }
                uint32_t slot = _axis_lower_bound(axis, next);
                while (next < axis.count && slot < axis.overrides.length && axis.overrides.data[slot].index == next)
                {
                    if (!axis.overrides.data[slot].hidden && axis.overrides.data[slot].size > 0.0f)
                    {
                        return next;
                    }
                    next++;
                    slot++;
                }
                return next < axis.count ? next : axis.count;
            }
            if (index == 0 || index > axis.count)
            {
                return axis.count;
            }
            uint32_t previous = index - 1;
            uint32_t slot = _axis_lower_bound(axis, previous + 1); // one past the entry we are on
            while (slot > 0 && axis.overrides.data[slot - 1].index == previous)
            {
                const grid_axis_override_t &entry = axis.overrides.data[slot - 1];
                if (!entry.hidden && entry.size > 0.0f)
                {
                    return previous;
                }
                if (previous == 0)
                {
                    return axis.count;
                }
                previous--;
                slot--;
            }
            return previous;
        }

        // ---- the reads that do -----------------------------------------------------------------

        float64_t grid_axis_position(grid_axis_t *axis, uint32_t index)
        {
            if (!axis)
            {
                return 0.0;
            }
            if (index > axis->count)
            {
                index = axis->count;
            }
            float64_t uniform = (float64_t)index * (float64_t)_axis_default(*axis);
            return uniform + _axis_prefix(axis, _axis_lower_bound(*axis, index));
        }

        float64_t grid_axis_extent(grid_axis_t *axis)
        {
            return axis ? grid_axis_position(axis, axis->count) : 0.0;
        }

        // The near edge of the entry an override names, and the far one.
        static float64_t _override_start(grid_axis_t *axis, uint32_t slot)
        {
            const grid_axis_override_t &entry = axis->overrides.data[slot];
            return (float64_t)entry.index * (float64_t)_axis_default(*axis) + _axis_prefix(axis, slot);
        }

        uint32_t grid_axis_at(grid_axis_t *axis, float64_t position)
        {
            if (!axis || axis->count == 0)
            {
                return axis ? axis->count : 0;
            }
            if (position < 0.0)
            {
                return 0;
            }
            if (position >= grid_axis_extent(axis))
            {
                return axis->count;
            }
            float64_t default_size = (float64_t)_axis_default(*axis);

            // The last override whose own entry begins at or before `position`. The search is over
            // the overrides; what lies between two of them is uniform and is arithmetic.
            uint32_t low = 0;
            uint32_t high = axis->overrides.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (_override_start(axis, middle) <= position)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }

            uint32_t base_index = 0;
            float64_t base_position = 0.0;
            if (low > 0)
            {
                uint32_t slot = low - 1;
                const grid_axis_override_t &entry = axis->overrides.data[slot];
                float64_t start = _override_start(axis, slot);
                float64_t size = entry.hidden ? 0.0 : (float64_t)entry.size;
                if (position < start + size)
                {
                    return entry.index; // inside it - and a hidden entry has no inside
                }
                base_index = entry.index + 1;
                base_position = start + size;
            }

            uint32_t index = base_index + (uint32_t)((position - base_position) / default_size);
            return index < axis->count ? index : axis->count;
        }

        // The **visible** entry whose far edge is exactly `position`, or `count` when nothing ends
        // there. `grid_axis_at` cannot say this: it answers about the entry a point is *inside*,
        // and the far edge of a span is inside nothing - an entry beginning exactly there is not in
        // the span, and the run of hidden entries that may sit at that point is inside nothing
        // either. Written as its own bisection rather than as `grid_axis_at(position - epsilon)`,
        // because a tolerance at a billion points down is a number nobody can name a right value
        // for, and rather than as a walk back over the overrides, because a *filter* leaves one
        // override per hidden entry and the run to walk back over is the filter's own length.
        //
        // The bisection is for the last override beginning **strictly** before `position`, which
        // is therefore never one of the hidden ones sitting at it; everything between that
        // override's far edge and `position` is default-sized, and the entry ending at `position`
        // is arithmetic from there.
        static uint32_t _axis_ends_at(grid_axis_t *axis, float64_t position)
        {
            if (!axis || !axis->count || position <= 0.0)
            {
                return axis ? axis->count : 0;
            }
            float64_t default_size = (float64_t)_axis_default(*axis);
            uint32_t low = 0;
            uint32_t high = axis->overrides.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (_override_start(axis, middle) < position)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            int64_t base_index = -1;  // the entry the gap of default-sized entries follows
            float64_t base_end = 0.0; // ...and where that gap begins
            if (low > 0)
            {
                const grid_axis_override_t &entry = axis->overrides.data[low - 1];
                float64_t start = _override_start(axis, low - 1);
                float64_t size = entry.hidden ? 0.0 : (float64_t)entry.size;
                if (start + size == position)
                {
                    return entry.index; // the override itself ends here
                }
                base_index = (int64_t)entry.index;
                base_end = start + size;
            }
            int64_t steps = (int64_t)((position - base_end) / default_size);
            if (steps <= 0)
            {
                return axis->count; // nothing ends at a point inside the override the bisection found
            }
            int64_t index = base_index + steps;
            return index >= 0 && index < (int64_t)axis->count ? (uint32_t)index : axis->count;
        }

        // The first **visible** entry at or after `index`, and `count` when there is none. A hidden
        // run occupies no position at all, so the point it begins at is the point the entry after it
        // begins at - and `grid_axis_at`, which never answers with a hidden entry, therefore steps
        // over a hundred thousand filtered rows in one O(log^2 k) call rather than one per row.
        //
        // **This is what keeps a filtered sheet's per-frame cost the viewport's.** A window is a
        // range of indices, and hiding a run - which is what a filter is - puts that whole run
        // inside it: walking the range entry by entry made a frame a function of the filter's
        // length rather than of what is on screen, measured at 0.12 ms against 33.8 ms over a
        // quarter of a million hidden rows. Every loop over a
        // window in this component goes through here.
        uint32_t _axis_visible_from(grid_axis_t *axis, uint32_t index)
        {
            if (!axis || index >= axis->count)
            {
                return axis ? axis->count : 0;
            }
            if (grid_axis_size(*axis, index) > 0.0f)
            {
                return index; // the ordinary case, and one binary search
            }
            return grid_axis_at(axis, grid_axis_position(axis, index));
        }

        bool grid_axis_range(grid_axis_t *axis, float64_t from, float64_t to, uint32_t *first, uint32_t *last)
        {
            uint32_t begin = 0;
            uint32_t end = 0;
            bool holds = false;
            if (axis && axis->count && to > from)
            {
                begin = grid_axis_at(axis, from);
                if (begin < axis->count)
                {
                    // `to` is the exclusive far edge, so an entry that *starts* exactly there is
                    // not in the span. Asked as a question about positions rather than with an
                    // epsilon, which would be a tolerance nobody could name a right value for at
                    // a billion points down.
                    //
                    // **A hidden entry intersects nothing**, so the far end is the last *visible*
                    // entry the span reaches and never simply `count - 1` or one index back. A
                    // filter that hides the tail of an axis put every one of those rows in the
                    // window the app is handed by `prepare` - fifty thousand of them, asked for as
                    // though they were on screen.
                    float64_t reach = to < grid_axis_extent(axis) ? to : grid_axis_extent(axis);
                    uint32_t stop = grid_axis_at(axis, reach);
                    if (stop >= axis->count || grid_axis_position(axis, stop) >= reach)
                    {
                        stop = _axis_ends_at(axis, reach);
                    }
                    end = stop >= axis->count || stop < begin ? begin : stop;
                    holds = true;
                }
            }
            if (first)
            {
                *first = holds ? begin : 0;
            }
            if (last)
            {
                *last = holds ? end : 0;
            }
            return holds;
        }
    } // namespace ui
} // namespace pyco
