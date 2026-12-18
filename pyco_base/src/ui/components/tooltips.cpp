// pyco_base/src/ui/components/tooltips.cpp - tooltips.
//
// A tooltip is a floating layer of the `tooltip` kind anchored to the element before it, and
// that kind is the whole of what the core has to know: never hit, never focused, and closed the
// moment nobody declares it again. So the component is a dwell timer, a box and a line of text,
// and everything the imgui version had to arrange - finding the window imgui had named after
// its override counter so last frame's size could be read before Begin, deciding the placement
// by hand, pushing style vars before Begin and popping them after End - is gone.
//
// Three rules are the component's own, and all are deliberate. The dwell that keeps them is
// `_tooltip_dwell`, defined here and shared with the game family's tooltip.
//
// The delay is measured against **hovered**, not `hot`. A tooltip belongs to the control it is
// written after, and a composite control - a field, a toolbar group - is hovered while the item
// inside it is the hot one; `item_t::hover_time` is the hot item's alone and is 0 for every
// ancestor, exactly as it is documented to be. So the dwell is kept here, one entry per anchor
// under the anchor's own id, which also puts the delay where it belongs: it is a component's
// policy, not something the core should have an opinion about.
//
// **A press puts it away until the pointer leaves**: a press of any button the anchor
// takes, or its activation from the keyboard. A control just used has said what it is - and a
// button whose click opened a menu, the pointer still on it, brought its tooltip back over that
// menu. (A tooltip over an open menu is the core's to refuse, for every tooltip: `open`.)
//
// And a forced `hovered` scope shows one without a pointer. That is the only way a headless
// screenshot run can picture a tooltip - a headless window is never focused and the pointer is
// nowhere - and it is the same escape every other state in this library has.

#include "internal.h"
#include <float.h> // FLT_MAX: a width past every finite one is no width

namespace pyco
{
    namespace ui
    {
        constexpr float64_t TOOLTIP_DELAY = 0.4;              // seconds the pointer rests on the anchor first
        constexpr float32_t TOOLTIP_GAP = 6.0f;               // points between the anchor and the sheet
        constexpr float32_t TOOLTIP_MEASURE_EM = 22.0f;       // a tooltip that runs the width of the display is not a tooltip
        constexpr float32_t TOOLTIP_SHADOW_BLUR = 12.0f;      //
        constexpr float32_t TOOLTIP_SHADOW_OFFSET = 3.0f;     //
        constexpr const char *TOOLTIP_LAYER_NAME = "tooltip"; // the layer's name under its anchor, and what the inspector calls its root

        // How long the pointer has been on one anchor, and whether a press put it away.
        // `while_declared`, so it goes away with the control it belongs to: a toolbar that stops
        // being drawn leaves nothing behind.
        static state_kind_t _tooltip_kind(builder_t builder)
        {
            return register_state(context(builder), "ui.tooltip", sizeof(_tooltip_dwell_t), alignof(_tooltip_dwell_t), state_lifetime_t::while_declared);
        }

        // The sheet. It shares the popup's surface - raised, outlined, rounded - because it is
        // the same level of the interface; what differs is that it never scrolls (a tooltip
        // that has to be scrolled is a panel) and that it caps its width, so a paragraph wraps
        // at a measure a person can read instead of at the window's edge - `maximum_width` where the caller names one
        // (a card shown both pressed and rested is as wide either way), else TOOLTIP_MEASURE_EM of the font. Still a fit:
        // a short line keeps its own width. A width past the window is held to it by the core, as any floating root
        // wider than its window is; one that is no width - 0, below it, not a number, past every finite one -
        // is the measure.
        static box_t _tooltip_box(builder_t builder, const tooltip_options_t &options)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            box_t sheet = {};
            sheet.id = TOOLTIP_LAYER_NAME;
            bool named = options.maximum_width > 0.0f && options.maximum_width <= FLT_MAX;
            sheet.width = fit(0.0f, named ? options.maximum_width : metrics.font_size * TOOLTIP_MEASURE_EM);
            sheet.direction = direction_t::column;
            sheet.gap = points(metrics.spacing_y);
            sheet.padding = edges(metrics.padding_x, metrics.spacing_y);
            sheet.style.fill = solid(tokens.background_raised);
            sheet.style.border = solid(tokens.border);
            sheet.style.border_width = points(maximum(metrics.border_width, 1.0f)); // on a light theme the outline is the only thing separating a raised surface from the page
            sheet.style.corner_radius = corners(metrics.corner_radius);
            if (tokens.shadow.a > 0.0f)
            {
                sheet.style.shadow = {.blur = points(TOOLTIP_SHADOW_BLUR), .offset = {0.0f, TOOLTIP_SHADOW_OFFSET}, .color = tokens.shadow};
            }
            return sheet;
        }

        // The dwell, advanced once per call. A tooltip while the anchor is held or while
        // anything is being dragged would be in the way of the gesture rather than in aid of
        // it, so both put the timer back to nothing - the pointer has to arrive again. **Until
        // the delay is reached it asks for the frame it is reached in**: a
        // pointer at rest on an anchor sends nothing, and the tooltip is that frame's `open`,
        // which lands at its `end` and brings the frame that draws it. A forced `hovered` asks
        // nothing, its answer being yes from the first frame. Both families' (components/internal.h).
        bool _tooltip_dwell(builder_t builder, uint64_t anchor, const item_t &anchored, state_kind_t kind, float64_t delay, source_t source)
        {
            if (scope(builder).forced_state == control_state_t::hovered)
            {
                return true;
            }
            if (!kind.value)
            {
                return false;
            }
            const _tooltip_dwell_t *stored = (const _tooltip_dwell_t *)state(builder, anchor, kind);
            _tooltip_dwell_t dwell = stored ? *stored : _tooltip_dwell_t{};
            // **Put away by a press until the pointer leaves**: `pressed` as well as
            // `held`, since a click whose press and release land in one frame is never held, and
            // `activated` for Enter or Space on the focused anchor. Leaving clears it, and the next
            // arrival waits the whole delay out.
            bool put_away = anchored.hovered && (dwell.put_away || anchored.pressed || anchored.held || anchored.activated);
            bool on = anchored.hovered && !put_away && !dragging(builder);
            float64_t now = time(builder);
            if (!on)
            {
                dwell = {};
                dwell.put_away = put_away;
            }
            else if (!dwell.hovering)
            {
                dwell.hovering = true;
                dwell.since = now;
            }
            // Only a change is written, and "never hovered" is no entry at all: a control that
            // carries a tooltip and is never pointed at costs the store nothing.
            bool differs = stored ? (stored->hovering != dwell.hovering || stored->since != dwell.since || stored->put_away != dwell.put_away) : (dwell.hovering || dwell.put_away);
            if (differs)
            {
                _tooltip_dwell_t *write = (_tooltip_dwell_t *)write_state(builder, anchor, kind);
                if (write)
                {
                    *write = dwell;
                }
            }
            float64_t shown_at = dwell.since + delay; // the time it shows: judged and asked as one
            if (on && now < shown_at)
            {
                request_frame_at(builder, shown_at, source);
                return false;
            }
            return on;
        }

        // Where the sheet goes, from the caller's preference. The core flips a root that would
        // leave the window, so this is which side it *tries* first - and it is handed to
        // `begin_floating` as well as to `open`, since geometry is refreshed every frame and a
        // caller that changes the side while the tooltip is up has to be obeyed at once.
        static placement_t _tooltip_placement(const tooltip_options_t &options)
        {
            return {.side = options.side, .align = alignment_t::center, .gap = options.gap > 0.0f ? options.gap : TOOLTIP_GAP};
        }

        // **The one body of both forms**: the anchor's id and its interaction, each form reading them its own way. The
        // layer is the anchor's (`tooltip` under its id) and so is the dwell, so an element has one tooltip whichever form
        // names it: declare it in one form a frame.
        static bool _tooltip_begin(builder_t builder, uint64_t anchor, const item_t &anchored_item, const tooltip_options_t &options, source_t source)
        {
            uint64_t layer = child_id(anchor, TOOLTIP_LAYER_NAME);
            if (!_tooltip_dwell(builder, anchor, anchored_item, _tooltip_kind(builder), TOOLTIP_DELAY, source))
            {
                // Nothing is closed here: a layer nobody declares is closed by the next begin,
                // which is the core's rule for a tooltip and the reason the kind exists.
                return false;
            }
            // The arrow is the core's: it is drawn from the side the placement resolved to and
            // from where the anchor ended up along that edge, and only the solve knows either.
            // Whether there is one at all is the theme's, like the focus ring's width.
            float32_t arrow = theme(builder).tooltip_arrow;
            floating_options_t geometry = {.anchor_id = anchor, .placement = _tooltip_placement(options), .arrow = arrow};
            if (!is_open(builder, layer))
            {
                open(builder, layer, {.kind = layer_kind_t::tooltip, .anchor_id = anchor, .placement = geometry.placement, .arrow = arrow});
            }
            return begin_floating(builder, layer, _tooltip_box(builder, options), geometry, source);
        }

        bool begin_tooltip(builder_t builder, const tooltip_options_t &options, source_t source)
        {
            // The control it belongs to: the element most recently declared or closed, by the
            // id it is known by, which is the nearest named one - a control whose outermost box
            // is anonymous is still the thing the tooltip is about.
            element_t anchored = last(builder);
            uint64_t anchor = element_id(builder, anchored);
            if (!anchor)
            {
                return false;
            }
            return _tooltip_begin(builder, anchor, interaction(builder, anchored), options, source);
        }

        // **An element named outright** - one a component declares inside its own solve, which the app knows only by
        // its id (a code gutter's zone, `code_gutter_id`). Its interaction is read by the id from the resolve at `begin`,
        // as the gutter's own zones report theirs, so the dwell runs in the frame the pointer moves; the layer anchors to
        // the element wherever this frame's solve puts it. An id the last solve did not hold - 0, a line scrolled away, a
        // zone not declared - is no anchor: false, and nothing is said.
        bool begin_tooltip_anchored(builder_t builder, uint64_t anchor_id, const tooltip_options_t &options, source_t source)
        {
            if (!anchor_id || !element_result(builder, anchor_id).present)
            {
                return false;
            }
            return _tooltip_begin(builder, anchor_id, interaction(builder, anchor_id), options, source);
        }

        // **The one content of both text forms**, `tooltip` and `tooltip_anchored`, and the sheet's close. Fit rather than
        // grow: the sheet is a fit box, and a grow child inside one has nothing to grow into. A fit child is held to the
        // sheet's width, so a line long enough to wrap wraps where the sheet stops - and a word wider than the
        // sheet, a path or an address, breaks inside it rather than running past: a tooltip is where a name cut short
        // elsewhere is read whole, so it wraps and is never cut.
        static void _tooltip_text(builder_t builder, const char *value, source_t source)
        {
            text(builder, value, {.wrap = pyco::text::wrap_t::word_then_character}, source);
            end_tooltip(builder);
        }

        void tooltip_anchored(builder_t builder, uint64_t anchor_id, const char *value, const tooltip_options_t &options, source_t source)
        {
            if (!value || !*value || !begin_tooltip_anchored(builder, anchor_id, options, source))
            {
                return;
            }
            _tooltip_text(builder, value, source);
        }

        void end_tooltip(builder_t builder)
        {
            end_floating(builder);
        }

        void tooltip(builder_t builder, const char *value, const tooltip_options_t &options, source_t source)
        {
            if (!value || !*value)
            {
                return;
            }
            if (!begin_tooltip(builder, options, source))
            {
                return;
            }
            _tooltip_text(builder, value, source);
        }
    } // namespace ui
} // namespace pyco
