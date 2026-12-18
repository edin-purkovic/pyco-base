// pyco_base/src/ui/components/panes.cpp - panes and splits.
//
// A pane is a scroll container; a split pane is a row (or column) of two of them with a divider
// item between. The maths of the drag - absolute travel from the press rather than accumulated
// clamped deltas, so backing off a clamp releases it instead of winding up - and the persistence
// of the size are unchanged.
//
// What the port removes is the clamping. The imgui version worked the first region's extent out
// itself from `GetContentRegionAvail()` and clamped it against both minimums; here the two regions
// are **grow children with weights and floors**, and the solver's grow pass produces the same
// answer: a child starts at its minimum and one that reaches its maximum drops out with the rest
// redistributed, so the sized region takes the size it asked for while there is room for it and
// gives way to the other's minimum when there is not. Nothing here reads a rectangle to lay
// anything out.
//
// The one thing read back is the gesture: the divider is declared by split_next and its drag is
// answered by the *next* begin_pane, which is the frame the new size is laid out in. That is the
// one-frame shape every control in this library has - the resolve ran at begin - and it is why the
// anchor is the only thing a pane keeps between frames besides the size itself. Nothing the regions
// are laid out **with** is read back: split_next is handed the options again and decides the size
// through the same function begin_pane does, since the store's copy is a frame old.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        constexpr float32_t PANE_MINIMUM = 64.0f;      // points either side: the default the API documents
        constexpr float32_t PANE_DIVIDER_WIDTH = 3.0f; // when the theme sets none
        // The sized region takes the free space first, up to its size, and the other keeps its
        // floor. The weight is what bounds how much of the free space leaks to the other one
        // when the room is short of the size: free / (weight + 1), which at 1e6 is under a
        // hundredth of a point on any display and rounds away at every scale.
        constexpr float32_t PANE_SIZED_WEIGHT = 1.0e6f;
        constexpr float32_t PANE_HOVER_ALPHA = 0.4f; // the accent tint while the sash is under the pointer
        constexpr const char *PANE_FIRST_NAME = "first";
        constexpr const char *PANE_SECOND_NAME = "second";
        constexpr const char *PANE_CONTENT_NAME = "content"; // the one region of a pane that is not split
        constexpr const char *PANE_DIVIDER_NAME = "divider";

        // What a pane keeps between frames: the size, when the caller passes no pointer for it,
        // and the first region's extent when the press landed. A drag is absolute travel from
        // that anchor and never a sum of clamped deltas - the rule a number scrub and a table
        // column follow for the same reason.
        struct _pane_state_t
        {
            float32_t size;   // points, or a fraction when proportional; 0 = not decided yet
            float32_t anchor; // points
            bool has_anchor;
        };

        static state_kind_t _pane_kind(builder_t builder)
        {
            return register_state(context(builder), "ui.pane", sizeof(_pane_state_t), alignof(_pane_state_t), state_lifetime_t::while_declared);
        }

        static float32_t _divider_width(builder_t builder)
        {
            float32_t width = theme(builder).divider_width;
            return width > 0.0f ? width : PANE_DIVIDER_WIDTH;
        }

        // This frame's size, and what the pane keeps of a drag: the size the caller holds or the
        // pane kept, moved by the divider's drag this frame and - while it is unset - resolved on
        // the frame that can say what half came to.
        struct _pane_decision_t
        {
            float32_t value;
            float32_t anchor;
            bool has_anchor;
            bool changed; // the anchor was taken or let go
        };

        // **One function, asked twice a frame.** begin_pane lays the first region out with it and
        // writes it back; split_next lays the second out with it when it is the second that carries
        // the size. Read back from the store there instead, the size is a frame old - the store
        // applies a write at `end` - and that was the second region at half on a pane's first frame
        // and a frame behind the divider for as long as a drag ran. It reads nothing either call
        // has changed this frame but the caller's size, which begin_pane wrote this frame's answer
        // into and from which this therefore answers the same again.
        static _pane_decision_t _pane_decide(builder_t builder, uint64_t pane, const pane_options_t &options, const _pane_state_t &keep)
        {
            bool columns = options.split == split_axis_t::columns;
            float32_t minimum_first = options.minimum_first > 0.0f ? options.minimum_first : PANE_MINIMUM;
            float32_t minimum_second = options.minimum_second > 0.0f ? options.minimum_second : PANE_MINIMUM;
            _pane_decision_t decision = {};
            decision.anchor = keep.anchor;
            decision.has_anchor = keep.has_anchor;

            // Unset resolves to half, and the resolved value is what persists - the app never
            // has to special-case "not decided yet". A proportional pane's half is a fraction;
            // an absolute one's is left to the weights until a drag gives it a number, since
            // half of an extent nobody has measured yet cannot be written down here.
            float32_t value = options.size ? *options.size : keep.size;
            if (value <= 0.0f && options.proportional)
            {
                value = 0.5f;
            }

            // The drag the previous frame's divider took, answered here: this is the frame the
            // regions are laid out with it.
            item_t sash = interaction(builder, child_id(pane, PANE_DIVIDER_NAME));
            element_result_t first_solved = element_result(builder, child_id(pane, PANE_FIRST_NAME));
            element_result_t shell_solved = element_result(builder, pane);
            if (first_solved.refused || shell_solved.refused)
            {
                // Last frame met a refusal: its extents are no ground for a size that persists, nor for an anchor
                // kept across a drag. The size and the anchor stand as they were; the next frame decides.
                decision.value = value;
                return decision;
            }
            // Last frame's extents into points by the scale each was solved at, and the travel
            // since the press - the hand's, this frame's to say - by this frame's:
            // the two part while a zoom moves.
            float32_t points_per_pixel = scale(builder) > 0.0f ? 1.0f / scale(builder) : 1.0f;
            if (sash.dragging && first_solved.present && shell_solved.present)
            {
                float32_t total = (columns ? shell_solved.rectangle.width : shell_solved.rectangle.height) / shell_solved.scale;
                float32_t available = maximum(total - _divider_width(builder), 0.0f);
                float32_t travel = (columns ? sash.drag_total.x : sash.drag_total.y) * points_per_pixel;
                float32_t held = (columns ? first_solved.rectangle.width : first_solved.rectangle.height) / first_solved.scale;
                // The frame the drag begins, last frame's extent *is* the anchor - the travel
                // has not been laid out yet - and it is recorded for the frames after it.
                float32_t anchor = sash.drag_started || !keep.has_anchor ? held : keep.anchor;
                float32_t ceiling = maximum(available - minimum_second, minimum_first);
                float32_t first = clamp(anchor + travel, minimum_first, ceiling);
                value = options.proportional ? (available > 0.0f ? first / available : 0.5f) : (options.track_second ? available - first : first);
                decision.anchor = anchor;
                decision.has_anchor = true;
                decision.changed = true;
            }
            else if (keep.has_anchor && !sash.dragging)
            {
                decision.has_anchor = false;
                decision.changed = true;
            }
            else if (value <= 0.0f && first_solved.present && shell_solved.present)
            {
                // Unset resolved to the two equal weights above; this is the frame that can say
                // what that came to, so it is written down and from here on it is a size like
                // any other. That is the API's "0 resolves to half and is written back", and it
                // is why an app never has to special-case "not decided yet".
                float32_t total = (columns ? shell_solved.rectangle.width : shell_solved.rectangle.height) * points_per_pixel;
                float32_t available = maximum(total - _divider_width(builder), 0.0f);
                float32_t held = (columns ? first_solved.rectangle.width : first_solved.rectangle.height) * points_per_pixel;
                if (held > 0.0f && available > 0.0f)
                {
                    value = options.proportional ? held / available : (options.track_second ? available - held : held);
                }
            }
            decision.value = value;
            return decision;
        }

        void begin_pane(builder_t builder, const char *id, const pane_options_t &options, source_t source)
        {
            bool split = options.split != split_axis_t::none;
            bool columns = options.split == split_axis_t::columns;
            // A pane is always a shell plus a region, split or not: end_pane then closes two
            // boxes whatever the pane was, with nothing kept to say which - and a plain pane
            // still has a container whose size the caller gave and a scroll container inside it.
            box_t shell = {};
            shell.id = id;
            shell.width = options.width > 0.0f ? fixed(options.width) : grow();
            shell.height = options.height > 0.0f ? fixed(options.height) : grow();
            shell.direction = columns ? direction_t::row : direction_t::column;
            shell.gap = points(0.0f); // the regions and the sash touch
            shell.source = source;

            box_t region = {};
            region.id = split ? PANE_FIRST_NAME : PANE_CONTENT_NAME;
            region.width = grow();
            region.height = grow();
            region.overflow = overflow_t::scroll_y;
            region.scrollbars = true;
            region.source = source;
            if (!split)
            {
                begin_box(builder, shell, source);
                begin_box(builder, region, source);
                return;
            }

            uint64_t pane = ui::id(builder, id);
            float32_t minimum_first = options.minimum_first > 0.0f ? options.minimum_first : PANE_MINIMUM;
            state_kind_t kind = _pane_kind(builder);
            const _pane_state_t *stored = (const _pane_state_t *)state(builder, pane, kind);
            _pane_state_t keep = stored ? *stored : _pane_state_t{};
            _pane_decision_t decision = _pane_decide(builder, pane, options, keep);
            float32_t value = decision.value;
            bool changed = decision.changed;
            keep.anchor = decision.anchor;
            keep.has_anchor = decision.has_anchor;
            if (options.size)
            {
                *options.size = value;
            }
            // Kept whether or not the caller has a pointer for it: the size a pane with no pointer
            // has is this, and a drag's next frame starts from it.
            if (keep.size != value)
            {
                keep.size = value;
                changed = true;
            }
            if (changed)
            {
                _pane_state_t *write = (_pane_state_t *)write_state(builder, pane, kind);
                if (write)
                {
                    *write = keep;
                }
            }

            // The two weights do the clamping the imgui version did by hand. The sized region
            // is capped at the size it asked for and takes the free space first; the other is
            // one weight, so it keeps its floor and nothing more when the room runs out.
            extent_t first_extent;
            if (options.proportional)
            {
                // A fraction of the room the two regions share, which is the shell's content box
                // less the sash - so "half" really is half of each rather than half of one and
                // half less the sash of the other. Expressed as a percent, since the solve
                // resolves that against the content box exactly, with the sash's share of the
                // fraction taken off here.
                float32_t fraction = clamp(value, 0.0f, 1.0f);
                first_extent = percent(fraction, minimum_first);
                element_result_t solved = element_result(builder, pane);
                if (solved.present)
                {
                    float32_t total = (columns ? solved.rectangle.width : solved.rectangle.height) / solved.scale; // by the scale it was solved at
                    if (total > 0.0f)
                    {
                        first_extent = percent(clamp(fraction * (total - _divider_width(builder)) / total, 0.0f, 1.0f), minimum_first);
                    }
                }
            }
            else if (options.track_second)
            {
                first_extent = grow(1.0f, minimum_first); // the second is the one with a size
            }
            else
            {
                first_extent = value > 0.0f ? grow(PANE_SIZED_WEIGHT, minimum_first, value) : grow(1.0f, minimum_first);
            }
            begin_box(builder, shell, source);
            region.width = columns ? first_extent : grow();
            region.height = columns ? grow() : first_extent;
            begin_box(builder, region, source);
        }

        void split_next(builder_t builder, const pane_options_t &options, source_t source)
        {
            end_box(builder); // the first region; back in the shell
            bool columns = direction(builder) == direction_t::row;
            const theme_t &tokens = theme(builder);
            float32_t width = _divider_width(builder);

            box_t sash = {};
            sash.id = PANE_DIVIDER_NAME;
            sash.width = columns ? fixed(width) : grow();
            sash.height = columns ? grow() : fixed(width);
            sash.source = source;
            // The whole band is filled in `divider` - a hairline centred in it would show the page
            // either side, which reads as extra borders wherever it crosses a recessed strip - and
            // it tints while grabbed, the way every sash does. The band is the item's box; it is
            // grabbed over DIVIDER_GRAB_WIDTH across it, over both regions and what they hold
            // (item_options_t::hit_outset), which is what lets it lie over the second region
            // although that is declared after it.
            item_t sash_probe = interaction(builder, sash);
            control_state_t grabbed = sash_probe.state;
            sash.style.fill = solid(_state_fill(builder, sash_probe.id, grabbed, tokens.divider, _fade(tokens.accent, PANE_HOVER_ALPHA), tokens.accent, tokens.divider));
            float32_t outset = maximum((DIVIDER_GRAB_WIDTH - width) * 0.5f, 0.0f);
            item(builder, sash,
                 {.drag = true,
                  .drag_threshold = 0.01f, // a sash follows the pointer from the first pixel: there is no click it could be confused with
                  .cursor = columns ? application::cursor_t::resize_ew : application::cursor_t::resize_ns,
                  .hit_outset = columns ? vector2_t{outset, 0.0f} : vector2_t{0.0f, outset},
                  .role = role_t::separator},
                 source);

            // **Everything the second region is laid out with is this frame's**, which is why the
            // options are said again here, where that region is declared: its floor and - when it
            // is the second that carries the size - the size itself, decided by the same function
            // begin_pane decided it with. Read back from the store both were a frame old, and the
            // size's frame was the one that showed: a right sidebar at half the window on the
            // frame its pane first appeared, and a frame behind its divider while it was dragged.
            float32_t floor = options.minimum_second > 0.0f ? options.minimum_second : PANE_MINIMUM;
            uint64_t pane = element_id(builder, current(builder));
            bool second_sized = options.track_second && !options.proportional;
            float32_t size = 0.0f;
            if (second_sized && pane)
            {
                const _pane_state_t *stored = (const _pane_state_t *)state(builder, pane, _pane_kind(builder));
                size = _pane_decide(builder, pane, options, stored ? *stored : _pane_state_t{}).value;
            }
            extent_t second_extent = second_sized && size > 0.0f ? grow(PANE_SIZED_WEIGHT, floor, size) : grow(1.0f, floor);
            box_t second = {};
            second.id = PANE_SECOND_NAME;
            second.width = columns ? second_extent : grow();
            second.height = columns ? grow() : second_extent;
            second.overflow = overflow_t::scroll_y;
            second.scrollbars = true;
            second.source = source;
            begin_box(builder, second, source);
        }

        void end_pane(builder_t builder)
        {
            end_box(builder); // the open region: the second, or the only one
            end_box(builder); // the shell
        }
    } // namespace ui
} // namespace pyco
