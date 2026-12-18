// inspector.cpp - the ui core's inspector: every answer a defect in a tree
// needs, on screen while the app runs. It is a component like any other - it declares boxes,
// text and items through the public API and draws its highlight through element_render - and it
// reads the *previous* frame, the last one that was solved. end() declares it after the app's
// tree and before the solve, so an app turns it on and does nothing else.
//
// Three roots, in declaration order and therefore in layer order: the highlight (an overlay
// kind, never hit), the picker while pick mode is on (a modal kind, so a press reaches nothing
// beneath it) and the panel. All three are marked `inspector`, which takes them out of the
// panes' own views, gives them the topmost layer numbers and puts their primitives in
// BAND_INSPECTOR - so an app drawing between bands can leave the inspector out or in.
//
// It uses boxes, text, items and element_render alone.

#include "internal.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

namespace pyco
{
    namespace ui
    {
        // ---- the context's side -----------------------------------------------------------

        void _inspector_init(_context_t *state, const description_t &description)
        {
            _inspector_t *inspector = &state->inspector;
            inspector->shortcut = description.inspector_shortcut;
            if (inspector->shortcut.key == application::key_t::none)
            {
                inspector->shortcut = {application::key_t::f12, 0};
            }
            inspector->no_shortcut = description.no_inspector_shortcut;
            inspector->pane = _pane_t::tree;
        }

        uint32_t _inspector_layers(const _frame_t *frame)
        {
            uint32_t count = 0;
            for (uint32_t root_index = 0; root_index < frame->root_layer_count; root_index++)
            {
                count += frame->root_layers[root_index].inspector ? 1 : 0;
            }
            return count;
        }

        // Is the point on the inspector's panel? Its picker covers the window and is hit-testable
        // too, so this asks about the panel alone - the root whose kind is a popup - or pick
        // mode would decide every press was meant for the inspector.
        bool _inspector_contains(const _frame_t *frame, vector2_t point)
        {
            for (uint32_t root_index = 0; root_index < frame->root_layer_count; root_index++)
            {
                const _root_layer_t *layer = &frame->root_layers[root_index];
                if (!layer->inspector || layer->kind != layer_kind_t::popup)
                {
                    continue;
                }
                const _element_t *element = &frame->elements[layer->element];
                if (!element->hidden && point.x >= element->rectangle.x && point.y >= element->rectangle.y &&
                    point.x < element->rectangle.x + element->rectangle.width && point.y < element->rectangle.y + element->rectangle.height)
                {
                    return true;
                }
            }
            return false;
        }

        // What the selection is remembered as. An element index means nothing in the next
        // frame - the tree is rebuilt - and only a named box has an id, while a pick usually
        // lands on an anonymous one. So it is the nearest ancestor-or-self that has an id
        // (0 = the frame's own root) plus the child ordinals from there down to the element.
        void _inspector_select(_context_t *state, const _frame_t *frame, uint32_t element)
        {
            _inspector_t *inspector = &state->inspector;
            inspector->has_selection = element != 0 && element < frame->element_count;
            inspector->selection_anchor = 0;
            inspector->selection_depth = 0;
            inspector->selected_element = inspector->has_selection ? element : 0;
            if (!inspector->has_selection)
            {
                return;
            }
            uint32_t ordinals[INSPECTOR_PATH_DEPTH];
            uint32_t depth = 0;
            bool too_deep = false;
            uint32_t node = element;
            while (node && !frame->elements[node].id)
            {
                uint32_t parent = frame->elements[node].parent;
                if (!parent)
                {
                    break; // the frame's own root: the anchor is 0 and the path runs from it
                }
                uint32_t ordinal = 0;
                for (uint32_t child = frame->elements[parent].first_child; child && child != node; child = frame->elements[child].next_sibling)
                {
                    ordinal++;
                }
                if (depth < PYCO_COUNT_OF(ordinals))
                {
                    ordinals[depth++] = ordinal;
                }
                else
                {
                    too_deep = true;
                }
                node = parent;
            }
            inspector->selection_anchor = node ? frame->elements[node].id : 0;
            if (too_deep)
            {
                return; // deeper than the path can hold: the ancestor is selected, which is graceful
            }
            for (uint32_t step = 0; step < depth; step++)
            {
                inspector->selection_path[step] = ordinals[depth - 1 - step]; // recorded child-first, kept anchor-first
            }
            inspector->selection_depth = depth;
        }

        // The selection in this frame's tree, 0 when nothing there answers to it.
        static uint32_t _inspector_selected(const _frame_t *frame, const _inspector_t *inspector)
        {
            if (!inspector->has_selection)
            {
                return 0;
            }
            uint32_t node = inspector->selection_anchor ? _id_set_find(&frame->ids, inspector->selection_anchor)
                                                        : (frame->root_layer_count ? frame->root_layers[0].element : 0);
            for (uint32_t step = 0; step < inspector->selection_depth && node; step++)
            {
                uint32_t child = frame->elements[node].first_child;
                for (uint32_t ordinal = 0; child && ordinal < inspector->selection_path[step]; ordinal++)
                {
                    child = frame->elements[child].next_sibling;
                }
                node = child;
            }
            return node < frame->element_count ? node : 0;
        }

        void _inspector_pick(_context_t *state, const _frame_t *frame, uint32_t element)
        {
            state->inspector.picking = false;
            _inspector_select(state, frame, element);
            state->inspector.pane = _pane_t::element;
        }

        void _inspector_log_key(_context_t *state, application::key_t key, uint32_t modifiers, bool repeat, uint64_t id, _key_fate_t fate)
        {
            _inspector_t *inspector = &state->inspector;
            if (inspector->key_count >= INSPECTOR_KEY_LOG)
            {
                return; // the oldest of the frame are kept: a key held down must not push out the chord that opened the dialog
            }
            inspector->keys[inspector->key_count++] = {key, modifiers, id, repeat, fate};
        }

        void _inspector_keys_clear(_context_t *state)
        {
            state->inspector.key_count = 0;
        }

        // The chord toggles the inspector; the same chord with Shift added toggles pick mode and
        // shows the inspector, so picking needs no pointer trip to the panel - which is the
        // point of it, since what is being picked is often under a popup that a click would
        // dismiss. A chord that already asks for Shift, or for MODIFIER_ANY, has no pick
        // variant: there is no spare modifier left to say it with.
        bool _inspector_shortcut(_context_t *state, application::key_t key, uint32_t modifiers)
        {
            _inspector_t *inspector = &state->inspector;
            if (inspector->no_shortcut || inspector->shortcut.key != key)
            {
                return false;
            }
            uint32_t wanted = inspector->shortcut.modifiers;
            bool pick = false;
            if (wanted != MODIFIER_ANY)
            {
                if ((modifiers & ~application::MODIFIER_SHIFT) != (wanted & ~application::MODIFIER_SHIFT))
                {
                    return false;
                }
                bool shifted = (modifiers & application::MODIFIER_SHIFT) != 0;
                if (shifted != ((wanted & application::MODIFIER_SHIFT) != 0))
                {
                    pick = shifted;
                    if (!pick)
                    {
                        return false;
                    }
                }
            }
            if (pick)
            {
                inspector->shown = true;
                inspector->picking = !inspector->picking;
            }
            else
            {
                inspector->shown = !inspector->shown;
                inspector->picking = false;
            }
            return true;
        }

        void _inspector_phase(_context_t *state, float64_t *field)
        {
            float64_t when = now();
            if (field)
            {
                *field += (when - state->inspector.phase_start) * 1000000.0;
            }
            state->inspector.phase_start = when;
        }

        void _inspector_frame(_context_t *state, const _builder_t *builder)
        {
            _inspector_t *inspector = &state->inspector;
            inspector->open.number = builder->frame;
            inspector->open.elements = builder->elements.length ? builder->elements.length - 1 : 0;
            inspector->open.primitives = builder->primitives.length;
            inspector->timings[builder->frame % INSPECTOR_TIMING_FRAMES] = inspector->open;
            inspector->timing_count = minimum(inspector->timing_count + 1, (uint32_t)INSPECTOR_TIMING_FRAMES);
            inspector->open = {};
        }

        // **The step counts the app's primitives and not the inspector's**: its limit is
        // the first N primitives outside the inspector's band, and a renderer draws by an index
        // into the buffer - the one place the first is turned into the second. Not a tail of the
        // buffer: the overlay buffers are emitted after every root, the inspector's included, so
        // an index kept from one frame names another primitive once the inspector draws more or
        // less in front of them. The inspector's own primitives are drawn whatever the limit.
        uint32_t _inspector_primitive_limit(const _context_t *state, const _frame_t *frame)
        {
            uint32_t wanted = state->inspector.shown ? state->inspector.primitive_limit : 0;
            if (!wanted)
            {
                return 0;
            }
            uint32_t counted = 0;
            for (uint32_t index = 0; index < frame->primitive_count; index++)
            {
                if ((1u << _primitive_band(frame->primitives[index])) != BAND_INSPECTOR && ++counted == wanted)
                {
                    return index + 1;
                }
            }
            return 0; // no more of the app's than that: nothing is held back
        }

        void _inspector_measure(_context_t *state, bool upload, float64_t started)
        {
            const _frame_t *frame = _last_ended(state);
            if (!frame)
            {
                return;
            }
            _timing_t *record = &state->inspector.timings[frame->number % INSPECTOR_TIMING_FRAMES];
            if (record->number != frame->number)
            {
                return;
            }
            float64_t elapsed = (now() - started) * 1000000.0;
            if (upload)
            {
                record->upload += elapsed;
            }
            else
            {
                record->draw += elapsed;
            }
        }

        void _inspector_weighed(_context_t *state, uint32_t culled)
        {
            const _frame_t *frame = _last_ended(state);
            if (!frame)
            {
                return;
            }
            _timing_t *record = &state->inspector.timings[frame->number % INSPECTOR_TIMING_FRAMES];
            if (record->number != frame->number)
            {
                return;
            }
            record->culled = culled; // set, not added: an upload asked twice weighs the same frame twice
        }

        void _inspector_texts(_context_t *state, uint32_t measured, uint32_t on_workers)
        {
            state->inspector.open.texts += measured;
            state->inspector.open.parallel_texts += on_workers;
        }

        void show_inspector(context_t handle, bool shown)
        {
            _context_t *state = _context(handle);
            if (!state)
            {
                set_error("ui: show_inspector: invalid context");
                return;
            }
            state->inspector.shown = shown;
            if (!shown)
            {
                state->inspector.picking = false;
            }
        }

        bool inspector_shown(context_t handle)
        {
            const _context_t *state = _context(handle);
            return state && state->inspector.shown;
        }

        // The ring's record for the last frame that ended, which is the one `upload` and
        // `draw` were charged to after it did. Nothing is measured for this: the phases are
        // timed whether or not the inspector is shown, and this hands the same record its
        // Timing pane draws to whoever asks.
        frame_statistics_t statistics(context_t handle)
        {
            frame_statistics_t out = {};
            _context_t *state = _context(handle);
            const _frame_t *frame = state ? _last_ended(state) : nullptr;
            if (!frame)
            {
                return out;
            }
            const _timing_t &record = state->inspector.timings[frame->number % INSPECTOR_TIMING_FRAMES];
            if (record.number != frame->number)
            {
                return out;
            }
            out.number = record.number;
            out.input = record.input;
            out.declaration = record.declaration;
            out.inspector = record.inspector;
            out.measure = record.measure;
            out.layout = record.layout;
            out.emit = record.emit;
            out.upload = record.upload;
            out.draw = record.draw;
            out.elements = record.elements;
            out.primitives = record.primitives;
            out.texts = record.texts;
            out.parallel_texts = record.parallel_texts;
            out.culled = record.culled;
#if !defined(PYCO_NO_GRAPHICS)
            // Worked out here, from the uploaded frame's verdicts, and kept for the frame: an application
            // that never asks pays nothing for them. 0 unless the frame shown is the one the context uploaded.
            _gpu_counted_pixels(state, frame, &out.shaded_pixels, &out.clipped_pixels);
#endif
            return out;
        }

        // ---- the panel --------------------------------------------------------------------

        struct _panel_t
        {
            _context_t *state;
            _builder_t *builder;
            builder_t handle;
            const _frame_t *frame; // the frame the panes read: the previous one, the last that was solved
            _inspector_t *inspector;
            ui::theme_t theme;
            float32_t row_height;
            uint32_t hover;           // the element a hovered row wants outlined; 0 = none
            uint32_t hover_primitive; // the primitive a hovered row wants outlined, plus one; 0 = none
        };

        struct _row_result_t
        {
            bool activated;
            bool hovered;
        };

        struct _list_t // a scrolled list of fixed-height rows, of which only the visible window is declared
        {
            uint64_t id;
            uint32_t count;
            uint32_t first, last;
            float32_t height;
        };

        static const char *_format(_panel_t *panel, const char *format, ...) PYCO_PRINTF_LIKE(2, 3);
        static const char *_format(_panel_t *panel, const char *format, ...)
        {
            char buffer[512];
            va_list arguments;
            va_start(arguments, format);
            int written = vsnprintf(buffer, sizeof(buffer), format, arguments);
            va_end(arguments);
            size_t length = written < 0 ? 0 : minimum((size_t)written, sizeof(buffer) - 1);
            char *copy = allocate_array<char>(&panel->builder->allocator, length + 1);
            if (!copy)
            {
                _abandon(panel->builder, "the inspector's words"); // its declaration is the frame's, at end: one rule
                return "";
            }
            memcpy(copy, buffer, length);
            copy[length] = 0;
            return copy;
        }

        static void _append_text(char *buffer, size_t capacity, size_t *length, const char *text)
        {
            int written = snprintf(buffer + *length, capacity - *length, "%s", text);
            *length = written < 0 ? *length : minimum(*length + (size_t)written, capacity - 1);
        }

        // What an item's drag carries and what it takes when one is dropped on it, by format - the
        // question a drag that will not land is asked about. A drag with no payload is the gesture
        // alone and carries nothing.
        static const char *_drag_text(_panel_t *panel, const item_options_t &options)
        {
            char buffer[512] = "";
            size_t length = 0;
            const drag_source_t *source = options.drag_source;
            if (source)
            {
                for (uint32_t index = 0; index < source->flavor_count + source->format_count; index++)
                {
                    _append_text(buffer, sizeof(buffer), &length, index ? ", " : "");
                    _append_text(buffer, sizeof(buffer), &length, index < source->flavor_count ? source->flavors[index].mime_type : source->formats[index - source->flavor_count]);
                }
            }
            else
            {
                _append_text(buffer, sizeof(buffer), &length, options.drag ? "a gesture" : "-");
            }
            _append_text(buffer, sizeof(buffer), &length, " / ");
            const drop_target_t *target = options.drop_target;
            for (uint32_t index = 0; target && index < target->format_count; index++)
            {
                _append_text(buffer, sizeof(buffer), &length, index ? ", " : "");
                _append_text(buffer, sizeof(buffer), &length, target->formats[index]);
            }
            if (!target)
            {
                _append_text(buffer, sizeof(buffer), &length, "-");
            }
            return _format(panel, "%s", buffer);
        }

        // Pixels in points by `scale`: an element's own - its points measured
        // from the window's origin, as every door says a place inside a zoom - or the window's.
        static const char *_rectangle_text(_panel_t *panel, rectangle_t rectangle, float32_t scale)
        {
            return _format(panel, "%.0f, %.0f  %.0f x %.0f", rectangle.x / scale, rectangle.y / scale, rectangle.width / scale, rectangle.height / scale);
        }

        static const char *_color_text(_panel_t *panel, color_t color)
        {
            return _format(panel, "%02x%02x%02x%02x", (uint32_t)(clamp(color.r, 0.0f, 1.0f) * 255.0f + 0.5f), (uint32_t)(clamp(color.g, 0.0f, 1.0f) * 255.0f + 0.5f),
                           (uint32_t)(clamp(color.b, 0.0f, 1.0f) * 255.0f + 0.5f), (uint32_t)(clamp(color.a, 0.0f, 1.0f) * 255.0f + 0.5f));
        }

        static const char *_paint_text(_panel_t *panel, const paint_t &paint)
        {
            switch (paint.kind)
            {
            case paint_kind_t::solid:
                return _format(panel, "solid %s", _color_text(panel, paint.color));
            case paint_kind_t::gradient:
            {
                // A run by the name its pool slot has, which is what a theme file calls it and what
                // a person looking at a skin needs; an app's own run by its size; the pair by its ends.
                static const char *const KINDS[3] = {"linear", "radial", "angular"};
                const char *kind = KINDS[minimum((uint32_t)paint.geometry.kind, 2u)];
                if (paint.gradient)
                {
                    const char *name = _gradient_name(panel->state, paint.gradient);
                    uint32_t stops = minimum(paint.gradient->stop_count, GRADIENT_MAXIMUM_STOPS);
                    return name ? _format(panel, "gradient \"%s\" %s, %u stops", name, kind, stops) : _format(panel, "gradient %s, %u stops", kind, stops);
                }
                return _format(panel, "gradient %s %s -> %s", kind, _color_text(panel, paint.color), _color_text(panel, paint.color_end));
            }
            case paint_kind_t::image:
                return (paint.slices.left.set || paint.slices.top.set || paint.slices.right.set || paint.slices.bottom.set) ? "nine-slice image" : "image";
            case paint_kind_t::unset:
            default:
                return "unset";
            }
        }

        static const char *_length_text(_panel_t *panel, length_t length)
        {
            if (!length.set)
            {
                return "unset";
            }
            return _format(panel, "%g%s", (double)length.value, length.device_pixels ? " px" : " pt");
        }

        static const char *_extent_text(_panel_t *panel, extent_t extent)
        {
            const char *kind = extent.kind == extent_kind_t::fixed ? "fixed" : extent.kind == extent_kind_t::grow  ? "grow"
                                                                           : extent.kind == extent_kind_t::percent ? "percent"
                                                                                                                   : "fit";
            char bounds[64] = "";
            if (extent.minimum > 0.0f || extent.maximum > 0.0f)
            {
                char floor_text[24] = "none";
                char ceiling_text[24] = "none"; // 0 is unbounded in both, so it must not read as zero
                if (extent.minimum > 0.0f)
                {
                    snprintf(floor_text, sizeof(floor_text), "%g", (double)extent.minimum);
                }
                if (extent.maximum > 0.0f)
                {
                    snprintf(ceiling_text, sizeof(ceiling_text), "%g", (double)extent.maximum);
                }
                snprintf(bounds, sizeof(bounds), "  [%s .. %s]", floor_text, ceiling_text);
            }
            if (extent.kind == extent_kind_t::fit)
            {
                return _format(panel, "%s%s", kind, bounds);
            }
            return _format(panel, "%s %g%s", kind, (double)extent.value, bounds);
        }

        static const char *_alignment_text(alignment_t alignment)
        {
            switch (alignment)
            {
            case alignment_t::center:
                return "center";
            case alignment_t::end:
                return "end";
            case alignment_t::stretch:
                return "stretch";
            case alignment_t::space_between:
                return "space_between";
            case alignment_t::space_around:
                return "space_around";
            case alignment_t::space_evenly:
                return "space_evenly";
            case alignment_t::start:
            default:
                return "start";
            }
        }

        static const char *_kind_text(layer_kind_t kind)
        {
            switch (kind)
            {
            case layer_kind_t::menu:
                return "menu";
            case layer_kind_t::tooltip:
                return "tooltip";
            case layer_kind_t::modal:
                return "modal";
            case layer_kind_t::overlay:
                return "overlay";
            case layer_kind_t::popup:
            default:
                return "popup";
            }
        }

        static constexpr const char *ROLE_NAMES[] = {"none", "button", "checkbox", "radio", "toggle", "text", "text_field", "list", "list_item", "tree_item",
                                                     "table_cell", "tab", "menu", "menu_item", "slider", "link", "image", "separator", "group", "scrollbar"};
        static_assert(PYCO_COUNT_OF(ROLE_NAMES) == (uint32_t)role_t::scrollbar + 1, "every role_t needs a name here");

        static const char *_role_text(role_t role)
        {
            uint32_t index = (uint32_t)role;
            return index < PYCO_COUNT_OF(ROLE_NAMES) ? ROLE_NAMES[index] : "none";
        }

        // **Every kind by its name, and no `default:`**, so -Wswitch refuses the next kind added
        // without one. A default here once read eleven of the eighteen as "none" in the Warnings
        // pane - every kind added after the first seven, a component's own included - and nothing
        // said so. The return after the switch is for a value
        // outside the enum, which the switch cannot name.
        static const char *_diagnostic_text(diagnostic_kind_t kind)
        {
            switch (kind)
            {
            case diagnostic_kind_t::none:
                return "none";
            case diagnostic_kind_t::duplicate_id:
                return "duplicate_id";
            case diagnostic_kind_t::unbalanced:
                return "unbalanced";
            case diagnostic_kind_t::unspliced:
                return "unspliced";
            case diagnostic_kind_t::meaningless_alignment:
                return "meaningless_alignment";
            case diagnostic_kind_t::scroll_without_id:
                return "scroll_without_id";
            case diagnostic_kind_t::anonymous_item:
                return "anonymous_item";
            case diagnostic_kind_t::layer_without_id:
                return "layer_without_id";
            case diagnostic_kind_t::layer_never_declared:
                return "layer_never_declared";
            case diagnostic_kind_t::invalid_text_runs:
                return "invalid_text_runs";
            case diagnostic_kind_t::degenerate_polygon:
                return "degenerate_polygon";
            case diagnostic_kind_t::revealed_width:
                return "revealed_width";
            case diagnostic_kind_t::band_conflict:
                return "band_conflict";
            case diagnostic_kind_t::merged_cells_overlap:
                return "merged_cells_overlap";
            case diagnostic_kind_t::merges_truncated:
                return "merges_truncated";
            case diagnostic_kind_t::state_orphan_id:
                return "state_orphan_id";
            case diagnostic_kind_t::reserved_pad_button:
                return "reserved_pad_button";
            case diagnostic_kind_t::waveform_summary_mismatch:
                return "waveform_summary_mismatch";
            case diagnostic_kind_t::invalid_drag_source:
                return "invalid_drag_source";
            case diagnostic_kind_t::drop_target_gone:
                return "drop_target_gone";
            case diagnostic_kind_t::invalid_pick_up:
                return "invalid_pick_up";
            case diagnostic_kind_t::drag_button_not_taken:
                return "drag_button_not_taken";
            case diagnostic_kind_t::part_read_ahead:
                return "part_read_ahead";
            case diagnostic_kind_t::declared_after_placement:
                return "declared_after_placement";
            case diagnostic_kind_t::invalid_zoom:
                return "invalid_zoom";
            case diagnostic_kind_t::anchor_not_absolute:
                return "anchor_not_absolute";
            case diagnostic_kind_t::row_not_named:
                return "row_not_named";
            case diagnostic_kind_t::invalid_anchor:
                return "invalid_anchor";
            case diagnostic_kind_t::hit_polygon_with_outset:
                return "hit_polygon_with_outset";
            case diagnostic_kind_t::outline_with_figures:
                return "outline_with_figures";
            case diagnostic_kind_t::hover_only_takes_input:
                return "hover_only_takes_input";
            case diagnostic_kind_t::collapse_with_parent_alone:
                return "collapse_with_parent_alone";
            case diagnostic_kind_t::invalid_size:
                return "invalid_size";
            case diagnostic_kind_t::invalid_completion:
                return "invalid_completion";
            case diagnostic_kind_t::too_many_passed_chords:
                return "too_many_passed_chords";
            }
            return "unknown";
        }

        // The name an id is shown by: the element that carries it in the frame being read.
        static const char *_id_name(_panel_t *panel, uint64_t identifier)
        {
            if (!identifier)
            {
                return "-";
            }
            uint32_t index = _id_set_find(&panel->frame->ids, identifier);
            if (!index)
            {
                return _format(panel, "%016llx (gone)", (unsigned long long)identifier);
            }
            const char *name = panel->frame->elements[index].name;
            return _format(panel, "%s #%08x", name ? name : "?", (uint32_t)(identifier >> 32));
        }

        // The frame's own tree is root 0 and its kind field means nothing (every root record
        // starts as a popup); only a floating root has a kind worth showing.
        static const char *_layer_text(_panel_t *panel, uint32_t layer_index)
        {
            const _root_layer_t *layer = &panel->frame->root_layers[layer_index];
            if (!layer_index)
            {
                return "the frame's tree";
            }
            return _format(panel, "%s%s", _kind_text(layer->kind), layer->inspector ? " (the inspector's)" : "");
        }

        // ---- rows -------------------------------------------------------------------------

        static void _cell(_panel_t *panel, const char *value, color_t color, extent_t width)
        {
            ui::text(panel->handle, value ? value : "-", {.truncate = pyco::text::truncate_t::end, .align = pyco::text::align_t::left, .width = width, .style = {.text = solid(color)}});
        }

        static void _begin_row(_panel_t *panel)
        {
            begin_box(panel->handle, {.width = grow(), .height = fixed(panel->row_height), .direction = direction_t::row, .gap = points(6.0f), .padding = edges(2.0f, 0.0f), .align_y = alignment_t::center});
        }

        static void _field(_panel_t *panel, const char *name, const char *value)
        {
            _begin_row(panel);
            _cell(panel, name, panel->theme.text_muted, fixed(118.0f));
            _cell(panel, value, panel->theme.text, grow());
            end_box(panel->handle);
        }

        static void _heading(_panel_t *panel, const char *label)
        {
            begin_box(panel->handle, {.width = grow(), .height = fixed(panel->row_height + 6.0f), .padding = edges(2.0f, 3.0f), .align_y = alignment_t::end});
            _cell(panel, label, panel->theme.accent, grow());
            end_box(panel->handle);
        }

        // A control's fill depends on the state the resolve gave it, which begin_item reports
        // only after the box was handed over - so the item itself draws nothing and a child
        // that grows to fill it carries the paint. One frame late is not good enough for a
        // hover, and this is exact.
        static bool _button(_panel_t *panel, const char *label, bool active)
        {
            const ui::theme_t &theme = panel->theme;
            item_options_t options = {.no_blur = true, .no_focus_ring = true, .role = role_t::button};
            item_t button = begin_item(panel->handle, {.id = label, .height = fixed(panel->row_height + 4.0f)}, options);
            bool hovered = button.state == control_state_t::hovered || button.state == control_state_t::active;
            color_t fill = active ? theme.accent : (hovered ? theme.button_surface_hovered : theme.button_surface);
            color_t label_color = active ? theme.text_on_accent : theme.text_on_button_surface;
            begin_box(panel->handle, {.height = grow(), .padding = edges(6.0f, 0.0f), .align_y = alignment_t::center, .style = {.fill = solid(fill), .corner_radius = corners(3.0f), .text = solid(label_color)}});
            ui::text(panel->handle, label);
            end_box(panel->handle);
            end_box(panel->handle);
            return button.activated;
        }

        // A pane whose rows are declared whole (there are a few dozen of them): a plain scroll
        // container, no windowing.
        static void _begin_scroll(_panel_t *panel, const char *name)
        {
            begin_box(panel->handle, {.id = name, .width = grow(), .height = grow(), .overflow = overflow_t::scroll_y, .scrollbars = true});
        }

        static void _end_scroll(_panel_t *panel)
        {
            end_box(panel->handle);
        }

        // The visible window of a list of fixed-height rows: the rows outside it are two
        // spacers, so a ten-thousand-element tree costs the rows on screen and nothing else.
        static void _begin_list(_panel_t *panel, _list_t *list, const char *name, uint32_t count)
        {
            list->id = id(panel->handle, name);
            list->count = count;
            list->height = panel->row_height;
            element_result_t result = element_result(panel->handle, list->id);
            float32_t viewport = result.present ? result.rectangle.height / result.scale : 0.0f; // by the scale it was solved at
            const _scroll_state_t *scroll = (const _scroll_state_t *)ui::state(panel->handle, list->id, panel->state->scroll_kind);
            float64_t content = (float64_t)count * (float64_t)list->height;
            float64_t offset = scroll ? clamp(scroll->y, 0.0, maximum(content - (float64_t)viewport, 0.0)) : 0.0;
            uint32_t visible = viewport > 0.0f ? (uint32_t)(viewport / list->height) + 2 : 48;
            list->first = (uint32_t)(offset / (float64_t)list->height);
            list->first = list->first < count ? list->first : count;
            list->last = minimum(count, list->first + visible);
            begin_box(panel->handle, {.id = name, .width = grow(), .height = grow(), .overflow = overflow_t::scroll_y, .scrollbars = true});
            spacer(panel->handle, (float32_t)list->first * list->height);
        }

        static void _end_list(_panel_t *panel, const _list_t *list)
        {
            spacer(panel->handle, (float32_t)(list->count - list->last) * list->height);
            end_box(panel->handle);
        }

        // One selectable row of a list: its own item, striped, marked when selected, and the
        // element it stands for is outlined on screen while it is hovered.
        static _row_result_t _row(_panel_t *panel, uint64_t key, uint32_t index, bool selected, uint32_t highlight)
        {
            const ui::theme_t &theme = panel->theme;
            item_options_t options = {.no_blur = true, .no_focus_ring = true, .role = role_t::list_item};
            item_t row = begin_item(panel->handle, {.key = key, .width = grow(), .height = fixed(panel->row_height)}, options);
            bool hovered = row.state == control_state_t::hovered || row.state == control_state_t::active;
            color_t fill = selected ? theme.accent : (hovered ? theme.surface_hovered : (index & 1 ? theme.table_stripe : color_t{}));
            style_t style = {.fill = fill.a > 0.0f ? solid(fill) : paint_t{}};
            if (selected)
            {
                style.text = solid(theme.text_on_accent);
            }
            begin_box(panel->handle, {.width = grow(), .height = grow(), .direction = direction_t::row, .gap = points(6.0f), .padding = edges(4.0f, 0.0f), .align_y = alignment_t::center, .style = style});
            if (hovered && highlight)
            {
                panel->hover = highlight;
            }
            return {row.activated, hovered};
        }

        static void _end_row(_panel_t *panel)
        {
            end_box(panel->handle); // the fill
            end_box(panel->handle); // the item
        }

        // ---- which elements a pane shows --------------------------------------------------

        static bool _is_inspector_element(const _frame_t *frame, uint32_t index)
        {
            uint32_t root = frame->elements[index].root;
            uint32_t layer_index = _layer_index(frame, root);
            return layer_index < frame->root_layer_count && frame->root_layers[layer_index].inspector;
        }

        static bool _matches_filter(const _inspector_t *inspector, const char *name)
        {
            if (!inspector->filter_length)
            {
                return true;
            }
            if (!name)
            {
                return false;
            }
            for (const char *at = name; *at; at++)
            {
                uint32_t offset = 0;
                while (offset < inspector->filter_length && at[offset])
                {
                    char left = at[offset];
                    char right = inspector->filter[offset];
                    left = left >= 'A' && left <= 'Z' ? (char)(left + 32) : left;
                    right = right >= 'A' && right <= 'Z' ? (char)(right + 32) : right;
                    if (left != right)
                    {
                        break;
                    }
                    offset++;
                }
                if (offset == inspector->filter_length)
                {
                    return true;
                }
            }
            return false;
        }

        // The elements the Tree pane lists, in the frame's preorder: the inspector's own left
        // out unless it was asked for, and the filter applied to names.
        static uint32_t *_tree_rows(_panel_t *panel, uint32_t *count)
        {
            const _frame_t *frame = panel->frame;
            list_t<uint32_t> rows = {};
            list_init(&rows, &panel->builder->allocator, frame->walk_count ? frame->walk_count : 1); // no cap: the rows are windowed, so this array is the whole cost
            for (uint32_t position = 0; position < frame->walk_count; position++)
            {
                uint32_t index = frame->preorder[position];
                if (!panel->inspector->show_own && _is_inspector_element(frame, index))
                {
                    continue;
                }
                if (!_matches_filter(panel->inspector, frame->elements[index].name))
                {
                    continue;
                }
                if (!list_push(&rows, index))
                {
                    _abandon(panel->builder, "the inspector's rows");
                    break;
                }
            }
            *count = rows.length;
            return rows.data;
        }

        // ---- the panes --------------------------------------------------------------------

        static void _pane_tree(_panel_t *panel)
        {
            _inspector_t *inspector = panel->inspector;
            const _frame_t *frame = panel->frame;

            // the filter: an ordinary text_input item, since there is no field component yet
            item_options_t filter_options = {.focusable = true, .tab_stop = true, .no_activation_keys = true, .text_input = true, .role = role_t::text_field};
            const chord_t filter_keys[] = {{application::key_t::backspace, 0}, {application::key_t::escape, 0}};
            filter_options.keys = filter_keys;
            filter_options.key_count = PYCO_COUNT_OF(filter_keys);
            item_t filter = begin_item(panel->handle, {.id = "filter", .width = grow(), .height = fixed(panel->row_height + 6.0f)}, filter_options);
            begin_box(panel->handle, {.width = grow(), .height = grow(), .padding = edges(5.0f, 0.0f), .align_y = alignment_t::center, .style = {.fill = solid(panel->theme.surface), .border = solid(filter.focused ? panel->theme.focus_ring : panel->theme.border), .border_width = points(1.0f), .corner_radius = corners(3.0f)}});
            _cell(panel, inspector->filter_length ? inspector->filter : "filter by name", inspector->filter_length ? panel->theme.text : panel->theme.text_muted, grow());
            end_box(panel->handle);
            end_box(panel->handle);
            if (filter.typed)
            {
                // all of it or none: a UTF-8 sequence cut at the capacity would leave the
                // filter holding a byte that is not a character
                size_t typed_length = strlen(filter.typed);
                if (inspector->filter_length + typed_length + 1 <= INSPECTOR_FILTER_CAPACITY)
                {
                    memcpy(inspector->filter + inspector->filter_length, filter.typed, typed_length);
                    inspector->filter_length += (uint32_t)typed_length;
                    inspector->filter[inspector->filter_length] = 0;
                }
            }
            if (key_repeat(filter, {application::key_t::backspace, 0}) && inspector->filter_length)
            {
                while (inspector->filter_length && (inspector->filter[inspector->filter_length - 1] & 0xc0) == 0x80)
                {
                    inspector->filter[--inspector->filter_length] = 0; // back over a whole character, not one byte of one
                }
                inspector->filter[--inspector->filter_length] = 0;
            }
            if (key(filter, {application::key_t::escape, 0}))
            {
                inspector->filter_length = 0;
                inspector->filter[0] = 0;
            }

            uint32_t count = 0;
            uint32_t *rows = _tree_rows(panel, &count);
            _list_t list = {};
            _begin_list(panel, &list, "tree rows", count);
            for (uint32_t row = list.first; row < list.last; row++)
            {
                uint32_t index = rows[row];
                const _element_t *element = &frame->elements[index];
                bool selected = inspector->selected_element == index;
                if (_row(panel, index, row, selected, index).activated)
                {
                    _inspector_select(panel->state, frame, index);
                }
                spacer(panel->handle, (float32_t)element->depth * 7.0f);
                _cell(panel, element->item ? _format(panel, "%s *", element->name) : element->name, selected ? panel->theme.text_on_accent : panel->theme.text, fixed(120.0f));
                _cell(panel, _rectangle_text(panel, element->rectangle, element->scale), selected ? panel->theme.text_on_accent : panel->theme.text_muted, grow());
                _cell(panel, _format(panel, "L%u", _layer_index(frame, element->root)), selected ? panel->theme.text_on_accent : panel->theme.text_muted, fixed(22.0f));
                _end_row(panel);
            }
            _end_list(panel, &list);
        }

        enum class _inherited_t : uint32_t // the scope fields, which are the only ones with an origin to trace
        {
            text = 0,
            face,
            font_size,
            opacity,
        };

        // Where an inherited style field was resolved from: the element's own box, the nearest
        // ancestor that set it, or the theme. The walk follows `parent` all the way, floating
        // roots included - a popup's scope is the scope of the element that declared it, so
        // stopping at the root would report "theme" for a color the popup did inherit.
        static const char *_origin(_panel_t *panel, uint32_t element, _inherited_t field)
        {
            const _frame_t *frame = panel->frame;
            for (uint32_t node = element; node; node = frame->elements[node].parent)
            {
                const _element_t *record = &frame->elements[node];
                if (!record->box)
                {
                    continue; // a scope element or a root: no style of its own
                }
                const style_t &style = frame->boxes[record->box].style;
                bool set = false;
                switch (field)
                {
                case _inherited_t::text:
                    set = style.text.kind != paint_kind_t::unset;
                    break;
                case _inherited_t::face:
                    set = handle_is_valid(style.face.handle);
                    break;
                case _inherited_t::font_size:
                    set = style.font_size.set;
                    break;
                case _inherited_t::opacity:
                    set = style.opacity.set;
                    break;
                }
                if (set)
                {
                    return node == element ? "element" : _format(panel, "inherited from %s", record->name ? record->name : "?");
                }
            }
            return "theme";
        }

        static void _pane_element(_panel_t *panel)
        {
            const _frame_t *frame = panel->frame;
            uint32_t index = panel->inspector->selected_element;
            if (!index || index >= frame->element_count)
            {
                _field(panel, "selection", "none - pick an element or click a row in Tree");
                return;
            }
            const _element_t *element = &frame->elements[index];
            const box_t *box = element->box ? &frame->boxes[element->box] : nullptr;
            _begin_scroll(panel, "element fields");
            _heading(panel, "declared");
            _field(panel, "name", element->name ? element->name : "-");
            _field(panel, "id", element->id ? _format(panel, "%016llx", (unsigned long long)element->id) : "anonymous");
            _field(panel, "source", element->source.file ? _format(panel, "%s:%u", element->source.file, element->source.line) : "not recorded (a release build, or a caller that passed none)");
            _field(panel, "depth", _format(panel, "%u", element->depth));
            if (box)
            {
                _field(panel, "width", _extent_text(panel, box->width));
                _field(panel, "height", _extent_text(panel, box->height));
                _field(panel, "direction", box->direction == direction_t::row ? "row" : "column");
                _field(panel, "gap", _length_text(panel, box->gap));
                _field(panel, "padding", _format(panel, "%s  %s  %s  %s", _length_text(panel, box->padding.left), _length_text(panel, box->padding.top), _length_text(panel, box->padding.right), _length_text(panel, box->padding.bottom)));
                _field(panel, "align x / y", _format(panel, "%s / %s", _alignment_text(box->align_x), _alignment_text(box->align_y)));
                _field(panel, "position", box->position == position_t::absolute ? (box->anchor.function ? "absolute, placed by its anchor in the solve (box_t::anchor)" : _format(panel, "absolute  %g, %g", (double)box->offset.x, (double)box->offset.y)) : (box->anchor.function ? "flow - its anchor is nothing on a box in a flow" : "flow"));
                // _box_overflow, not the raw field: a revealed() height clips whether the box
                // said so or not, and an inspector that reported "visible" for an element whose
                // children are being cut off is answering a different question than the one
                // being asked of it.
                overflow_t effective = _box_overflow(box);
                const char *overflow = effective == overflow_t::clip ? "clip" : effective == overflow_t::scroll_x ? "scroll_x"
                                                                            : effective == overflow_t::scroll_y   ? "scroll_y"
                                                                            : effective == overflow_t::scroll     ? "scroll"
                                                                                                                  : "visible";
                _field(panel, "overflow", overflow);
            }

            _heading(panel, "solved");
            _field(panel, "rectangle", _rectangle_text(panel, element->rectangle, element->scale));
            _field(panel, "clip", _rectangle_text(panel, element->clip, element->scale));
            uint32_t layer_index = _layer_index(frame, element->root);
            _field(panel, "layer", _format(panel, "%u - %s", layer_index, _layer_text(panel, layer_index)));
            _field(panel, "hidden", element->hidden ? "yes - a collapsing parent dropped it" : "no");
            if (element->flags & ELEMENT_TRANSFORM_ROOT)
            {
                _field(panel, "transform root", "yes - its children are in its local space");
            }
            if (element->flags & ELEMENT_VIRTUAL)
            {
                _field(panel, "virtual", "yes - its content is declared inside the solve");
            }

            _heading(panel, "style");
            if (box)
            {
                _field(panel, "fill", _paint_text(panel, box->style.fill));
                _field(panel, "border", _format(panel, "%s  %s", _paint_text(panel, box->style.border), _length_text(panel, box->style.border_width)));
                _field(panel, "corner radius", _length_text(panel, box->style.corner_radius.top_left));
                _field(panel, "shadow", box->style.shadow.color.a > 0.0f ? _format(panel, "%s  blur %s", _color_text(panel, box->style.shadow.color), _length_text(panel, box->style.shadow.blur)) : "none");
            }
            const scope_t &scope = frame->scopes[element->scope];
            _field(panel, "text", _format(panel, "%s  (%s)", _paint_text(panel, scope.text), _origin(panel, index, _inherited_t::text)));
            _field(panel, "face", _format(panel, "%s  (%s)", handle_is_valid(scope.face.handle) ? "set" : "the context's default", _origin(panel, index, _inherited_t::face)));
            _field(panel, "font size", _format(panel, "%s  (%s)", _length_text(panel, scope.font_size), _origin(panel, index, _inherited_t::font_size)));
            _field(panel, "opacity", _format(panel, "%s  (%s)", _length_text(panel, scope.opacity), _origin(panel, index, _inherited_t::opacity)));
            _field(panel, "disabled", scope.disabled ? "yes (inherited)" : (box && box->disabled ? "yes (its own)" : "no"));

            if (element->item)
            {
                const _item_record_t *record = &frame->items[element->item];
                _heading(panel, "item");
                _field(panel, "role", _role_text(record->options.role));
                _field(panel, "focusable", record->options.tab_stop ? "yes, a tab stop" : (record->options.focusable ? "yes" : "no"));
                _field(panel, "buttons", _format(panel, "%s%s%s", (record->options.buttons & POINTER_BUTTON_RIGHT) ? "right " : "", (record->options.buttons & POINTER_BUTTON_MIDDLE) ? "middle " : "", (!record->options.buttons || (record->options.buttons & POINTER_BUTTON_LEFT)) ? "left" : ""));
                _field(panel, "drag / drop", _drag_text(panel, record->options));
                _field(panel, "chords", _format(panel, "%u keys, %u focus keys, %u hot", record->options.key_count, record->options.focus_key_count, record->options.hot_key_count));
                _field(panel, "disabled", record->disabled ? "yes" : "no");
                const _resolved_t *resolved = &panel->state->resolved;
                uint32_t slot = record->id ? _id_set_find(&resolved->by_id, record->id) : 0;
                const item_t *result = slot ? &resolved->items[slot - 1] : nullptr;
                const char *flags = result ? _format(panel, "%s%s%s%s%s", result->hovered ? "hovered " : "", result->pressed ? "pressed " : "", result->held ? "held " : "", result->focused ? "focused " : "", result->dragging ? "dragging" : "") : nullptr;
                _field(panel, "this frame", !result ? "no results (it was not declared this frame)" : (flags[0] ? flags : "idle"));
            }

            _heading(panel, "state");
            uint32_t entries = 0;
            for (uint32_t slot = 0; element->id && map_next(&panel->state->share->store, &slot); slot++) // an anonymous element has no entries: the store refuses id 0
            {
                if (panel->state->share->store.keys[slot].id != element->id)
                {
                    continue;
                }
                const _state_kind_t *kind = &panel->state->share->kinds.data[panel->state->share->store.keys[slot].kind - 1];
                _field(panel, kind->name, _format(panel, "%u bytes, %s", kind->size, kind->lifetime == state_lifetime_t::persistent ? "persistent" : "while declared"));
                entries++;
            }
            if (!entries)
            {
                _field(panel, "entries", element->id ? "none" : "none - an anonymous element can hold none");
            }
            _end_scroll(panel);
        }

        static void _pane_state(_panel_t *panel)
        {
            _begin_scroll(panel, "store fields");
            _heading(panel, "kinds");
            for (uint32_t kind_index = 0; kind_index < panel->state->share->kinds.length; kind_index++)
            {
                const _state_kind_t *kind = &panel->state->share->kinds.data[kind_index];
                _field(panel, kind->name, _format(panel, "%u live, %u bytes each, %s", kind->count, kind->size, kind->lifetime == state_lifetime_t::persistent ? "persistent" : "while declared"));
            }
            _heading(panel, "entries");
            uint32_t orphans = 0;
            uint32_t shown = 0;
            uint32_t listed = 0;
            uint32_t owned = 0;
            for (uint32_t slot = 0; map_next(&panel->state->share->store, &slot); slot++)
            {
                const _state_key_t &key = panel->state->share->store.keys[slot];
                if (panel->state->share->store.values[slot].owner != panel->state->context_id)
                {
                    continue; // another window's, in a share group: its own inspector lists it
                }
                owned++;
                const _state_kind_t *kind = &panel->state->share->kinds.data[key.kind - 1];
                uint32_t element = _id_set_find(&panel->frame->ids, key.id);
                orphans += element ? 0 : 1;
                if (shown++ >= INSPECTOR_ROWS)
                {
                    continue;
                }
                const char *name = element ? panel->frame->elements[element].name : nullptr;
                _field(panel, kind->name, element ? _format(panel, "%s  #%08x", name ? name : "?", (uint32_t)(key.id >> 32)) : _format(panel, "orphan  #%08x", (uint32_t)(key.id >> 32)));
                listed++;
            }
            if (shown > listed)
            {
                _field(panel, "not listed", _format(panel, "%u more (ui::INSPECTOR_ROWS is %u)", shown - listed, (uint32_t)INSPECTOR_ROWS));
            }
            _heading(panel, "totals");
            _field(panel, "entries", _format(panel, "%u", owned));
            if (panel->state->share->members > 1)
            {
                _field(panel, "the group's", _format(panel, "%u, in %u windows", panel->state->share->store.length, panel->state->share->members));
            }
            _field(panel, "orphans", _format(panel, "%u - a count that only grows is a component that never releases", orphans));
            _end_scroll(panel);
        }

        static const char *_primitive_kind_text(uint32_t kind)
        {
            switch ((_primitive_kind_t)kind)
            {
            case _primitive_kind_t::glyph:
                return "glyph";
            case _primitive_kind_t::image:
                return "image";
            case _primitive_kind_t::quad:
                return "quad";
            case _primitive_kind_t::mask:
                return "mask";
            case _primitive_kind_t::color_glyph:
                return "color glyph";
            case _primitive_kind_t::mask_pending:
                return "mask to make"; // never in a frame's records: named, so the switch names every kind
            case _primitive_kind_t::decoration_pending:
                return "decoration to make"; // likewise
            case _primitive_kind_t::rect:
            default:
                return "rect";
            }
        }

        static void _pane_render(_panel_t *panel)
        {
            const _frame_t *frame = panel->frame;
            _inspector_t *inspector = panel->inspector;

            // **What the pane is about is the app's buffer**, as every pane leaves the
            // inspector's own out unless "own" is on: its list, its summary and its step. With them
            // in, a hovered row's outline - the inspector's own primitive - was in the buffer the
            // next frame listed, and the pane never came to rest under a pointer resting on it.
            // `listed` is what the pane shows, in the buffer's order; `ranks` is each one's place
            // among the app's primitives, which is what the step counts whatever "own" says, the
            // inspector's own being drawn whatever the limit.
            uint32_t *listed = allocate_array<uint32_t>(&panel->builder->allocator, maximum(frame->primitive_count, 1u));
            uint32_t *ranks = allocate_array<uint32_t>(&panel->builder->allocator, maximum(frame->primitive_count, 1u));
            if (!listed || !ranks)
            {
                _abandon(panel->builder, "the inspector's buffer list");
                return;
            }
            uint32_t listed_count = 0;
            uint32_t app_count = 0;
            for (uint32_t index = 0; index < frame->primitive_count; index++)
            {
                bool own = (1u << _primitive_band(frame->primitives[index])) == BAND_INSPECTOR;
                if (own && !inspector->show_own)
                {
                    continue;
                }
                listed[listed_count] = index;
                ranks[listed_count] = own ? UINT32_MAX : app_count;
                listed_count++;
                app_count += own ? 0 : 1;
            }

            // The step track: a drag along it sets how many primitives are drawn. The travel is
            // taken from the press position plus the drag's total, not from the pointer inside
            // the item - `pointer` is only written while the item is hot, so a drag that leaves
            // the track would freeze. The inspector's own band is never limited, or the track
            // would go with the frame it is stepping through.
            item_options_t track_options = {.drag = true, .drag_threshold = 1.0f, .no_blur = true, .no_focus_ring = true, .role = role_t::slider};
            item_t track = begin_item(panel->handle, {.id = "step", .width = grow(), .height = fixed(panel->row_height + 6.0f)}, track_options);
            float32_t fraction = app_count ? (float32_t)(inspector->primitive_limit ? inspector->primitive_limit : app_count) / (float32_t)app_count : 1.0f;
            begin_box(panel->handle, {.width = grow(), .height = grow(), .padding = edges(5.0f, 0.0f), .align_y = alignment_t::center, .style = {.fill = solid(panel->theme.surface), .corner_radius = corners(3.0f)}});
            begin_box(panel->handle, {.width = percent(clamp(fraction, 0.0f, 1.0f), 2.0f), .height = fixed(3.0f), .style = {.fill = solid(panel->theme.accent), .corner_radius = corners(1.5f)}}); // a floor of 2 points, or the handle vanishes at the far left
            end_box(panel->handle);
            end_box(panel->handle);
            end_box(panel->handle);
            if (track.rectangle.width > 0.0f && app_count)
            {
                if (track.pressed)
                {
                    inspector->step_grab = clamp(track.pointer.x / track.rectangle.width, 0.0f, 1.0f);
                }
                if (track.pressed || track.dragging)
                {
                    float32_t position = clamp(inspector->step_grab + track.drag_total.x / track.rectangle.width, 0.0f, 1.0f);
                    uint32_t limit = (uint32_t)(position * (float32_t)app_count + 0.5f);
                    inspector->primitive_limit = limit >= app_count ? 0 : maximum(limit, 1u); // 0 is "no limit", so the track's floor is one primitive
                }
            }

            // One pass over the buffer for everything the summary reports: the counts by kind,
            // the counts by layer, and the runs the gpu renderer would draw it in. The runs are
            // planned by the rule render_gpu.cpp's _plan_runs asks (`_textures_join`) - a run carries
            // a coverage page, a color page and an image slot and breaks when one would have to
            // change, or the band does - so the number here is the number of draws, not an
            // approximation of one.
            uint32_t kinds[6] = {};
            // one slot per root plus one for the overlay buffers, which emission tags with the
            // layer number past the last root - without it their primitives would be in the
            // total and in no row, and the rows would not add up
            uint32_t layer_slots = frame->root_layer_count + 1;
            uint32_t *by_layer = allocate_array<uint32_t>(&panel->builder->allocator, layer_slots);
            if (!by_layer)
            {
                _abandon(panel->builder, "the inspector's layer counts");
                return;
            }
            memset(by_layer, 0, layer_slots * sizeof(uint32_t));
            uint32_t batches = 0;
            uint32_t switches = 0;
            _run_textures_t run_textures = {NO_TEXTURE, NO_TEXTURE, NO_TEXTURE};
            uint32_t run_band = 0;
            bool in_run = false;
            // On the gpu backend the records `upload` dropped are in no run, as they are in no draw: its
            // verdicts, while the frame it weighed is the frame shown. The software backend draws every one.
            const uint8_t *verdicts = nullptr;
#if !defined(PYCO_NO_GRAPHICS)
            const _gpu_t *gpu = &panel->state->gpu;
            if (panel->state->backend == backend_t::gpu && gpu->uploaded_frame == frame->number && gpu->verdicts.length == frame->primitive_count)
            {
                verdicts = gpu->verdicts.data;
            }
#endif
            uint32_t culled = 0;
            for (uint32_t row = 0; row < listed_count; row++)
            {
                const _primitive_t &primitive = frame->primitives[listed[row]];
                uint32_t kind = _primitive_kind(primitive);
                kinds[kind < PYCO_COUNT_OF(kinds) ? kind : 0]++;
                by_layer[minimum(_primitive_layer(primitive), layer_slots - 1)]++;
#if !defined(PYCO_NO_GRAPHICS)
                if (verdicts && (verdicts[listed[row]] & GPU_VERDICT_DROPPED))
                {
                    culled++;
                    continue;
                }
#endif
                _run_textures_t textures = _primitive_textures(primitive);
                uint32_t band = _primitive_band(primitive);
                bool joins = in_run && band == run_band && _textures_join(run_textures, textures);
                if (!joins)
                {
                    switches += in_run && band == run_band ? 1 : 0; // a break the band did not force is a texture change
                    batches++;
                    in_run = true;
                    run_band = band;
                    run_textures = {NO_TEXTURE, NO_TEXTURE, NO_TEXTURE};
                }
                _textures_merge(&run_textures, textures);
            }

            // the summary is bounded and scrolls on its own, so the list of primitives below
            // always has room on a short window
            begin_box(panel->handle, {.id = "render summary", .width = grow(), .height = fit(0.0f, 190.0f), .overflow = overflow_t::scroll_y, .scrollbars = true});
            _heading(panel, "the buffer");
            _field(panel, "primitives", _format(panel, "%u", listed_count));
            _field(panel, "step", inspector->primitive_limit ? _format(panel, "%u of %u drawn", inspector->primitive_limit, app_count) : "all drawn");
            _field(panel, "clips", _format(panel, "%u", frame->clip_count));
            _field(panel, "transforms", _format(panel, "%u", frame->transform_count));
            _field(panel, "images", _format(panel, "%u texture slot(s)", frame->image_count));
            _field(panel, "instance bytes", _format(panel, "%u", (uint32_t)(listed_count * sizeof(_primitive_t))));
            _field(panel, "draws", verdicts ? _format(panel, "%u, %u texture switch(es), %u record(s) culled", batches, switches, culled) : _format(panel, "%u, %u texture switch(es)", batches, switches));
            _field(panel, "by kind", _format(panel, "%u rect, %u glyph, %u image, %u quad, %u mask, %u color glyph", kinds[0], kinds[1], kinds[2], kinds[3], kinds[4], kinds[5]));

            _heading(panel, "by layer");
            for (uint32_t layer_index = 0; layer_index < frame->root_layer_count; layer_index++)
            {
                const _root_layer_t *layer = &frame->root_layers[layer_index];
                if (layer->inspector && !inspector->show_own)
                {
                    continue; // the filter above: none of its primitives is listed
                }
                const char *name = frame->elements[layer->element].name;
                _field(panel, _format(panel, "layer %u", layer->layer_number), _format(panel, "%s  %u primitive(s)  \"%s\"", _layer_text(panel, layer_index), by_layer[layer->layer_number], name ? name : "?"));
            }
            if (by_layer[layer_slots - 1])
            {
                _field(panel, _format(panel, "layer %u", layer_slots - 1), _format(panel, "the overlay buffers  %u primitive(s)", by_layer[layer_slots - 1]));
            }

            _heading(panel, "primitives");
            end_box(panel->handle);
            _list_t list = {};
            _begin_list(panel, &list, "primitive rows", listed_count);
            for (uint32_t row = list.first; row < list.last; row++)
            {
                const _primitive_t &primitive = frame->primitives[listed[row]];
                bool limited = inspector->primitive_limit && ranks[row] != UINT32_MAX && ranks[row] >= inspector->primitive_limit;
                if (_row(panel, row + 1, row, false, 0).hovered)
                {
                    panel->hover_primitive = listed[row] + 1; // outlined on screen where it is drawn: its place in the buffer
                }
                _cell(panel, _format(panel, "%u", row), panel->theme.text_muted, fixed(44.0f));
                _cell(panel, _primitive_kind_text(_primitive_kind(primitive)), limited ? panel->theme.text_disabled : panel->theme.text, fixed(48.0f));
                _cell(panel, _rectangle_text(panel, {primitive.rectangle[0], primitive.rectangle[1], primitive.rectangle[2], primitive.rectangle[3]}, panel->frame->scale), limited ? panel->theme.text_disabled : panel->theme.text_muted, grow());
                _cell(panel, _format(panel, "L%u", _primitive_layer(primitive)), panel->theme.text_muted, fixed(22.0f));
                _end_row(panel);
            }
            _end_list(panel, &list);
        }

        static void _pane_input(_panel_t *panel)
        {
            const _interaction_t *interaction = &panel->state->interaction;
            float32_t scale = panel->frame->scale > 0.0f ? panel->frame->scale : 1.0f;
            _begin_scroll(panel, "input fields");
            _heading(panel, "who has what");
            _field(panel, "hot", _id_name(panel, interaction->hot));
            _field(panel, "active", _id_name(panel, interaction->active));
            _field(panel, "focused", _format(panel, "%s%s", _id_name(panel, interaction->focused), interaction->show_focus ? "  (by keyboard: the ring shows)" : ""));
            _field(panel, "dragging", interaction->dragging ? _format(panel, "%s from %s", _id_name(panel, interaction->drag_id), _id_name(panel, interaction->drag_source)) : "-");
            _field(panel, "text session", interaction->text_input_id ? _id_name(panel, interaction->text_input_id) : "closed");
            _field(panel, "wants", interaction->wants_mouse || interaction->wants_keyboard ? _format(panel, "%s%s", interaction->wants_mouse ? "mouse " : "", interaction->wants_keyboard ? "keyboard" : "") : "nothing: the app has the devices");

            _heading(panel, "the pointer");
            _field(panel, "window", _format(panel, "%.1f, %.1f%s", (double)(interaction->pointer.x / scale), (double)(interaction->pointer.y / scale), interaction->pointer_inside ? "" : "  (outside)"));
            const _resolved_t *resolved = &panel->state->resolved;
            uint32_t slot = interaction->hot ? _id_set_find(&resolved->by_id, interaction->hot) : 0;
            const item_t *hot = slot ? &resolved->items[slot - 1] : nullptr;
            _field(panel, "in the hot item", hot ? _format(panel, "%.1f, %.1f", (double)(hot->pointer.x / hot->scale), (double)(hot->pointer.y / hot->scale)) : "-"); // the item's own points
            _field(panel, "hover time", hot ? _format(panel, "%.2f s", (double)hot->hover_time) : "-");

            _heading(panel, "layers");
            for (uint32_t layer_index = 1; layer_index < panel->frame->root_layer_count; layer_index++)
            {
                const _root_layer_t *layer = &panel->frame->root_layers[layer_index];
                const _layer_state_t *record = _layer(panel->state, layer->layer);
                const char *name = panel->frame->elements[layer->element].name;
                _field(panel, _format(panel, "layer %u", layer->layer_number), _format(panel, "%s  \"%s\"%s", _layer_text(panel, layer_index), name ? name : "?", record && record->took_focus ? "  holds focus" : ""));
            }

            _heading(panel, "keys of the last frame");
            if (!panel->inspector->key_count)
            {
                _field(panel, "keys", "none");
            }
            for (uint32_t key_index = 0; key_index < panel->inspector->key_count; key_index++)
            {
                const _key_log_t *logged = &panel->inspector->keys[key_index];
                const char *fate = logged->fate == _key_fate_t::item ? _id_name(panel, logged->id) : (logged->fate == _key_fate_t::core ? "the core (focus, a layer, a menu)" : "unconsumed");
                char chord[64];
                application::chord_label(logged->key, logged->modifiers, chord, sizeof(chord)); // as the person's keyboard types it
                _field(panel, _format(panel, "%s%s", chord, logged->repeat ? " (repeat)" : ""), fate);
            }
            _end_scroll(panel);
        }

        // Which of the things that ask for a frame asked for this one, as words.
        static const char *_asked_text(_panel_t *panel, uint32_t terms)
        {
            return _format(panel, "%s%s%s%s%s%s%s", (terms & FRAME_ASKED_INPUT) ? "input  " : "", (terms & FRAME_ASKED_LANDED) ? "what landed at end  " : "",
                           (terms & FRAME_ASKED_SOLVED) ? "the solved tree  " : "", (terms & FRAME_ASKED_CLOCK) ? "a clock  " : "", (terms & FRAME_ASKED_REQUEST) ? "request_frame  " : "",
                           (terms & FRAME_ASKED_REFUSED) ? "an abandoned frame  " : "", (terms & FRAME_ASKED_INSPECTOR) ? "the inspector" : "");
        }

        static float64_t _timing_total(const _timing_t &record)
        {
            return record.input + record.declaration + record.inspector + record.measure + record.layout + record.emit + record.upload + record.draw;
        }

        static void _pane_timing(_panel_t *panel)
        {
            constexpr float32_t STRIP_HEIGHT = 48.0f;
            constexpr float32_t STRIP_INSET = 2.0f; // the bars stop short of the strip's own edges
            _inspector_t *inspector = panel->inspector;
            const _timing_t &last = inspector->timings[panel->frame->number % INSPECTOR_TIMING_FRAMES];
            float64_t total = _timing_total(last);

            // The strip: one bar per recorded frame, oldest at the left, drawn through
            // element_render. The ring is indexed by frame number, so a bar's position comes
            // from its age and not from its slot - or the newest frame would jump across the
            // strip every time the ring wrapped.
            uint64_t strip_id = id(panel->handle, "strip");
            element_t strip = begin_box(panel->handle, {.id = "strip", .width = grow(), .height = fixed(STRIP_HEIGHT), .style = {.fill = solid(panel->theme.background_recessed), .corner_radius = corners(3.0f)}});
            end_box(panel->handle);
            element_result_t bounds = element_result(panel->handle, strip_id);
            float32_t width = bounds.present ? bounds.rectangle.width / bounds.scale : 0.0f; // by the scale it was solved at
            if (width > 0.0f)
            {
                render_buffer_t buffer = element_render(panel->handle, strip);
                float64_t worst = 1.0;
                for (uint32_t bar = 0; bar < INSPECTOR_TIMING_FRAMES; bar++)
                {
                    worst = maximum(worst, _timing_total(inspector->timings[bar]));
                }
                float32_t bar_width = width / (float32_t)INSPECTOR_TIMING_FRAMES;
                float32_t room = STRIP_HEIGHT - 2.0f * STRIP_INSET;
                for (uint32_t bar = 0; bar < INSPECTOR_TIMING_FRAMES; bar++)
                {
                    const _timing_t &record = inspector->timings[bar];
                    float64_t sum = _timing_total(record);
                    if (sum <= 0.0 || record.number > panel->frame->number)
                    {
                        continue;
                    }
                    uint32_t age = panel->frame->number - record.number;
                    if (age >= INSPECTOR_TIMING_FRAMES)
                    {
                        continue; // a slot the ring has not reached again yet
                    }
                    float32_t height = clamp((float32_t)(sum / worst), 0.0f, 1.0f) * room;
                    color_t color = age ? panel->theme.text_muted : panel->theme.accent;
                    float32_t position = (float32_t)(INSPECTOR_TIMING_FRAMES - 1 - age) * bar_width;
                    add_rect(buffer, {position, STRIP_HEIGHT - STRIP_INSET - height, maximum(bar_width - 1.0f, 1.0f), height}, {.fill = solid(color)});
                }
            }

            _begin_scroll(panel, "timing fields");
            _heading(panel, _format(panel, "frame %u", last.number));
            _field(panel, "input", _format(panel, "%.0f us", last.input));
            _field(panel, "declaration", _format(panel, "%.0f us", last.declaration));
            _field(panel, "the inspector", _format(panel, "%.0f us", last.inspector));
            _field(panel, "measure", _format(panel, "%.0f us  (%u text leaf/leaves, %u on workers)", last.measure, last.texts, last.parallel_texts));
            _field(panel, "layout", _format(panel, "%.0f us", last.layout));
            _field(panel, "emission", _format(panel, "%.0f us", last.emit));
            _field(panel, "upload", _format(panel, "%.0f us", last.upload));
            _field(panel, "draw", _format(panel, "%.0f us", last.draw));
            _field(panel, "total", _format(panel, "%.0f us", total));
            // **Why this frame**: what the frame before it left of when the
            // next was needed - every term that asked, who asked the nearest and from where. A
            // tool that never rests is read here and not guessed at. Nothing, where the frame
            // came for a reason that is not the ui's: an event, the app's own request, a loop
            // that draws every frame.
            const _frame_request_t *came = &panel->state->came_for;
            _heading(panel, "why this frame");
            _field(panel, "asked for by", came->asked ? _asked_text(panel, came->terms) : "nothing of the ui's");
            _field(panel, "the nearest", came->asked ? (came->asker ? came->asker : "?") : "-");
            _field(panel, "asked from", came->asked && came->source.file ? _format(panel, "%s:%u", came->source.file, came->source.line) : "-");
            _heading(panel, "counts");
            _field(panel, "elements", _format(panel, "%u", last.elements));
            _field(panel, "primitives", _format(panel, "%u", last.primitives));
            _field(panel, "layers", _format(panel, "%u", panel->frame->root_layer_count));
            _field(panel, "atlas", _format(panel, "%u page(s)", pyco::text::atlas_page_count(panel->state->text)));
            _end_scroll(panel);
        }

        static void _pane_warnings(_panel_t *panel)
        {
            const _frame_t *frame = panel->frame;
            _list_t list = {};
            _begin_list(panel, &list, "warning rows", frame->diagnostic_count);
            if (!frame->diagnostic_count)
            {
                _begin_row(panel);
                _cell(panel, "no diagnostics in the last frame", panel->theme.success, grow());
                end_box(panel->handle);
            }
            for (uint32_t row = list.first; row < list.last; row++)
            {
                const diagnostic_t &diagnostic = frame->diagnostics[row];
                uint32_t element = diagnostic.element.index;
                if (_row(panel, row + 1, row, false, element).activated && element)
                {
                    _inspector_select(panel->state, frame, element);
                }
                _cell(panel, _diagnostic_text(diagnostic.kind), panel->theme.warning, fixed(140.0f));
                _cell(panel, diagnostic.message ? diagnostic.message : "", panel->theme.text, grow());
                _end_row(panel);
            }
            _end_list(panel, &list);
        }

        // ---- the highlight ----------------------------------------------------------------

        // The element on screen: its rectangle outlined, its padding shaded, and the gap
        // between it and its parent's content box shaded - the three distances a layout
        // question is usually about. Drawn into the highlight root's own buffer, which sits at
        // the window origin, so its points are window points; a target inside a transform root
        // is drawn under that chain of transforms, or the outline would land somewhere else
        // entirely.
        // A length of an element's box in the highlight's points, which are the window's: the box's
        // points at the element's own scale, or device pixels as they are.
        static float32_t _highlight_length(const length_t &length, float32_t own, float32_t scale)
        {
            if (!length.set)
            {
                return 0.0f;
            }
            return length.device_pixels ? length.value / scale : length.value * (own / scale); // a factor of 1 to the bit outside a zoom
        }

        static void _draw_highlight(_panel_t *panel, element_t root, uint32_t element)
        {
            const _frame_t *frame = panel->frame;
            if (!element || element >= frame->element_count)
            {
                return;
            }
            float32_t scale = frame->scale > 0.0f ? frame->scale : 1.0f;
            render_buffer_t buffer = element_render(panel->handle, root);

            constexpr uint32_t TRANSFORM_CHAIN = 8; // transform roots between the target and its tree's root
            uint32_t chain[TRANSFORM_CHAIN];
            uint32_t depth = 0;
            for (uint32_t node = frame->elements[element].parent; node && depth < PYCO_COUNT_OF(chain); node = frame->elements[node].parent)
            {
                if ((frame->elements[node].flags & ELEMENT_TRANSFORM_ROOT) && frame->elements[node].box && frame->boxes[frame->elements[node].box].transform)
                {
                    chain[depth++] = node;
                }
                if (frame->elements[node].root == node)
                {
                    break;
                }
            }
            for (uint32_t level = depth; level > 0; level--)
            {
                const _element_t *node = &frame->elements[chain[level - 1]];
                transform_t composed = *frame->boxes[node->box].transform;
                // its translation is the root's own points, at its scale
                composed.translation.x = composed.translation.x * (node->scale / scale) + node->rectangle.x / scale;
                composed.translation.y = composed.translation.y * (node->scale / scale) + node->rectangle.y / scale;
                transform_push(buffer, composed);
            }

            rectangle_t rectangle = frame->elements[element].rectangle;
            float32_t x = rectangle.x / scale;
            float32_t y = rectangle.y / scale;
            float32_t width = rectangle.width / scale;
            float32_t height = rectangle.height / scale;
            color_t shade = panel->theme.accent;
            shade.a = 0.18f;
            const box_t *box = frame->elements[element].box ? &frame->boxes[frame->elements[element].box] : nullptr;
            if (box)
            {
                // the padding: the ring between the element's rect and its content box - in the
                // element's own points, at its scale, which the highlight's are not inside a zoom
                float32_t own = frame->elements[element].scale;
                float32_t left = _highlight_length(box->padding.left, own, scale);
                float32_t top = _highlight_length(box->padding.top, own, scale);
                float32_t right = _highlight_length(box->padding.right, own, scale);
                float32_t bottom = _highlight_length(box->padding.bottom, own, scale);
                // padding can exceed the extent a clamp left the element with, so every strip
                // is held at zero rather than handed to the renderer inside out
                top = minimum(top, height);
                bottom = minimum(bottom, height - top);
                left = minimum(left, width);
                right = minimum(right, width - left);
                float32_t middle = height - top - bottom;
                style_t shading = {.fill = solid(shade)};
                add_rect(buffer, {x, y, width, top}, shading);
                add_rect(buffer, {x, y + height - bottom, width, bottom}, shading);
                add_rect(buffer, {x, y + top, left, middle}, shading);
                add_rect(buffer, {x + width - right, y + top, right, middle}, shading);
            }
            color_t outline = panel->theme.accent;
            add_rect(buffer, {x, y, width, height}, {.border = solid(outline), .border_width = pixels(1.0f)});

            // the room between the element and its parent's content box, as four strips at the
            // element's own extent - the cross a devtools draws, not the parent's whole area,
            // which for an absolute child of a full-page column would wash the page over
            uint32_t parent = frame->elements[element].parent;
            if (parent && frame->elements[element].root != element)
            {
                const _element_t *outer = &frame->elements[parent];
                const box_t *outer_box = outer->box ? &frame->boxes[outer->box] : nullptr;
                float32_t insets[4] = {};
                if (outer_box)
                {
                    const length_t sides[4] = {outer_box->padding.left, outer_box->padding.top, outer_box->padding.right, outer_box->padding.bottom};
                    for (uint32_t side = 0; side < 4; side++)
                    {
                        insets[side] = _highlight_length(sides[side], outer->scale, scale);
                    }
                }
                float32_t px = outer->rectangle.x / scale + insets[0];
                float32_t py = outer->rectangle.y / scale + insets[1];
                float32_t pright = (outer->rectangle.x + outer->rectangle.width) / scale - insets[2];
                float32_t pbottom = (outer->rectangle.y + outer->rectangle.height) / scale - insets[3];
                color_t gap = panel->theme.warning;
                gap.a = 0.16f;
                style_t shading = {.fill = solid(gap)};
                add_rect(buffer, {x, py, width, maximum(y - py, 0.0f)}, shading);
                add_rect(buffer, {x, y + height, width, maximum(pbottom - (y + height), 0.0f)}, shading);
                add_rect(buffer, {px, y, maximum(x - px, 0.0f), height}, shading);
                add_rect(buffer, {x + width, y, maximum(pright - (x + width), 0.0f), height}, shading);
            }
            for (uint32_t level = 0; level < depth; level++)
            {
                transform_pop(buffer);
            }
        }

        // A primitive where it is actually drawn: its rectangle is in the space of its own
        // transform, so the four corners go through that affine and the outline is their
        // bounds in window points. A bounding box rather than the rotated quad, because a
        // record under a rotation has no axis-aligned rectangle of its own to show.
        static void _draw_primitive(_panel_t *panel, element_t root, uint32_t primitive_index)
        {
            const _frame_t *frame = panel->frame;
            if (primitive_index >= frame->primitive_count)
            {
                return;
            }
            const _primitive_t &primitive = frame->primitives[primitive_index];
            uint32_t transform = primitive.header[2];
            shapes::transform_t affine = transform < frame->transform_count ? _affine_of(frame->transforms[transform]) : shapes::transform_identity();
            vector2_t corners[4] = {{primitive.rectangle[0], primitive.rectangle[1]},
                                    {primitive.rectangle[0] + primitive.rectangle[2], primitive.rectangle[1]},
                                    {primitive.rectangle[0] + primitive.rectangle[2], primitive.rectangle[1] + primitive.rectangle[3]},
                                    {primitive.rectangle[0], primitive.rectangle[1] + primitive.rectangle[3]}};
            float32_t left = 1.0e30f;
            float32_t top = 1.0e30f;
            float32_t right = -1.0e30f;
            float32_t bottom = -1.0e30f;
            for (uint32_t corner = 0; corner < PYCO_COUNT_OF(corners); corner++)
            {
                vector2_t point = shapes::transform_point(affine, corners[corner]);
                left = minimum(left, point.x);
                top = minimum(top, point.y);
                right = maximum(right, point.x);
                bottom = maximum(bottom, point.y);
            }
            float32_t scale = frame->scale > 0.0f ? frame->scale : 1.0f;
            render_buffer_t buffer = element_render(panel->handle, root);
            add_rect(buffer, {left / scale, top / scale, (right - left) / scale, (bottom - top) / scale},
                     {.border = solid(panel->theme.warning), .border_width = pixels(1.0f)});
        }

        // ---- the panel --------------------------------------------------------------------

        static const char *_pane_name(_pane_t pane)
        {
            switch (pane)
            {
            case _pane_t::element:
                return "element";
            case _pane_t::state:
                return "state";
            case _pane_t::render:
                return "render";
            case _pane_t::input:
                return "input";
            case _pane_t::timing:
                return "timing";
            case _pane_t::warnings:
                return "warnings";
            case _pane_t::tree:
            default:
                return "tree";
            }
        }

        void _inspector_declare(_builder_t *builder)
        {
            _context_t *state = builder->state;
            _inspector_t *inspector = &state->inspector;
            if (!inspector->shown)
            {
                return;
            }
            const _frame_t *frame = _last_ended(state);
            if (!frame || !frame->element_count)
            {
                return; // nothing solved yet: the first frame has nothing to show
            }

            _panel_t panel = {};
            panel.state = state;
            panel.builder = builder;
            panel.handle = builder->self;
            panel.frame = frame;
            panel.inspector = inspector;
            panel.theme = state->theme;
            panel.row_height = INSPECTOR_ROW_HEIGHT;

            // The selection is an anchor id plus child ordinals, so it survives the tree being
            // rebuilt - an element index would not, and only a named box has an id.
            inspector->selected_element = _inspector_selected(frame, inspector);

            vector2_t size = state->size;
            float32_t font_size = INSPECTOR_FONT_SIZE;

            // 1. the highlight: an overlay kind, never hit, at the window origin so its buffer
            //    is in window points
            element_t highlight = _begin_floating(panel.handle, {.id = "_inspector_highlight", .width = fixed(size.x), .height = fixed(size.y)}, 0, {size.x, size.y}, true,
                                                  {side_t::left, alignment_t::end, 0.0f}, "inspector highlight", {});
            end_box(panel.handle);
            builder->root_layers.data[builder->root_layers.length - 1].kind = layer_kind_t::overlay;
            builder->root_layers.data[builder->root_layers.length - 1].inspector = true;

            // 2. the picker, while pick mode is on: a modal kind, so the press it is waiting
            //    for reaches nothing beneath it
            if (inspector->picking)
            {
                _begin_floating(panel.handle, {.id = "_inspector_picker", .width = fixed(size.x), .height = fixed(size.y)}, 0, {size.x, size.y}, true, {side_t::left, alignment_t::end, 0.0f}, "inspector picker", {});
                end_box(panel.handle);
                builder->root_layers.data[builder->root_layers.length - 1].kind = layer_kind_t::modal;
                builder->root_layers.data[builder->root_layers.length - 1].inspector = true;
            }

            // 3. the panel, docked to the window's right edge
            _begin_floating(panel.handle,
                            {.id = "_inspector", .width = fixed(INSPECTOR_WIDTH), .height = fixed(size.y), .padding = edges(6.0f, 6.0f), .style = {.fill = solid(panel.theme.background_raised), .border = solid(panel.theme.border), .border_width = points(1.0f), .text = solid(panel.theme.text), .font_size = points(font_size)}},
                            0, {size.x, size.y}, true, {side_t::left, alignment_t::end, 0.0f}, "inspector", {});
            builder->root_layers.data[builder->root_layers.length - 1].kind = layer_kind_t::popup; // the panel is the hit-testable one: _inspector_contains asks for this kind
            builder->root_layers.data[builder->root_layers.length - 1].inspector = true;

            begin_box(panel.handle, {.width = grow(), .height = grow(), .gap = points(4.0f)});

            // the header
            begin_box(panel.handle, {.id = "header", .width = grow(), .direction = direction_t::row, .gap = points(4.0f), .align_y = alignment_t::center});
            _cell(&panel, _format(&panel, "inspector - frame %u", frame->number), panel.theme.text, grow());
            if (_button(&panel, "pick", inspector->picking))
            {
                inspector->picking = !inspector->picking;
            }
            if (_button(&panel, "own", inspector->show_own))
            {
                inspector->show_own = !inspector->show_own;
            }
            if (_button(&panel, "close", false))
            {
                inspector->shown = false;
                inspector->picking = false;
            }
            end_box(panel.handle);

            // the tabs
            begin_box(panel.handle, {.id = "tabs", .width = grow(), .direction = direction_t::row, .gap = points(3.0f), .wrap = true});
            for (uint32_t pane_index = 0; pane_index < (uint32_t)_pane_t::count; pane_index++)
            {
                if (_button(&panel, _pane_name((_pane_t)pane_index), inspector->pane == (_pane_t)pane_index))
                {
                    inspector->pane = (_pane_t)pane_index;
                }
            }
            end_box(panel.handle);
            box(panel.handle, {.width = grow(), .height = fixed(1.0f), .style = {.fill = solid(panel.theme.divider)}});

            switch (inspector->pane)
            {
            case _pane_t::element:
                _pane_element(&panel);
                break;
            case _pane_t::state:
                _pane_state(&panel);
                break;
            case _pane_t::render:
                _pane_render(&panel);
                break;
            case _pane_t::input:
                _pane_input(&panel);
                break;
            case _pane_t::timing:
                _pane_timing(&panel);
                break;
            case _pane_t::warnings:
                _pane_warnings(&panel);
                break;
            case _pane_t::tree:
            default:
                _pane_tree(&panel);
                break;
            }

            end_box(panel.handle); // the content column
            end_box(panel.handle); // the panel's root

            // what the highlight outlines: a hovered primitive row, else the element a hovered
            // row stands for, else what pick mode is about to take (the resolve worked it out
            // at this frame's begin), else the selection
            if (panel.hover_primitive)
            {
                _draw_primitive(&panel, highlight, panel.hover_primitive - 1);
            }
            else
            {
                uint32_t target = panel.hover ? panel.hover : (inspector->picking ? inspector->pick_element : inspector->selected_element);
                _draw_highlight(&panel, highlight, target);
            }
            _inspector_phase(state, &state->inspector.open.inspector);
        }
    } // namespace ui
} // namespace pyco
