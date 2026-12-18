// keys.cpp - the keyboard. The chords the canvas takes, the clipboard, duplicate
// and a frame made round the selection.
//
// **Every chord of the canvas is declared only while the canvas itself has the keyboard** -
// `focused`, never `focus_within`: chords route outward from a focused control in a node, so a check
// box's arrows it does not use would nudge the selection and a field's Command A would select every
// node. Escape is declared only while there is something to put back - a gesture in flight, or a
// selection - so an Escape with nothing to do here is a dialog's, or nobody's.
//
// **The clipboard's format is the app's** (`clipboard_format`): what is copied is the `.pdoc` text of
// the nodes copied (`diagram::extract`) and, beside it in the same document, the app's bytes for what
// they mean. With no format named, copy, cut and paste are not declared. A paste hands the app its
// bytes and the map from each old id to its new one.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        static constexpr uint32_t DIAGRAM_CHORD_CAPACITY = 20;

        uint32_t _diagram_chords(builder_t builder, const _diagram_pass_t &pass, bool canvas_focused, const chord_t **chords)
        {
            *chords = nullptr;
            if (!canvas_focused || !pass.interactive || !pass.laid)
            {
                return 0;
            }
            chord_t *list = allocate_array<chord_t>(frame_allocator(builder), DIAGRAM_CHORD_CAPACITY);
            uint32_t count = 0;
            const _diagram_state_t &state = *pass.state;
            bool selects = (pass.options.interactions & DIAGRAM_SELECT) != 0;
            if (pass.moves)
            {
                static const application::key_t ARROWS[4] = {application::key_t::left, application::key_t::right, application::key_t::up, application::key_t::down};
                for (uint32_t index = 0; index < 4; index++)
                {
                    list[count++] = {ARROWS[index], 0};
                    list[count++] = {ARROWS[index], application::MODIFIER_SHIFT};
                }
            }
            if (pass.edits)
            {
                list[count++] = {application::key_t::delete_key, 0};
                list[count++] = {application::key_t::backspace, 0};
                list[count++] = {application::key_t::d, DIAGRAM_COMMAND};
                list[count++] = {application::key_t::f2, 0};
            }
            if (selects)
            {
                list[count++] = {application::key_t::a, DIAGRAM_COMMAND};
            }
            if (pass.options.clipboard_format)
            {
                list[count++] = {application::key_t::c, DIAGRAM_COMMAND};
                if (pass.edits)
                {
                    list[count++] = {application::key_t::x, DIAGRAM_COMMAND};
                    list[count++] = {application::key_t::v, DIAGRAM_COMMAND};
                }
            }
            list[count++] = {application::key_t::f, 0};
            uint32_t selected = 0;
            diagram::selection(*pass.graph, &selected);
            bool in_flight = (state.gesture == _diagram_gesture_t::move || state.gesture == _diagram_gesture_t::marquee || state.gesture == _diagram_gesture_t::resize) && !state.over;
            if (in_flight || (selects && selected && pass.options.tool != diagram_tool_t::wire) || state.pen) // under the pen Escape is the drawing's, else the app's
            {
                list[count++] = {application::key_t::escape, 0};
            }
            if (state.pen)
            {
                // the pen's: the last point taken back - Backspace is declared where the view edits, which
                // the pen does - and the elbow flipped
                list[count++] = {application::key_t::slash, 0};
            }
            PYCO_ASSERT(count <= DIAGRAM_CHORD_CAPACITY);
            *chords = list;
            return count;
        }

        // ---- the edits a chord makes ---------------------------------------------------------------------

        // The selection's nodes and joints, each once, in id order.
        static uint32_t _diagram_selected_places(const _diagram_pass_t &pass, list_t<uint64_t> *out)
        {
            uint32_t count = 0;
            const uint64_t *selected = diagram::selection(*pass.graph, &count);
            for (uint32_t index = 0; index < count; index++)
            {
                diagram::element_t kind = diagram::element(*pass.graph, selected[index]);
                if (kind == diagram::element_t::node || kind == diagram::element_t::joint)
                {
                    list_push(out, selected[index]);
                }
            }
            return out->length;
        }

        void _diagram_nudge(builder_t builder, _diagram_pass_t *pass, float64_t dx, float64_t dy, diagram_event_t *event)
        {
            list_t<uint64_t> moving = {}; // its own: what a held move moves is that move's
            list_init(&moving, allocator_temporary());
            _diagram_selected_places(*pass, &moving);
            if (!moving.length)
            {
                return;
            }
            // the roots asked before anything moves: a move changes no frame, so they are the same after it,
            // and refused - said - the arrow does nothing rather than move what its membership and separation would skip
            list_t<uint64_t> roots = {};
            list_init(&roots, allocator_temporary());
            if (!_diagram_moved_roots(pass->state, *pass->graph, moving.data, moving.length, &roots))
            {
                return;
            }
            list_t<diagram::edit_t> events = {};
            list_init(&events, allocator_temporary());
            diagram::move(pass->graph, moving.data, moving.length, dx, dy, pass->options.flow, &events);
            // **an arrow is a move let go**: where it leaves each node decides its frame
            _diagram_membership(pass, roots.data, roots.length, &events);
            _diagram_tidy(pass, events.data, events.length, &events); // and the run tidied, in its step
            _diagram_tell(builder, events.data, events.length, event);
            if (pass->options.overlaps.nodes)
            {
                _diagram_separation_ask(pass, roots.data, roots.length); // the nodes it moved held where the arrow put them
            }
        }

        static void _diagram_delete(builder_t builder, _diagram_pass_t *pass, diagram_event_t *event)
        {
            uint32_t count = 0;
            const uint64_t *selected = diagram::selection(*pass->graph, &count);
            if (!count)
            {
                return;
            }
            uint64_t *ids = allocate_array<uint64_t>(allocator_temporary(), count);
            memcpy(ids, selected, sizeof(uint64_t) * count); // the selection drops what the removal takes
            // **a run's bends and loose ends left holding nothing go with it**: the joints its straight
            // wires end at, asked once the removal is made
            list_t<uint64_t> ends = {};
            list_init(&ends, allocator_temporary());
            for (uint32_t at = 0; at < count; at++)
            {
                diagram::wire_description_t wire = {};
                if (!diagram::describe(*pass->graph, diagram::wire_t{ids[at]}, &wire) || wire.shape != diagram::shape_t::straight)
                {
                    continue;
                }
                const uint64_t sides[2] = {wire.from.id, wire.to.id};
                for (uint64_t end : sides)
                {
                    if (diagram::element(*pass->graph, end) == diagram::element_t::joint)
                    {
                        list_push(&ends, end);
                    }
                }
            }
            list_t<diagram::edit_t> events = {};
            list_init(&events, allocator_temporary());
            diagram::remove(pass->graph, ids, count, pass->options.flow, &events);
            list_t<uint64_t> bare = {};
            list_init(&bare, allocator_temporary());
            for (uint32_t at = 0; at < ends.length; at++)
            {
                if (diagram::element(*pass->graph, ends.data[at]) == diagram::element_t::joint && diagram::wire_count(*pass->graph, diagram::endpoint_t{ends.data[at]}) == 0)
                {
                    list_push(&bare, ends.data[at]);
                }
            }
            diagram::remove(pass->graph, bare.data, bare.length, pass->options.flow, &events); // each once, in id order
            event->selection_changed = true;
            _diagram_tell(builder, events.data, events.length, event);
        }

        // The extract of the selection and the app's bytes for what its nodes mean, as one document.
        static char *_diagram_copied_text(_diagram_pass_t *pass, size_t *length)
        {
            list_t<uint64_t> ids = {};
            list_init(&ids, allocator_temporary());
            if (!_diagram_selected_places(*pass, &ids))
            {
                return nullptr;
            }
            allocator_t *scratch = allocator_temporary();
            diagram::graph_t copied = {pass->state->allocator, nullptr};
            diagram::extract(*pass->graph, ids.data, ids.length, &copied);
            document::document_t file = {};
            document::init(scratch, &file);
            document::record_t *diagram_record = document::add(&file, string("diagram"), string("copied"));
            if (!diagram_record)
            {
                document::destroy(&file); // said by add: nothing copied
                diagram::graph_free(&copied);
                return nullptr;
            }
            diagram::graph_write(diagram_record, copied);
            if (pass->options.meaning)
            {
                list_t<uint64_t> nodes = {};
                list_init(&nodes, scratch);
                uint32_t count = 0;
                const diagram::node_description_t *records = diagram::node_list(copied, &count);
                for (uint32_t index = 0; index < count; index++)
                {
                    list_push(&nodes, records[index].id);
                }
                void *data = nullptr;
                size_t size = 0;
                if (nodes.length && pass->options.meaning(pass->options.user_data, nodes.data, nodes.length, scratch, &data, &size) && size)
                {
                    document::record_t *meaning = document::add(&file, string("meaning"), string("copied"));
                    if (!meaning)
                    {
                        document::destroy(&file); // said by add: nothing copied
                        diagram::graph_free(&copied);
                        return nullptr;
                    }
                    document::write_bytes(meaning, string("bytes"), data, size);
                }
            }
            char *text = document::write(scratch, file);
            document::destroy(&file);
            diagram::graph_free(&copied);
            *length = text ? strlen(text) : 0;
            return text;
        }

        static bool _diagram_copy(_diagram_pass_t *pass)
        {
            size_t length = 0;
            char *text = _diagram_copied_text(pass, &length);
            if (!text || !length)
            {
                return false;
            }
            application::clipboard_flavor_t flavour = {pass->options.clipboard_format, text, length};
            return application::set_clipboard_data(&flavour, 1);
        }

        static int _diagram_id_order(const void *first, const void *second)
        {
            uint64_t a = *(const uint64_t *)first;
            uint64_t b = *(const uint64_t *)second;
            return a < b ? -1 : (a > b ? 1 : 0);
        }

        // What a paste and a duplicate share: `from` merged in, moved by (dx, dy), its new nodes the
        // selection, and the app handed its bytes and the map.
        static void _diagram_merge(builder_t builder, _diagram_pass_t *pass, const diagram::graph_t &from, float64_t dx, float64_t dy, const void *meaning, size_t meaning_size,
                                   diagram_event_t *event)
        {
            allocator_t *memory = frame_allocator(builder);
            map_t<uint64_t, uint64_t> map = {};
            map_init(&map, allocator_temporary());
            list_t<diagram::edit_t> events = {};
            list_init(&events, allocator_temporary());
            diagram::merge(pass->graph, from, dx, dy, &map, &events);
            uint64_t *pairs = allocate_array<uint64_t>(memory, (size_t)map.length * 2 + 2);
            uint64_t *fresh = allocate_array<uint64_t>(allocator_temporary(), (size_t)map.length + 1);
            uint32_t pair_count = 0;
            uint32_t fresh_count = 0;
            for (uint32_t slot = 0; map_next(&map, &slot); slot++)
            {
                pairs[pair_count * 2] = map.keys[slot];
                pairs[pair_count * 2 + 1] = map.values[slot];
                pair_count++;
                diagram::element_t kind = diagram::element(*pass->graph, map.values[slot]);
                if (kind == diagram::element_t::node || kind == diagram::element_t::joint)
                {
                    fresh[fresh_count++] = map.values[slot];
                }
            }
            qsort(fresh, fresh_count, sizeof(uint64_t), _diagram_id_order);
            _diagram_select(pass, fresh, fresh_count, fresh_count ? fresh[0] : 0, event);
            event->pasted = true;
            event->map = pairs;
            event->map_count = pair_count;
            if (pass->options.overlaps.nodes)
            {
                _diagram_separation_ask(pass, fresh, fresh_count); // the new nodes held where the person put them
            }
            if (meaning && meaning_size)
            {
                void *kept = allocate_array<uint8_t>(memory, meaning_size);
                memcpy(kept, meaning, meaning_size);
                event->meaning = kept;
                event->meaning_size = meaning_size;
            }
            _diagram_tell(builder, events.data, events.length, event);
        }

        static void _diagram_paste(builder_t builder, _diagram_pass_t *pass, const _diagram_pointer_t &at, diagram_event_t *event)
        {
            allocator_t *scratch = allocator_temporary();
            void *data = nullptr;
            size_t size = 0;
            if (!application::clipboard_data(scratch, pass->options.clipboard_format, &data, &size) || !size)
            {
                return;
            }
            document::document_t file = {};
            document::failure_t failure = {};
            if (!document::parse(scratch, (const char *)data, size, &file, nullptr, &failure))
            {
                return; // not this app's document after all: nothing pasted, nothing said
            }
            const document::record_t *record = document::find(&file, string("diagram"), string("copied"));
            diagram::graph_t pasted = {pass->state->allocator, nullptr};
            if (record && diagram::graph_read(*record, &pasted))
            {
                uint8_t *meaning = nullptr;
                size_t meaning_size = 0;
                const document::record_t *beside = document::find(&file, string("meaning"), string("copied"));
                if (beside)
                {
                    document::read_bytes(*beside, string("bytes"), scratch, &meaning, &meaning_size);
                }
                // where it lands: its corner under the pointer when the pointer is over the canvas,
                // else where it was copied from, a step or two on
                _diagram_box_t box = {INFINITY, INFINITY, -INFINITY, -INFINITY};
                uint32_t count = 0;
                const diagram::node_description_t *nodes = diagram::node_list(pasted, &count);
                for (uint32_t index = 0; index < count; index++)
                {
                    box.left = minimum(box.left, nodes[index].x);
                    box.top = minimum(box.top, nodes[index].y);
                }
                float64_t step = (float64_t)pass->options.grid * DIAGRAM_DUPLICATE_OFFSET;
                float64_t dx = step;
                float64_t dy = step;
                if (at.over && count)
                {
                    dx = _diagram_snap(*pass, at.x) - box.left;
                    dy = _diagram_snap(*pass, at.y) - box.top;
                }
                _diagram_merge(builder, pass, pasted, dx, dy, meaning, meaning_size, event);
            }
            diagram::graph_free(&pasted);
            document::destroy(&file);
        }

        static void _diagram_duplicate(builder_t builder, _diagram_pass_t *pass, diagram_event_t *event)
        {
            list_t<uint64_t> ids = {};
            list_init(&ids, allocator_temporary());
            if (!_diagram_selected_places(*pass, &ids))
            {
                return;
            }
            allocator_t *scratch = allocator_temporary();
            diagram::graph_t copied = {pass->state->allocator, nullptr};
            diagram::extract(*pass->graph, ids.data, ids.length, &copied);
            void *meaning = nullptr;
            size_t meaning_size = 0;
            if (pass->options.meaning)
            {
                list_t<uint64_t> nodes = {};
                list_init(&nodes, scratch);
                uint32_t count = 0;
                const diagram::node_description_t *records = diagram::node_list(copied, &count);
                for (uint32_t index = 0; index < count; index++)
                {
                    list_push(&nodes, records[index].id);
                }
                if (!nodes.length || !pass->options.meaning(pass->options.user_data, nodes.data, nodes.length, scratch, &meaning, &meaning_size))
                {
                    meaning = nullptr;
                    meaning_size = 0;
                }
            }
            float64_t step = (float64_t)pass->options.grid * DIAGRAM_DUPLICATE_OFFSET;
            _diagram_merge(builder, pass, copied, step, step, meaning, meaning_size, event);
            diagram::graph_free(&copied);
        }

        void _diagram_frame_round_selection(builder_t builder, _diagram_pass_t *pass, diagram_event_t *event)
        {
            uint32_t count = 0;
            const uint64_t *selected = diagram::selection(*pass->graph, &count);
            list_t<uint64_t> nodes = {};
            list_init(&nodes, allocator_temporary());
            _diagram_box_t box = {INFINITY, INFINITY, -INFINITY, -INFINITY};
            for (uint32_t index = 0; index < count; index++)
            {
                diagram::node_description_t record = {};
                if (diagram::describe(*pass->graph, diagram::node_t{selected[index]}, &record))
                {
                    list_push(&nodes, record.id);
                    box.left = minimum(box.left, record.x);
                    box.top = minimum(box.top, record.y);
                    box.right = maximum(box.right, record.x + (float64_t)record.width);
                    box.bottom = maximum(box.bottom, record.y + (float64_t)record.height);
                }
            }
            if (!nodes.length)
            {
                return;
            }
            // what it holds: the selected nodes no selected frame already carries - asked before the frame is made:
            // refused, and said, no frame is made rather than one missing a member
            list_t<uint64_t> roots = {};
            list_init(&roots, allocator_temporary());
            if (!_diagram_moved_roots(pass->state, *pass->graph, nodes.data, nodes.length, &roots))
            {
                return;
            }
            // a frame standing off what it holds by the padding, with its header's own height above that -
            // the header the separation keeps clear, so separating a frame just made moves nothing
            float64_t padding = DIAGRAM_FRAME_PADDING;
            float64_t header = (float64_t)_diagram_separation_options(builder, *pass).header;
            diagram::node_description_t frame = {};
            frame.x = box.left - padding;
            frame.y = box.top - padding - header;
            frame.width = (float32_t)(box.right - box.left + padding * 2.0);
            frame.height = (float32_t)(box.bottom - box.top + padding * 2.0 + header);
            frame.is_frame = true;
            frame.frame = {_diagram_innermost(*pass->graph, 0, frame.x, frame.y, frame.width, frame.height)};
            list_t<diagram::edit_t> events = {};
            list_init(&events, allocator_temporary());
            diagram::node_t made = diagram::add_node(pass->graph, frame, &events);
            if (!made.id)
            {
                return;
            }
            diagram::set_frame(pass->graph, roots.data, roots.length, made, &events);
            _diagram_tell(builder, events.data, events.length, event);
            _diagram_select(pass, &made.id, 1, made.id, event);
        }

        // **The selection aligned or distributed**: the value's edit on its nodes and joints, what it moved
        // eased from where it was drawn, as the separation's moves ease; the bends it leaves in line tidied, as an arrow's are;
        // where it leaves each node deciding its frame; and the separation it causes - one group under `committed`.
        static void _diagram_arrange(builder_t builder, _diagram_pass_t *pass, diagram_event_t *event)
        {
            list_t<uint64_t> ids = {};
            list_init(&ids, allocator_temporary());
            _diagram_selected_places(*pass, &ids);
            // the roots asked before anything moves: aligning changes no frame, so they are the same after
            // it, and refused - said - nothing is aligned rather than a separation and a membership short of a node
            list_t<uint64_t> roots = {};
            list_init(&roots, allocator_temporary());
            if (!_diagram_moved_roots(pass->state, *pass->graph, ids.data, ids.length, &roots))
            {
                return;
            }
            list_t<diagram::edit_t> events = {};
            list_init(&events, allocator_temporary());
            if (pass->view->_align)
            {
                diagram::align(pass->graph, ids.data, ids.length, pass->view->_alignment, pass->options.flow, &events);
            }
            if (pass->view->_distribute)
            {
                diagram::distribute(pass->graph, ids.data, ids.length, pass->view->_distribute_axis, pass->options.flow, &events);
            }
            if (!events.length)
            {
                return;
            }
            _diagram_ease_events(builder, pass, events.data, events.length, nullptr, 0);
            _diagram_tidy(pass, events.data, events.length, &events);
            _diagram_membership(pass, roots.data, roots.length, &events);
            _diagram_separation_join(builder, pass, roots.data, roots.length, &events);
            _diagram_tell(builder, events.data, events.length, event);
        }

        // ---- the chords, answered ---------------------------------------------------------------------

        void _diagram_keys(builder_t builder, _diagram_pass_t *pass, const item_t &canvas, const _diagram_pointer_t &at, diagram_event_t *event)
        {
            _diagram_state_t *state = pass->state;
            // **A single edit that changes a record a held gesture holds waits for rest**, as the arrows,
            // Delete and cut do: a frame round the selection sets the frame of nodes a held move holds,
            // whose group stands on the value as its press found them. The request stays on the view
            // and the first frame at rest takes it.
            if (pass->view->_frame_selection && state->gesture == _diagram_gesture_t::none)
            {
                if (pass->edits)
                {
                    _diagram_frame_round_selection(builder, pass, event);
                }
                pass->view->_frame_selection = false;
            }
            if ((pass->view->_align || pass->view->_distribute) && state->gesture == _diagram_gesture_t::none)
            {
                if (pass->edits)
                {
                    _diagram_arrange(builder, pass, event);
                }
                pass->view->_align = false;
                pass->view->_distribute = false;
            }
            bool selects = (pass->options.interactions & DIAGRAM_SELECT) != 0;
            for (uint32_t index = 0; index < canvas.key_count; index++)
            {
                const key_event_t &pressed = canvas.keys[index];
                if (_diagram_pen_key(builder, pass, pressed, event))
                {
                    continue; // a drawing under way takes Escape, Backspace and `/`
                }
                uint32_t held = pressed.modifiers;
                bool command = (held & DIAGRAM_COMMAND) != 0;
                switch (pressed.key)
                {
                case application::key_t::left:
                case application::key_t::right:
                case application::key_t::up:
                case application::key_t::down:
                    if (pass->moves && state->gesture == _diagram_gesture_t::none)
                    {
                        float64_t step = pass->options.snap ? (float64_t)pass->options.grid : 1.0;
                        step *= (held & application::MODIFIER_SHIFT) ? (float64_t)DIAGRAM_NUDGE_FACTOR : 1.0;
                        float64_t dx = pressed.key == application::key_t::left ? -step : (pressed.key == application::key_t::right ? step : 0.0);
                        float64_t dy = pressed.key == application::key_t::up ? -step : (pressed.key == application::key_t::down ? step : 0.0);
                        _diagram_nudge(builder, pass, dx, dy, event);
                    }
                    break;
                case application::key_t::delete_key:
                case application::key_t::backspace:
                    if (pass->edits && state->gesture == _diagram_gesture_t::none)
                    {
                        _diagram_delete(builder, pass, event);
                    }
                    break;
                case application::key_t::a:
                    if (command && selects)
                    {
                        uint32_t count = 0;
                        const diagram::node_description_t *nodes = diagram::node_list(*pass->graph, &count);
                        uint64_t *ids = allocate_array<uint64_t>(allocator_temporary(), (size_t)count + 1);
                        for (uint32_t node = 0; node < count; node++)
                        {
                            ids[node] = nodes[node].id;
                        }
                        _diagram_select(pass, ids, count, diagram::active(*pass->graph), event);
                    }
                    break;
                case application::key_t::escape:
                    if (state->gesture == _diagram_gesture_t::marquee && !state->over)
                    {
                        // the selection the gesture found, put back; the button is still down and the rest of the gesture does nothing
                        _diagram_select(pass, state->before.data, state->before.length, state->before_active, event);
                        state->over = true;
                    }
                    else if ((state->gesture == _diagram_gesture_t::move || state->gesture == _diagram_gesture_t::resize) && !state->over)
                    {
                        _diagram_cancel(builder, pass, event);
                        state->over = true;
                    }
                    else if (selects)
                    {
                        _diagram_select(pass, nullptr, 0, 0, event);
                    }
                    break;
                case application::key_t::c:
                    if (command && pass->options.clipboard_format)
                    {
                        _diagram_copy(pass);
                    }
                    break;
                case application::key_t::x:
                    if (command && pass->options.clipboard_format && pass->edits && state->gesture == _diagram_gesture_t::none && _diagram_copy(pass)) // a delete: at rest
                    {
                        _diagram_delete(builder, pass, event);
                    }
                    break;
                case application::key_t::v:
                    if (command && pass->options.clipboard_format && pass->edits)
                    {
                        _diagram_paste(builder, pass, at, event);
                    }
                    break;
                case application::key_t::d:
                    if (command && pass->edits)
                    {
                        _diagram_duplicate(builder, pass, event);
                    }
                    break;
                case application::key_t::f:
                {
                    uint32_t selected = 0;
                    diagram::selection(*pass->graph, &selected);
                    _diagram_fit_to(pass, _diagram_fit_box(*pass, selected > 0));
                    if (pass->state->leg)
                    {
                        request_frame(builder, 0.0f, pass->source);
                    }
                    break;
                }
                case application::key_t::f2:
                    if (pass->edits)
                    {
                        uint64_t active = diagram::active(*pass->graph);
                        uint32_t count = 0;
                        const uint64_t *selected = diagram::selection(*pass->graph, &count);
                        uint64_t target = diagram::element(*pass->graph, active) == diagram::element_t::node ? active : (count == 1 ? selected[0] : 0);
                        if (target && diagram::element(*pass->graph, target) == diagram::element_t::node)
                        {
                            state->renaming = target;
                            state->rename_begins = true;
                        }
                    }
                    break;
                default:
                    break;
                }
            }
        }
    } // namespace ui
} // namespace pyco
