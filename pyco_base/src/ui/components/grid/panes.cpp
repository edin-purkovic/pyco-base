// pyco_base/src/ui/components/grid/panes.cpp - second half: the bands, and the
// pane grid over them.
//
// A grid's frozen rows, its pinned trailing column, its header strips and its split are not four
// features. They are one: an axis is divided into **bands**, each a contiguous run of entries with
// one scroll behaviour, and the panes are the outer product of the two axes' band lists. A header
// strip is a fixed band that scrolls with the *other* axis and not its own, which is the same
// sentence as "a frozen row" - so the header is not a special case anywhere below, and neither is
// the corner, which is simply the pane where two non-scrolling bands meet.
//
// Two rules are worth knowing before reading it.
//
// A **freeze and a split are mutually exclusive on one axis**. The list has five slots and four
// places, and that is not an accident of sizing: Excel refuses the combination too (turning one on
// clears the other), and allowing it would mean five bands and twenty-five panes for a shape
// nobody has asked for. Asking for both is reported rather than resolved silently, and the freeze
// wins as the commoner of the two.
//
// A **split is a divider and not an entry**. Both scrolling bands carry the axis's whole
// scrollable range and each has an offset of its own, so the upper pane can be at row 500 while
// the lower is at row 900 - which is what a split is for. An entry index could not say that: it
// would either restrict each band to a range, which is a freeze, or move as the panes scrolled,
// which is a divider that will not stay still.
//
// Arithmetic over the axis maps and a region, so all of it is checked headlessly.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        static _grid_band_t *_push_band(_grid_bands_t *out, _grid_band_kind_t kind, _grid_band_slot_t slot, uint32_t begin,
                                        uint32_t end, float32_t extent, float64_t content, bool scrolls)
        {
            // Four by construction - a header, a leading freeze, a scrolling band (two under a
            // split, which excludes a freeze) and a trailing freeze - so this cannot fire unless a
            // fifth is added, and then it must say so rather than drop one silently.
            PYCO_ASSERT(out->count < GRID_MAXIMUM_BANDS);
            if (out->count >= GRID_MAXIMUM_BANDS)
            {
                return nullptr;
            }
            float32_t offset = 0.0f;
            if (out->count)
            {
                const _grid_band_t &previous = out->bands[out->count - 1];
                offset = previous.offset + previous.extent;
            }
            _grid_band_t *band = &out->bands[out->count++];
            *band = {kind, slot, begin, end, offset, extent, content, scrolls};
            return band;
        }

        void _grid_bands(grid_axis_t *axis, const _grid_band_request_t &request, _grid_bands_t *out)
        {
            if (!out)
            {
                return;
            }
            *out = {};
            if (!axis)
            {
                return;
            }
            uint32_t count = axis->count;
            // **A band list divides the room on screen, so all of it is screen points.** The axis
            // map answers in sheet points, which is where the zoom crosses: a frozen run of three
            // columns takes three columns' *drawn* width, or the band is sized for a sheet nobody
            // is looking at - at zoom 2 it clipped half of what it had pinned, and at zoom 0.5 it
            // left a strip of nothing beside them (found with the header bands).
            float32_t zoom = request.zoom > 0.0f ? request.zoom : 1.0f;

            // The frozen counts are clamped rather than refused: an app that asks to freeze more
            // columns than it has is asking for all of them, and a count that shrank under a
            // saved layout must not put the two bands on top of each other.
            // ...and the two of them always leave the scrolling band at least one entry. Freezing
            // *everything* is the other way for data to become unreachable: with no scrolling band
            // there is nothing to scroll, so the entries the frozen band clips away are gone with
            // no gesture that brings them back. Excel refuses to freeze the last row for the same
            // reason. A layout saved against a larger sheet asks for exactly this.
            uint32_t room = count ? count - 1 : 0;
            uint32_t leading = request.frozen_leading < room ? request.frozen_leading : room;
            uint32_t trailing = request.frozen_trailing < room - leading ? request.frozen_trailing : room - leading;

            // A freeze and a split cannot share an axis. Said once, here, so that every consumer
            // of the band list gets the same answer.
            bool wants_split = request.split > 0.0f;
            bool frozen = leading > 0 || trailing > 0;
            if (wants_split && frozen)
            {
                out->conflict = true;
                wants_split = false;
            }

            float32_t region = request.region > 0.0f ? request.region : 0.0f;
            float32_t header = request.header > 0.0f ? request.header : 0.0f;
            if (header > region)
            {
                header = region;
            }
            float32_t body = region - header;

            // What the frozen bands would take, and what they are allowed to. A freeze of a
            // hundred columns in a panel four hundred points wide would leave the body nothing, so
            // the *sum* of the two is capped and the leading one is served first. Nothing is
            // refused and the app's counts are untouched: widening the window restores what it
            // asked for, which is why the cap lives here and not in the caller's state.
            //
            // **The cap takes the band's count with it, and that is the whole of it.** Capping the
            // extent alone leaves the band owning entries it has no room to draw - and a frozen
            // band clips rather than scrolls, so those entries are in no band that can show them
            // and in no band that can be scrolled to them: not drawn, not reachable, with nothing
            // on screen to say they exist. Giving them back to the scrolling band means a freeze
            // quietly stops being a freeze for the entries there is no room for, which is a
            // failure a person can see and undo. The band is then exactly its entries' sum, so a
            // frozen band never clips at all and `content * zoom == extent` is true by
            // construction rather than by the cap happening not to bind - which is what the view
            // leans on when it decides that a frozen pane carries no scrollbar.
            //
            // The count that fits is found by *position* and never by walking entries: between two
            // overrides every entry is the default, so `grid_axis_at` answers in O(log k) whatever
            // the freeze's size, and a pinned run of a hundred columns costs what a pinned run of
            // three costs.
            float32_t allowance = body * GRID_FROZEN_FRACTION;
            float32_t leading_extent = leading ? (float32_t)(grid_axis_position(axis, leading) * (float64_t)zoom) : 0.0f;
            if (leading_extent > allowance)
            {
                // The entry `allowance` falls in cannot fit whole, so the band is everything
                // before it. Never more than was asked for, which a cap must not be able to do.
                // The allowance crosses into sheet points to ask, since that is what the map
                // answers about.
                uint32_t fits = grid_axis_at(axis, (float64_t)allowance / (float64_t)zoom);
                leading = fits < leading ? fits : leading;
                leading_extent = leading ? (float32_t)(grid_axis_position(axis, leading) * (float64_t)zoom) : 0.0f;
            }

            float32_t remaining = allowance - leading_extent;
            if (remaining < 0.0f)
            {
                remaining = 0.0f;
            }
            float64_t axis_extent = grid_axis_extent(axis);
            float32_t trailing_extent =
                trailing ? (float32_t)((axis_extent - grid_axis_position(axis, count - trailing)) * (float64_t)zoom) : 0.0f;
            if (trailing_extent > remaining)
            {
                // The same question from the far end: the first entry that may start the band is
                // the one at `axis_extent - remaining`, and it is only in the band if it starts
                // there or later - one that straddles that point does not fit whole either.
                float64_t earliest = axis_extent - (float64_t)remaining / (float64_t)zoom;
                uint32_t start = grid_axis_at(axis, earliest);
                if (start < count && grid_axis_position(axis, start) < earliest)
                {
                    start++;
                }
                uint32_t fits = count - start;
                trailing = fits < trailing ? fits : trailing;
                trailing_extent =
                    trailing ? (float32_t)((axis_extent - grid_axis_position(axis, count - trailing)) * (float64_t)zoom) : 0.0f;
            }

            // **A frozen band with no room to speak of is abandoned**, and its entries go back to
            // the scrolling band with the rest. This is the same rule as the count cap above and
            // not a second one - it is what that cap comes to when *nothing* fits - but it is
            // written out because the floor is not zero: a band narrower than one entry's own
            // minimum shows nothing worth pinning, and a sliver of a column reads as a drawing
            // mistake rather than as a freeze. In **screen** points like the rest of the division,
            // so what is abandoned is what would be too small to look at rather than too small in
            // a sheet coordinate nobody sees.
            if (leading_extent < GRID_MINIMUM_SIZE)
            {
                leading = 0;
                leading_extent = 0.0f;
            }
            if (trailing_extent < GRID_MINIMUM_SIZE)
            {
                trailing = 0;
                trailing_extent = 0.0f;
            }

            float32_t scrolling = body - leading_extent - trailing_extent;
            if (scrolling < 0.0f)
            {
                scrolling = 0.0f;
            }

            // The scrolling bands show everything the frozen ones do not, and a split's two bands
            // both show all of it.
            uint32_t scroll_begin = leading;
            uint32_t scroll_end = count - trailing;
            // In **sheet** points, unlike every extent here: it is a length of the axis and not of
            // the region, which is what lets one band list serve a zoom that changes under it.
            float64_t scroll_content = grid_axis_position(axis, scroll_end) - grid_axis_position(axis, scroll_begin);

            if (header > 0.0f)
            {
                _push_band(out, _grid_band_kind_t::header, _grid_band_slot_t::header, 0, 0, header,
                           (float64_t)header / (float64_t)zoom, false);
            }
            if (leading > 0)
            {
                // A capped frozen band shows what fits and clips the rest: its content is its own
                // extent, so nothing about it scrolls. A frozen band that scrolled would not be
                // frozen, and the view leans on that when it decides which pane carries a track.
                _push_band(out, _grid_band_kind_t::frozen, _grid_band_slot_t::frozen_leading, 0, leading, leading_extent,
                           (float64_t)leading_extent / (float64_t)zoom, false);
            }

            float32_t split = request.split;
            bool split_fits = wants_split && scrolling >= 2.0f * GRID_MINIMUM_SIZE;
            if (split_fits)
            {
                if (split < GRID_MINIMUM_SIZE)
                {
                    split = GRID_MINIMUM_SIZE;
                }
                if (split > scrolling - GRID_MINIMUM_SIZE)
                {
                    split = scrolling - GRID_MINIMUM_SIZE;
                }
                _push_band(out, _grid_band_kind_t::scrolling, _grid_band_slot_t::scrolling, scroll_begin, scroll_end, split,
                           scroll_content, true);
                _push_band(out, _grid_band_kind_t::scrolling, _grid_band_slot_t::scrolling_split, scroll_begin, scroll_end,
                           scrolling - split, scroll_content, true);
            }
            else
            {
                _push_band(out, _grid_band_kind_t::scrolling, _grid_band_slot_t::scrolling, scroll_begin, scroll_end, scrolling,
                           scroll_content, true);
            }

            if (trailing > 0)
            {
                _push_band(out, _grid_band_kind_t::frozen, _grid_band_slot_t::frozen_trailing, count - trailing, count,
                           trailing_extent, (float64_t)trailing_extent / (float64_t)zoom, false);
            }
        }

        void _grid_panes(const _grid_bands_t &rows, const _grid_bands_t &columns, _grid_panes_t *out)
        {
            if (!out)
            {
                return;
            }
            *out = {};
            for (uint32_t row_band = 0; row_band < rows.count; row_band++)
            {
                for (uint32_t column_band = 0; column_band < columns.count; column_band++)
                {
                    PYCO_ASSERT(out->count < GRID_MAXIMUM_BANDS * GRID_MAXIMUM_BANDS);
                    if (out->count >= GRID_MAXIMUM_BANDS * GRID_MAXIMUM_BANDS)
                    {
                        return;
                    }
                    const _grid_band_t &down = rows.bands[row_band];
                    const _grid_band_t &across = columns.bands[column_band];
                    _grid_pane_t *pane = &out->panes[out->count++];
                    *pane = {row_band, column_band, {across.offset, down.offset, across.extent, down.extent}};
                }
            }
        }
    } // namespace ui
} // namespace pyco
