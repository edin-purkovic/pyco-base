// layers.cpp - the ui core's floating layers: the table of what is open,
// the rules by kind for when a layer closes and what happens to focus, the declaration side
// (open / close / is_open / begin_floating) and the layer numbers the emission and the hit
// test order everything by. A layer is a floating root - a separate tree the solver places
// against its anchor of the same frame - plus this bookkeeping; nothing else in the core knows
// what a popup is.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        // Draw and hit order: the frame, then popups, menus and modals in open order, then
        // tooltips over all of them, then overlays. Open order alone would put a tooltip
        // opened before a menu underneath it.
        static uint32_t _kind_rank(layer_kind_t kind)
        {
            switch (kind)
            {
            case layer_kind_t::tooltip:
                return 1;
            case layer_kind_t::overlay:
                return 2;
            case layer_kind_t::popup:
            case layer_kind_t::menu:
            case layer_kind_t::modal:
            default:
                return 0;
            }
        }
        constexpr uint32_t DRAG_IMAGE_RANK = 3; // the core's drag image: over every layer an app can open, its overlays included, since it is what the pointer carries
        constexpr uint32_t INSPECTOR_RANK = 4;  // above every other rank: the inspector is drawn and hit over everything an app opens

        static uint32_t _root_rank(const _root_layer_t *root)
        {
            return root->inspector ? INSPECTOR_RANK : (root->drag_image ? DRAG_IMAGE_RANK : _kind_rank(root->kind));
        }

        // Every record under this id, leaving ones included: what declaration, ordering and the
        // reopen path ask, because a layer on its way out is still drawn and still has a place in
        // the stack.
        _layer_state_t *_layer_any(_context_t *state, uint64_t id)
        {
            if (!id)
            {
                return nullptr;
            }
            for (uint32_t layer_index = 0; layer_index < state->layers.length; layer_index++)
            {
                if (state->layers.data[layer_index].id == id)
                {
                    return &state->layers.data[layer_index];
                }
            }
            return nullptr;
        }

        // The live ones: what everything else asks. A leaving layer is dismissed already, so it is
        // open to nobody, innermost to nobody and takes no focus - answering with it would undo
        // every rule the dismissal just applied.
        _layer_state_t *_layer(_context_t *state, uint64_t id)
        {
            _layer_state_t *layer = _layer_any(state, id);
            return layer && !layer->leaving ? layer : nullptr;
        }

        bool _layer_takes_focus(const _layer_state_t *layer)
        {
            if (layer->options.focus != layer_focus_t::automatic)
            {
                return layer->options.focus == layer_focus_t::take;
            }
            return layer->options.kind == layer_kind_t::menu || layer->options.kind == layer_kind_t::modal;
        }

        bool _layer_closes_on_outside_press(const _layer_state_t *layer)
        {
            if (layer->options.keep_on_outside_press)
            {
                return false;
            }
            return layer->options.kind == layer_kind_t::popup || layer->options.kind == layer_kind_t::menu;
        }

        bool _layer_closes_on_escape(const _layer_state_t *layer)
        {
            if (layer->options.keep_on_escape)
            {
                return false;
            }
            return layer->options.kind == layer_kind_t::popup || layer->options.kind == layer_kind_t::menu;
        }

        bool _layer_is_hit_testable(layer_kind_t kind)
        {
            return kind != layer_kind_t::tooltip && kind != layer_kind_t::overlay;
        }

        // **What a modal holds back**: everything beneath it - the layers under it and
        // the frame's own tree - out of the pointer's reach (the hit test) and out of the
        // keyboard's (a chord's walk, `_route_key`): the one rule both read. Not "takes focus": a
        // menu takes focus and blocks nothing, its declarer's chords still reached from inside it.
        // The dimming render draws under a modal is a rule of its own - what a kind draws - and
        // reads the kind itself; that a modal dims and blocks is two things true of one kind.
        bool _layer_blocks_beneath(layer_kind_t kind) { return kind == layer_kind_t::modal; }

        // **No tooltip over an open menu but its own**. A menu does not block what is
        // under it - the control that opened it stays hovered, a press on it is its own toggle -
        // and tooltips are drawn above every menu, so a tooltip of anything outside the menu came
        // back over it: the control's, the pointer on its way back to it. While a menu is open a
        // tooltip shows only where it was opened inside the topmost one - the menu in the chain of
        // layers it was opened from - so a row's own tooltip still does. macOS shows none while a
        // menu tracks. Menus alone: a popup leaves tooltips be (a completion list's signature stands
        // beside it), and a modal needs nothing, what is under it never hovered. Every tooltip goes
        // through here - the families', an app's own - and so do the code view's hover and signature help, popups
        // since B8, through `layer_withheld_by_menu`.
        static bool _tooltip_withheld(_context_t *state, uint64_t opened_from)
        {
            const _layer_state_t *topmost = nullptr;
            for (uint32_t layer_index = 0; layer_index < state->layers.length; layer_index++)
            {
                const _layer_state_t *layer = &state->layers.data[layer_index];
                if (!layer->leaving && layer->options.kind == layer_kind_t::menu && (!topmost || layer->order > topmost->order))
                {
                    topmost = layer;
                }
            }
            if (!topmost)
            {
                return false;
            }
            for (uint64_t layer = opened_from; layer;)
            {
                if (layer == topmost->id)
                {
                    return false;
                }
                const _layer_state_t *record = _layer_any(state, layer);
                layer = record ? record->parent : 0;
            }
            return true;
        }

        bool layer_withheld_by_menu(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                return false;
            }
            return _tooltip_withheld(builder->state, builder->layer_stack.length ? *list_last(&builder->layer_stack) : 0); // the parent `open` would record
        }

        // A layer's own motion: how long its entrance and its exit take. An **exit is shorter than
        // an entrance**, because a person dismissing something has already decided and is waiting
        // on it. (An overlay has neither, and is never a layer: `open` refuses the kind.)
        static float32_t _layer_duration(const _context_t *state, bool leaving)
        {
            float32_t fast = state->theme.motion_fast > 0.0f ? state->theme.motion_fast : MOTION_FAST;
            float32_t normal = state->theme.motion_normal > 0.0f ? state->theme.motion_normal : MOTION_NORMAL;
            return (leaving ? fast : normal) * state->share->motion_scale;
        }

        // Closes a layer and everything opened from inside it. Focus goes back to whatever the
        // outermost of them took it from, so a menu chain unwinds to the control that opened it.
        //
        // `leaving` keeps the records and marks them: they are drawn on their way out and are
        // otherwise nobody's (see _layer_state_t). false removes them outright, which is what an
        // undeclared layer gets - there is nothing to draw an exit *with* - and what a layer whose
        // exit has finished gets. A record that is already leaving restores no focus a second
        // time: that happened at the dismissal, which is the moment the keyboard has to move.
        static void _layer_finish(_context_t *state, uint64_t id, bool leaving, bool by_resolve)
        {
            _layer_state_t *layer = _layer_any(state, id);
            if (!layer)
            {
                return;
            }
            uint64_t restore = 0;
            bool restore_set = false;
            uint32_t outermost_order = 0;
            for (bool closed = true; closed;)
            {
                closed = false;
                for (uint32_t layer_index = 0; layer_index < state->layers.length; layer_index++)
                {
                    _layer_state_t *candidate = &state->layers.data[layer_index];
                    bool closing = candidate->id == id;
                    for (uint64_t parent = candidate->parent; parent && !closing;)
                    {
                        closing = parent == id;
                        // _layer_any, because the parents are marked in this same pass and the
                        // chain to a grandchild would break the moment its parent left.
                        const _layer_state_t *above = _layer_any(state, parent);
                        parent = above && !closing ? above->parent : 0;
                    }
                    if (!closing)
                    {
                        continue;
                    }
                    if (candidate->took_focus && !candidate->leaving && (!restore_set || candidate->order < outermost_order))
                    {
                        restore = candidate->focus_restore;
                        outermost_order = candidate->order;
                        restore_set = true;
                    }
                    if (leaving && !candidate->leaving)
                    {
                        candidate->leaving = true;
                        // **Its exit begins here**. Dismissed by the resolve it
                        // begins inside `begin`, before this very begin's step of the weights: one
                        // that was shown whole takes nothing of this frame, or after a rest - the
                        // delta a tenth of a second, an exit nine hundredths - Escape on a menu
                        // drew no exit at all. One dismissed on its way in was already running and
                        // goes on taking the delta; and a close that lands at `end` is running from
                        // there, the next begin's step its first.
                        candidate->began = by_resolve && candidate->weight >= 1.0f;
                        closed = true;
                        continue; // the walk goes on: every child leaves with it
                    }
                    if (leaving)
                    {
                        continue; // already on its way out
                    }
                    list_remove_ordered(&state->layers, layer_index);
                    closed = true;
                    break;
                }
            }
            if (restore_set)
            {
                state->interaction.focused = restore;
                state->interaction.show_focus = restore != 0 && state->interaction.show_focus;
            }
        }

        // The dismissal: a layer goes out drawn, if there is any motion to draw it with. With
        // motion off this is exactly what it always was - the record is gone in the frame it is
        // dismissed - which is what keeps every interaction case and every golden page unchanged.
        // _layer_any, because **closing a layer that is already on its way out is a no-op, not a
        // second dismissal**. Two closes in one frame is an ordinary shape rather than a mistake:
        // `dialog_buttons` closes the modal and hands back the answer, and an app that acts on
        // that answer by closing it again is doing what reads as the obvious thing - and inside
        // the library, Escape and a press on the dimmed page are decided in `begin_modal`, which
        // has already closed the layer, and `dialog_buttons` closes it a second time to report
        // them. With the live-only lookup here the second close found nothing (a leaving record
        // is not live), read that as "there is no motion to draw an exit with" and removed the
        // record out from under the exit the first one had just started - so every one of those
        // paths vanished in the frame it was dismissed, however carefully the fade was set up.
        // Seen on examples/motion's Layers page.
        void _layer_close(_context_t *state, uint64_t id, bool by_resolve)
        {
            const _layer_state_t *layer = _layer_any(state, id);
            bool leaving = layer && _layer_duration(state, true) > 0.0f;
            _layer_finish(state, id, leaving, by_resolve);
        }

        // Gone now: an undeclared layer (there is nothing to draw an exit with) and one whose exit
        // has finished.
        void _layer_remove(_context_t *state, uint64_t id)
        {
            _layer_finish(state, id, false, false);
        }

        // Every layer's weight, once per frame at begin, before anything is declared against it.
        // Here rather than in begin_floating because a layer is declared once but asked about
        // several times, and because this is the main thread where the table is safe to shorten.
        void _layers_advance(_context_t *owner)
        {
            for (uint32_t layer_index = 0; layer_index < owner->layers.length;)
            {
                _layer_state_t *layer = &owner->layers.data[layer_index];
                float32_t seconds = _layer_duration(owner, layer->leaving);
                float32_t target = layer->leaving ? 0.0f : 1.0f;
                if (seconds <= 0.0f)
                {
                    layer->weight = target;
                }
                else if (layer->began)
                {
                    layer->began = false; // its exit began in this begin's resolve: nothing of this frame, and the whole of the next one's
                }
                else
                {
                    float32_t step = owner->delta / seconds;
                    layer->weight += clamp(target - layer->weight, -step, step);
                    layer->weight = clamp(layer->weight, 0.0f, 1.0f);
                }
                if (layer->leaving && layer->weight <= 0.0f)
                {
                    _layer_remove(owner, layer->id);
                    layer_index = 0; // the table shifted
                    continue;
                }
                if (layer->weight != target)
                {
                    _frame_ask(owner, 0.0f, FRAME_ASKED_CLOCK, "a layer"); // on its way in or out: the next frame
                }
                layer_index++;
            }
        }

        // ---- declaration ------------------------------------------------------------------

        // **What an anchor point is kept in**. A bare point - no element - is
        // the caller's points, measured from the window's origin, and is turned into the window's
        // where it is handed: it lands where the caller asked in this frame and then is the
        // window's, standing where it opened while a zoom around it moves. A point beside an
        // element (`anchor_id` and `at_point`) is that element's own points from its top-left,
        // kept as it was handed: the solve places it from the element's rectangle and scale of the
        // same frame, so it rides a zoom, a scroll and a placement exactly.
        static vector2_t _anchor_point(const _builder_t *builder, uint64_t anchor_id, vector2_t point)
        {
            return anchor_id ? point : _window_points(builder, point);
        }

        // Is there any geometry in these options? A declaration that passes {} keeps what open()
        // recorded, and one that only re-states the layer's kind is not geometry either. Field by
        // field on purpose: a memcmp of two structs compares their padding as well, which an
        // aggregate initialiser does not fill in.
        static bool _has_geometry(const floating_options_t &options)
        {
            return options.anchor_id != 0 || options.anchor_point.x != 0.0f || options.anchor_point.y != 0.0f || options.at_point || options.placement.side != side_t::below ||
                   options.placement.align != alignment_t::start || options.placement.gap != 0.0f || options.arrow != 0.0f || options.no_narrower_than_anchor;
        }

        void open(builder_t handle, uint64_t id, const floating_options_t &options)
        {
            _builder_t *builder = _declaring(handle, "open");
            if (!builder)
            {
                return;
            }
            if (!id)
            {
                _diagnose(builder, diagnostic_kind_t::layer_without_id, 0, "open with id 0: a layer is named by the id its anchor was declared with");
                return;
            }
            // **An overlay is declared, never opened**: `begin_overlay` puts one
            // in exactly the frames that draw it, where an open lands at `end` and is a frame late.
            // Its one caller was the dock's ghost, which is the core's drag image now. A misuse at
            // the call, as begin_subtree's refusals are, and not a mistake of a declaration.
            if (options.kind == layer_kind_t::overlay)
            {
                set_error("ui::open: an overlay is declared with begin_overlay, never opened as a layer");
                return;
            }
            _layer_operation_t operation = {};
            operation.id = id;
            operation.parent = builder->layer_stack.length ? *list_last(&builder->layer_stack) : 0;
            if (options.kind == layer_kind_t::tooltip && _tooltip_withheld(builder->state, operation.parent))
            {
                return; // a menu it is not inside is open: asked again once it closes
            }
            operation.options = options;
            operation.options.anchor_point = _anchor_point(builder, options.anchor_id, options.anchor_point);
            if (!list_push(&builder->layer_operations, operation))
            {
                if (builder->abandoned)
                {
                    set_error("ui: the room for a layer's opening was refused: it is lost"); // the latch said only the first refusal
                }
                _abandon(builder, "a layer's opening"); // the open is lost with it, said
            }
        }

        void close(builder_t handle, uint64_t id)
        {
            _builder_t *builder = _live(handle, "close");
            if (!builder || !id)
            {
                return;
            }
            _layer_operation_t operation = {};
            operation.id = id;
            operation.close = true;
            if (!list_push(&builder->layer_operations, operation))
            {
                if (builder->abandoned)
                {
                    set_error("ui: the room for a layer's closing was refused: it is lost");
                }
                _abandon(builder, "a layer's closing");
            }
        }

        bool is_open(builder_t handle, uint64_t id)
        {
            _builder_t *builder = _builder(handle);
            return builder && _layer(builder->state, id) != nullptr;
        }

        // Did this layer take the keyboard when it opened? What a control inside a layer asks
        // before it makes itself a tab stop: in a layer that left the keyboard where it was -
        // a combo field's list, a date field's calendar, every popup by default - a control
        // that took focus would take it from the field, and a field that has lost the keyboard
        // closes its picker. 0 is the frame, which always holds it.
        bool layer_takes_focus(builder_t handle, uint64_t id)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                return false;
            }
            if (!id)
            {
                return true;
            }
            const _layer_state_t *layer = _layer(builder->state, id);
            return layer ? layer->took_focus : false;
        }

        // "Is anything open on top of me?" - what a control that owns Escape or Enter *inside* a
        // layer has to ask before it declares them. A chord declared on an item is routed
        // before the core dismisses a layer, and the routing walks out of the layer the
        // focused element is in, so a dialog that declared Escape unconditionally would cancel
        // itself when a menu opened inside it was dismissed. Order is open order, so "above" is
        // "opened later" - which is also what makes a nested modal, and a popup opened from
        // inside one, take it first. Tooltips and overlays are not counted: they are never
        // dismissed and never hold the keyboard.
        bool is_innermost_layer(builder_t handle, uint64_t id)
        {
            _builder_t *builder = _builder(handle);
            if (!builder || !id)
            {
                return false;
            }
            const _layer_state_t *layer = _layer(builder->state, id);
            if (!layer)
            {
                return false;
            }
            for (uint32_t layer_index = 0; layer_index < builder->state->layers.length; layer_index++)
            {
                const _layer_state_t *other = &builder->state->layers.data[layer_index];
                // The inspector's own roots are not here to be skipped: it declares them with
                // _begin_floating and never opens a layer, so it has no entry in this table at
                // all - which is what keeps a dialog answering Escape while the inspector is up.
                //
                // A **leaving** layer is skipped for the reason a tooltip is: it holds nothing.
                // It was dismissed already, so it is innermost to nobody and must not go on
                // suppressing the chords of the layer beneath it for the length of its fade -
                // Escape on a dropdown inside a dialog dismissed the dropdown and then left the
                // dialog deaf to Escape and Enter for the five frames the dropdown took to go.
                if (other->id == id || other->leaving || other->options.kind == layer_kind_t::tooltip)
                {
                    continue;
                }
                if (other->order > layer->order)
                {
                    return false;
                }
            }
            return true;
        }

        bool begin_floating(builder_t handle, uint64_t id, const box_t &box, const floating_options_t &options, source_t source)
        {
            _builder_t *builder = _declaring(handle, "begin_floating");
            if (!builder)
            {
                return false;
            }
            if (!id)
            {
                _diagnose(builder, diagnostic_kind_t::layer_without_id, 0, "begin_floating with id 0");
                return false;
            }
            // _layer_any: a layer on its way out is still declared and still drawn. Everything
            // else about it - is_open, the hit test, what it blocks - already treats it as gone.
            const _layer_state_t *layer = _layer_any(builder->state, id);
            if (layer && layer->options.kind == layer_kind_t::tooltip && !layer->leaving && _tooltip_withheld(builder->state, layer->parent))
            {
                return false; // open before the menu was: not declared, so it closes at this frame's end
            }
            if (!layer)
            {
                // Not open - yet, or not at all. Written down, so that an open of this id landing at
                // this frame's `end` knows a declaration answers it: the shape of a component that
                // opens and declares in one call, whose first begin_floating comes before its layer
                // is open. One id a call, read only by a frame in which an open lands.
                if (!list_push(&builder->floating_asked, id))
                {
                    _abandon(builder, "a layer's declaration");
                }
                return false;
            }
            // open() owns a layer's rules - its kind, what it does with focus, what keeps it
            // open - and they do not change while it is open. What the declaration refreshes is
            // where it goes: the anchor and the placement, so a tooltip follows the pointer and
            // a menu re-anchors when its control moves. {} keeps the geometry open() recorded.
            floating_options_t live = layer->options;
            if (_has_geometry(options))
            {
                live.anchor_id = options.anchor_id;
                live.anchor_point = _anchor_point(builder, options.anchor_id, options.anchor_point);
                live.at_point = options.at_point;
                live.placement = options.placement;
                live.arrow = options.arrow;
                live.no_narrower_than_anchor = options.no_narrower_than_anchor;
                _layer_operation_t operation = {};
                operation.id = id;
                operation.options = live;
                operation.refresh = true;
                if (!list_push(&builder->layer_operations, operation))
                {
                    _abandon(builder, "a layer's refresh");
                }
            }
            box_t record = box;
            record.id = nullptr; // the root is named after its layer, exactly, so element_result finds it by that id and its children's paths are stable wherever it is declared
            record.key = 0;
            // The entrance and the exit. The weight is the layer's, advanced once at begin, and
            // what it drives is the kind's: everything fades, and a popup or a menu also grows out
            // of its anchor's corner - the corner rather than its own middle, for the reason the
            // arrow is on the anchor: the sheet should look like it came out of the control that
            // opened it. A popup does **not** shrink on the way out, because a shape drawing
            // itself back in reads as an undo and what happened was a choice being made.
            transform_t entrance = {};
            if (layer->weight < 1.0f)
            {
                float32_t weight = clamp(layer->weight, 0.0f, 1.0f);
                record.style.opacity = points(record.style.opacity.set ? record.style.opacity.value * weight : weight);
                bool scales = !layer->leaving && (layer->options.kind == layer_kind_t::popup || layer->options.kind == layer_kind_t::menu);
                // A **modal fades and does not travel**: its dimmed page is an item inside the
                // same root, so anything that moves the sheet moves the dimmer with it and leaves
                // a band of undimmed window along one edge. A sheet that rises is the component's
                // to draw, over a dimmer that does not.
                float32_t travel = layer->options.kind == layer_kind_t::tooltip ? LAYER_TRAVEL : 0.0f;
                if ((scales || travel > 0.0f) && !record.transform)
                {
                    entrance.scale = {scales ? interpolate(LAYER_SCALE_FROM, 1.0f, weight) : 1.0f,
                                      scales ? interpolate(LAYER_SCALE_FROM, 1.0f, weight) : 1.0f};
                    entrance.translation = {0.0f, travel > 0.0f ? interpolate(travel, 0.0f, weight) : 0.0f};
                    record.transform = &entrance; // copied at declaration, so the local is enough
                }
            }
            // The layer stack's room first: refused, the layer is not declared this frame - as one withheld is -
            // and the frame is abandoned. Had, a frame abandoned already declares it on the shadow chain, so its items
            // still answer the person's input, and end_floating closes it as any.
            if (!list_reserve_more(&builder->layer_stack, 1))
            {
                _abandon(builder, "a layer's place in the stack");
                return false;
            }
            uint32_t index = _declare(builder, record, ELEMENT_FLOATING_ROOT, _box_name(builder, box), source, nullptr, _open_kind_t::box, true, id);
            if (index)
            {
                _floating_t floating = {index, live.anchor_id, live.anchor_point, live.placement, live.arrow, live.at_point};
                floating.no_narrower_than_anchor = live.no_narrower_than_anchor;
                if (!list_push(&builder->floatings, floating))
                {
                    _abandon(builder, "a layer's anchor");
                }
                _root_layer_t *root_layer = list_last(&builder->root_layers);
                root_layer->layer = id;
                root_layer->inert = layer->leaving; // drawn, and hit-tested by nothing
                root_layer->kind = live.kind;
            }
            list_push_reserved(&builder->layer_stack) = id;
            return true;
        }

        uint64_t current_layer(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            return builder && builder->layer_stack.length ? *list_last(&builder->layer_stack) : 0;
        }

        void end_floating(builder_t handle)
        {
            _builder_t *builder = _declaring(handle, "end_floating");
            if (!builder)
            {
                return;
            }
            if (builder->layer_stack.length)
            {
                list_pop(&builder->layer_stack);
            }
            end_box(handle);
        }

        // ---- overlays: declared, not opened ----------------------------------------------------

        // A floating root with none of a layer's bookkeeping: no record in the table, so nothing
        // to open, to close, to sweep or to animate, and it is there in exactly the frames that
        // declare it - the frame that first wants one included, where a layer's `open` lands at
        // `end` and is a frame late. The kind on its root is what orders it and keeps it out of
        // the hit test, as it does for the core's own drag image, which is declared the same way.
        element_t begin_overlay(builder_t handle, const box_t &box, const overlay_options_t &options, source_t source)
        {
            _builder_t *builder = _declaring(handle, "begin_overlay");
            if (!builder)
            {
                return {};
            }
            vector2_t anchor_point = _anchor_point(builder, options.anchor_id, options.anchor_point); // before the root's own scope is open
            uint32_t index = _declare(builder, box, ELEMENT_FLOATING_ROOT, _box_name(builder, box), source, nullptr, _open_kind_t::box, true, 0);
            if (!index)
            {
                return {}; // abandoned: on the shadow chain, which end_overlay's end_box pops
            }
            _floating_t record = {};
            record.element = index;
            record.anchor_id = options.anchor_id;
            record.anchor_point = anchor_point;
            record.at_point = options.at_point;
            record.placement = options.placement;
            record.overlay = true;
            if (!list_push(&builder->floatings, record))
            {
                _abandon(builder, "an overlay's anchor");
            }
            list_last(&builder->root_layers)->kind = layer_kind_t::overlay;
            return {index};
        }

        void end_overlay(builder_t handle)
        {
            end_box(handle);
        }

        // ---- end: the operations land -------------------------------------------------------

        static void _apply_operations(_context_t *state, const _layer_operation_t *operations, uint32_t count, const _id_set_t *asked)
        {
            for (uint32_t operation_index = 0; operation_index < count; operation_index++)
            {
                const _layer_operation_t *operation = &operations[operation_index];
                _layer_state_t *layer = _layer_any(state, operation->id);
                if (operation->close)
                {
                    _layer_close(state, operation->id, false);
                    continue;
                }
                if (operation->refresh)
                {
                    if (layer)
                    {
                        layer->options = operation->options;
                    }
                    continue;
                }
                if (layer)
                {
                    layer->options = operation->options; // re-opening an open layer re-anchors it
                    layer->declared = true;
                    // Opened again while it was going out: it comes back from where it *is*
                    // rather than from nothing, and no second record is made under the id. A menu
                    // toggled twice quickly must not fade out and fade in on top of itself.
                    if (layer->leaving)
                    {
                        layer->leaving = false;
                        // The keyboard went back at the dismissal, so a kind that takes it has to
                        // take it again - and remember afresh where to return it. Without this a
                        // menu dismissed and immediately reopened is a menu its own arrows cannot
                        // walk.
                        if (layer->took_focus)
                        {
                            layer->focus_restore = state->interaction.focused;
                            state->interaction.focused = 0;
                            state->interaction.show_focus = false;
                            layer->pending_focus = layer->options.kind == layer_kind_t::modal;
                        }
                    }
                    continue;
                }
                if (state->layers.length >= MAXIMUM_LAYERS)
                {
                    set_error("ui: open: too many floating layers open at once (MAXIMUM_LAYERS = %u)", MAXIMUM_LAYERS);
                    continue;
                }
                _layer_state_t record = {};
                record.id = operation->id;
                record.parent = _layer(state, operation->parent) ? operation->parent : 0;
                record.options = operation->options;
                record.order = ++state->layer_order;
                record.declared = true;                                       // the frame it opens in has not declared it yet: one frame of grace
                record.answered = asked && _id_set_has(asked, operation->id); // a begin_floating of this frame asked for it before it was open
                record.focus_restore = state->interaction.focused;
                record.took_focus = _layer_takes_focus(&record);
                if (record.took_focus)
                {
                    // a menu takes the keyboard and highlights nothing until a key says so; a
                    // modal hands it to its first tab stop once that has been declared
                    state->interaction.focused = 0;
                    state->interaction.show_focus = false;
                    record.pending_focus = record.options.kind == layer_kind_t::modal;
                }
                list_push(&state->layers, record);
            }
        }

        void _layers_apply(_builder_t *builder)
        {
            _context_t *state = builder->state;

            // What this frame declared, for the next begin's sweep: a layer nobody declares is
            // closed there, which is how a tooltip goes away when its anchor stops asking for
            // it. Recorded before the operations, so a layer opened now keeps its frame of
            // grace - it could not have been declared before it was open. **An abandoned frame declared none and sweeps
            // nothing**: each layer keeps what the last whole frame said of it, or every menu would close.
            for (uint32_t layer_index = 0; layer_index < state->layers.length && !builder->abandoned; layer_index++)
            {
                _layer_state_t *layer = &state->layers.data[layer_index];
                uint32_t root = 0;
                for (uint32_t root_index = 1; root_index < builder->root_layers.length && !root; root_index++)
                {
                    if (builder->root_layers.data[root_index].layer == layer->id)
                    {
                        root = builder->root_layers.data[root_index].element;
                    }
                }
                layer->declared = root != 0;
                layer->answered = layer->answered || root != 0;
                if (root && layer->pending_focus)
                {
                    // a modal, declared for the first time: its first tab stop takes the keyboard
                    // before the frame is drawn, so the ring is on it the moment it appears
                    layer->pending_focus = false;
                    uint64_t first = _focus_first_declared(builder, root);
                    if (first && !state->interaction.focused)
                    {
                        state->interaction.focused = first;
                        state->interaction.show_focus = true;
                    }
                }
            }
            // **Which opens a declaration answered**: the ids begin_floating asked for
            // while no layer had them, gathered once - and only in a frame in which an open lands,
            // the one thing that reads them. A layer opened here and asked for by a begin_floating
            // of this frame has had its two calls agree, whether or not the frame after declares it.
            _id_set_t asked = {};
            bool lands = false;
            for (uint32_t operation_index = 0; operation_index < builder->layer_operations.length && !lands; operation_index++)
            {
                const _layer_operation_t *operation = &builder->layer_operations.data[operation_index];
                lands = !operation->close && !operation->refresh && !_layer_any(state, operation->id);
            }
            if (lands && builder->floating_asked.length)
            {
                _id_set_init(&asked, &builder->allocator, builder->floating_asked.length);
                for (uint32_t asked_index = 0; asked_index < builder->floating_asked.length; asked_index++)
                {
                    _id_set_insert(&asked, &builder->allocator, builder->floating_asked.data[asked_index], 1);
                }
            }
            _apply_operations(state, builder->layer_operations.data, builder->layer_operations.length, lands && builder->floating_asked.length ? &asked : nullptr);
        }

        // The layer numbers: what emission tags its records with (painter's order) and what the
        // hit test walks from the top down. The sort's room is had before a number is written:
        // refused, the frame is abandoned rather than drawn in declaration order.
        void _layers_order(_builder_t *builder)
        {
            _context_t *state = builder->state;
            uint32_t count = builder->root_layers.length;
            if (!count)
            {
                return;
            }
            uint32_t *order = count > 2 ? allocate_array<uint32_t>(&builder->allocator, count - 1) : nullptr;
            if (count > 2 && !order)
            {
                _abandon(builder, "the layers' order");
                return;
            }
            builder->root_layers.data[0].layer_number = 0; // the frame's own tree
            for (uint32_t root_index = 1; root_index < count; root_index++)
            {
                builder->root_layers.data[root_index].layer_number = root_index;
            }
            if (count <= 2)
            {
                return;
            }
            // insertion sort of the floating roots by (kind rank, open order), stable in
            // declaration order for the roots no layer owns (a test staging one directly)
            for (uint32_t root_index = 1; root_index < count; root_index++)
            {
                order[root_index - 1] = root_index;
            }
            for (uint32_t position = 1; position < count - 1; position++)
            {
                uint32_t value = order[position];
                const _root_layer_t *moving = &builder->root_layers.data[value];
                const _layer_state_t *moving_layer = _layer_any(state, moving->layer); // a leaving layer keeps its place in the stack while it is drawn
                // the inspector sits above every layer an app can open, in the order it declared
                // its own three, so its highlight is under its picker and its picker under its panel
                uint32_t moving_rank = _root_rank(moving);
                uint32_t moving_order = moving->inspector ? value : (moving_layer ? moving_layer->order : 0);
                uint32_t hole = position;
                while (hole > 0)
                {
                    const _root_layer_t *above = &builder->root_layers.data[order[hole - 1]];
                    const _layer_state_t *above_layer = _layer_any(state, above->layer);
                    uint32_t above_rank = _root_rank(above);
                    uint32_t above_order = above->inspector ? order[hole - 1] : (above_layer ? above_layer->order : 0);
                    bool after = above_rank < moving_rank || (above_rank == moving_rank && above_order <= moving_order);
                    if (after)
                    {
                        break;
                    }
                    order[hole] = order[hole - 1];
                    hole--;
                }
                order[hole] = value;
            }
            for (uint32_t position = 0; position < count - 1; position++)
            {
                builder->root_layers.data[order[position]].layer_number = position + 1;
            }
        }

        uint32_t _layer_index(const _frame_t *frame, uint32_t root_element)
        {
            for (uint32_t root_index = 0; root_index < frame->root_layer_count; root_index++)
            {
                if (frame->root_layers[root_index].element == root_element)
                {
                    return root_index;
                }
            }
            return 0;
        }
    } // namespace ui
} // namespace pyco
