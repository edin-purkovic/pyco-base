// pyco_base/src/ui/components/nodes.cpp - a node tree's outline and a node's properties.
//
// Two components over a `nodes::tree_t`, on the public core like every family here: the outline hands the tree view
// the tree's nodes as rows, and the properties hand the property grid a node's columns as rows, each by its kind. The
// app owns both states; the library keeps nothing. Each writes the tree only on the person's own act - a drop, a
// rename, an edit - and through the tree's doors, so the lock, the versions and the owner's check hold as for any
// other write.

#include "internal.h"
#include <stdio.h>
#include <string.h>

namespace pyco
{
    namespace ui
    {
        // ---- the outline --------------------------------------------------------------------

        static nodes::node_t _node_of(uint64_t id) { return {handle_t{id}}; }

        static allocator_t *_outline_allocator(nodes_outline_t *outline)
        {
            if (!outline->tree.allocator)
            {
                outline->tree.allocator = allocator_default();
            }
            return outline->tree.allocator;
        }

        // `#` and the slot index, the label of a node with no name
        static void _append_slot_label(list_t<char> *labels, uint32_t index)
        {
            char digits[12];
            uint32_t count = 0;
            do
            {
                digits[count++] = (char)('0' + index % 10);
                index /= 10;
            } while (index != 0);
            list_push(labels, '#');
            while (count > 0)
            {
                list_push(labels, digits[--count]);
            }
            list_push(labels, '\0');
        }

        static void _append_text(list_t<char> *labels, const char *text)
        {
            size_t length = strlen(text);
            list_reserve(labels, labels->length + (uint32_t)length + 1);
            memcpy(labels->data + labels->length, text, length + 1);
            labels->length += (uint32_t)length + 1;
        }

        // A type's label and the nearest ancestor of a kept row: the rows of `type` and the rows above them, in the
        // order they came - one pass backwards. `best` is, over every kept row after this one, the shallowest depth
        // between this row and it: a row is above a kept row exactly when that depth is deeper than its own.
        static void _keep_type(nodes::tree_t *tree, nodes_outline_t *outline, nodes::type_t type)
        {
            tree_node_t *rows = outline->_rows.data;
            uint32_t *offsets = outline->_label_offsets.data;
            uint32_t count = outline->_rows.length;
            int64_t best = -1;
            uint32_t kept = count;
            // backwards: mark each row kept or not in its id's place (0 = dropped), then close the gaps forwards
            for (uint32_t index = count; index > 0;)
            {
                index--;
                int64_t depth = (int64_t)rows[index].depth;
                bool matched = nodes::type_of(tree, _node_of(rows[index].id)).index == type.index;
                bool keep = matched || best > depth;
                int64_t next_best = keep ? depth : -1;
                int64_t through = best < depth ? best : depth; // the shallowest of this row and what was beyond it
                best = next_best > through ? next_best : through;
                if (!keep)
                {
                    rows[index].id = 0;
                    kept--;
                }
            }
            uint32_t write = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                if (rows[index].id != 0)
                {
                    rows[write] = rows[index];
                    offsets[write * 2] = offsets[index * 2];
                    offsets[write * 2 + 1] = offsets[index * 2 + 1];
                    write++;
                }
            }
            PYCO_ASSERT(write == kept);
            outline->_rows.length = kept;
            outline->_label_offsets.length = kept * 2;
            // an expander only where a kept row follows deeper
            for (uint32_t index = 0; index < kept; index++)
            {
                rows[index].has_children = index + 1 < kept && rows[index + 1].depth > rows[index].depth;
            }
        }

        uint32_t _nodes_outline_build(nodes::tree_t *tree, nodes_outline_t *outline, const nodes_outline_options_t &options)
        {
            allocator_t *allocator = _outline_allocator(outline);
            if (!outline->_rows.allocator)
            {
                list_init(&outline->_rows, allocator);
                list_init(&outline->_labels, allocator);
                list_init(&outline->_label_offsets, allocator);
            }
            list_clear(&outline->_rows);
            list_clear(&outline->_labels);
            list_clear(&outline->_label_offsets);
            bool whole = !nodes::valid(tree, options.root);
            nodes::node_t start = whole ? nodes::first_root(tree) : options.root;
            uint32_t base_depth = whole ? 0 : nodes::depth(tree, options.root);
            uint32_t type_count = nodes::type_count(tree);
            // a type's name copied once a build: its offset into the labels, 0xffffffff until met
            uint32_t *type_labels = (uint32_t *)allocate(allocator, (size_t)(type_count + 1) * sizeof(uint32_t), alignof(uint32_t));
            memset(type_labels, 0xff, (size_t)(type_count + 1) * sizeof(uint32_t));
            for (nodes::node_t node = start; nodes::valid(tree, node); node = nodes::next_in_subtree(tree, whole ? nodes::node_t{} : options.root, node))
            {
                tree_node_t row = {};
                row.id = node.handle.value;
                row.depth = nodes::depth(tree, node) - base_depth;
                row.has_children = nodes::child_count(tree, node) > 0;
                row.dimmed = !nodes::enabled_in_hierarchy(tree, node);
                uint32_t label = outline->_labels.length;
                const char *name = nodes::name(tree, node);
                if (name)
                {
                    _append_text(&outline->_labels, name);
                }
                else
                {
                    _append_slot_label(&outline->_labels, handle_index(node.handle));
                }
                uint32_t type = nodes::type_of(tree, node).index;
                if (type_labels[type] == 0xffffffffu)
                {
                    type_labels[type] = outline->_labels.length;
                    _append_text(&outline->_labels, nodes::type_name(tree, {type}));
                }
                list_push(&outline->_rows, row);
                list_push(&outline->_label_offsets, label);
                list_push(&outline->_label_offsets, type_labels[type]);
            }
            free(allocator, type_labels, (size_t)(type_count + 1) * sizeof(uint32_t));
            if (options.type.index != 0)
            {
                _keep_type(tree, outline, options.type);
            }
            // the labels' buffer is whole now: the pointers into it are taken last
            for (uint32_t index = 0; index < outline->_rows.length; index++)
            {
                outline->_rows.data[index].label = outline->_labels.data + outline->_label_offsets.data[index * 2];
                outline->_rows.data[index].badge = outline->_labels.data + outline->_label_offsets.data[index * 2 + 1];
            }
            outline->_built_serial = nodes::serial(tree);
            outline->_structure_version = nodes::structure_version(tree);
            outline->_labels_version = nodes::labels_version(tree);
            outline->_root = options.root.handle.value;
            outline->_type = options.type.index;
            return outline->_rows.length;
        }

        // Where a drop of `source` on `target` in `zone` would put it: the parent it would have. False where the tree
        // would not take it - locked, onto itself, into its own subtree, or under a parent its type refuses.
        static bool _outline_drop_parent(nodes::tree_t *tree, const nodes_outline_t *outline, nodes::node_t source, nodes::node_t target, int32_t zone, nodes::node_t *out_parent)
        {
            *out_parent = {};
            if (!nodes::valid(tree, source) || !nodes::valid(tree, target) || nodes::locked(tree) || nodes::equals(source, target) || nodes::is_ancestor(tree, source, target))
            {
                return false;
            }
            bool first_child = zone > 0 && nodes::child_count(tree, target) > 0 && tree_expanded(outline->tree, target.handle.value);
            nodes::node_t parent = (zone == 0 || first_child) ? target : nodes::parent(tree, target);
            if (!nodes::type_allows_parent(tree, nodes::type_of(tree, source), parent))
            {
                return false;
            }
            *out_parent = parent;
            return true;
        }

        struct _outline_pass_t
        {
            nodes::tree_t *tree;
            nodes_outline_t *outline;
        };

        static void _outline_drop_indicator(builder_t builder, const tree_row_t &row, int32_t zone)
        {
            const theme_t &tokens = theme(builder);
            float32_t scale = ui::scale(builder);
            float32_t width = row.item.rectangle.width / scale;
            float32_t height = row.item.rectangle.height / scale;
            render_buffer_t buffer = element_render(builder, row.item.element);
            if (zone == 0)
            {
                color_t tint = tokens.accent;
                tint.a *= 0.25f;
                add_rect(buffer, {0.0f, 0.0f, width, height}, {.fill = solid(tint)});
                return;
            }
            float32_t y = zone < 0 ? 1.0f : height - 1.0f;
            vector2_t line[2] = {{row.content_x, y}, {width, y}};
            add_stroke(buffer, line, 2, {.paint = solid(tokens.accent), .width = points(2.0f)});
        }

        // Inside the tree view: which third of the row the pointer is in, whether the tree takes the drop there, and
        // the mark that says so. A drop is recorded, never applied here - the rows are being read this very call.
        static void _outline_row(void *user_data, builder_t builder, const tree_row_t &row)
        {
            _outline_pass_t *pass = (_outline_pass_t *)user_data;
            if (!row.drop_source)
            {
                return;
            }
            float32_t height = row.item.rectangle.height;
            float32_t y = row.item.pointer.y;
            int32_t zone = y < height * 0.25f ? -1 : (y > height * 0.75f ? 1 : 0);
            nodes::node_t parent;
            if (!_outline_drop_parent(pass->tree, pass->outline, _node_of(row.drop_source), _node_of(row.id), zone, &parent))
            {
                set_cursor(context(builder), application::cursor_t::not_allowed);
                return;
            }
            _outline_drop_indicator(builder, row, zone);
            if (row.item.dropped)
            {
                pass->outline->_drop_source = row.drop_source;
                pass->outline->_drop_target = row.id;
                pass->outline->_drop_zone = zone;
            }
        }

        // The drop applied, through the tree's doors; the event says where the node was, for an undo
        static void _outline_apply_drop(nodes::tree_t *tree, nodes_outline_t *outline, nodes_outline_event_t *event)
        {
            nodes::node_t source = _node_of(outline->_drop_source);
            nodes::node_t target = _node_of(outline->_drop_target);
            int32_t zone = outline->_drop_zone;
            outline->_drop_source = 0;
            outline->_drop_target = 0;
            nodes::node_t parent;
            if (!_outline_drop_parent(tree, outline, source, target, zone, &parent)) // asked again: a frame has passed
            {
                return;
            }
            nodes::node_t from = nodes::parent(tree, source);
            nodes::node_t before = nodes::next_sibling(tree, source);
            if (zone < 0)
            {
                nodes::attach_before(tree, source, target);
            }
            else if (zone == 0)
            {
                nodes::attach(tree, source, target);
                tree_expand(&outline->tree, target.handle.value, true);
            }
            else if (nodes::equals(parent, target))
            {
                nodes::attach_at(tree, source, target, 0); // after an open row: its first child
            }
            else
            {
                nodes::node_t next = nodes::next_sibling(tree, target);
                if (nodes::equals(next, source))
                {
                    return; // already there
                }
                if (nodes::valid(tree, next))
                {
                    nodes::attach_before(tree, source, next);
                }
                else
                {
                    nodes::attach_at(tree, source, parent, 0xffffffffu); // the last, among the roots when parent is {}
                }
            }
            if (nodes::equals(nodes::parent(tree, source), from) && nodes::equals(nodes::next_sibling(tree, source), before))
            {
                return; // nothing moved
            }
            event->moved = source;
            event->moved_from = from;
            event->moved_before = before;
        }

        nodes_outline_event_t nodes_outline(builder_t builder, nodes::tree_t *tree, nodes_outline_t *outline, const nodes_outline_options_t &options, source_t source)
        {
            nodes_outline_event_t event = {};
            _outline_allocator(outline);
            // the rows kept while nothing they show moved: a build is O(nodes), the check five reads - the tree's serial
            // first, since a tree freed and made again may stand at the same address with the same versions
            bool current = outline->_built_serial == nodes::serial(tree) && outline->_structure_version == nodes::structure_version(tree) && outline->_labels_version == nodes::labels_version(tree) && outline->_root == options.root.handle.value && outline->_type == options.type.index;
            if (!current)
            {
                _nodes_outline_build(tree, outline, options);
            }
            _outline_pass_t pass = {tree, outline};
            tree_options_t view = {};
            view.filter = options.filter;
            view.height = 0.0f; // the rows grow into the outline's box, which is `height` tall with the statistics line in it
            view.multiple_selection = options.multiple_selection;
            view.drag_rows = options.move;
            view.row_callback = _outline_row;
            view.user_data = &pass;
            uint64_t renaming = outline->tree.rename_id;
            begin_box(builder, {.id = "nodes outline", .width = grow(), .height = options.height > 0.0f ? fixed(options.height) : grow(), .gap = points(4.0f), .source = source});
            tree_event_t seen = tree_view(builder, &outline->tree, outline->_rows.data, outline->_rows.length, view, source);
            if (outline->tree.rename_id != 0 && renaming == 0)
            {
                // a rename begun this call (F2): refused without the option, and a node with no name offered none
                if (!options.rename)
                {
                    outline->tree.rename_id = 0;
                }
                else if (!nodes::name(tree, _node_of(outline->tree.rename_id)))
                {
                    outline->tree.rename_text[0] = 0;
                }
            }
            if (options.statistics)
            {
                nodes::statistics_t counted = nodes::statistics(tree);
                // inset as the rows are, and wrapped: a narrow outline shows the whole line, never a cut one
                float32_t inset = _metrics(builder).padding_x;
                text_muted(builder, format(builder, "%u nodes, %u types, %u aspects; %.1f of %.1f KB", counted.nodes, counted.types, counted.aspects, (float64_t)counted.bytes_in_use / 1024.0, (float64_t)counted.bytes_reserved / 1024.0), {.wrap = pyco::text::wrap_t::word, .width = grow(), .padding = edges(inset, 0.0f)});
            }
            end_box(builder);
            event.activated = _node_of(seen.activated);
            event.context_menu = _node_of(seen.context_menu);
            event.selection_changed = seen.selection_changed;
            if (seen.renamed != 0 && options.rename)
            {
                nodes::node_t node = _node_of(seen.renamed);
                if (nodes::valid(tree, node))
                {
                    if (nodes::name(tree, node))
                    {
                        // the old name out of this call's labels: the tree may give its own copy back with the rename
                        for (uint32_t index = 0; index < outline->_rows.length; index++)
                        {
                            if (outline->_rows.data[index].id == seen.renamed)
                            {
                                event.renamed_from = outline->_rows.data[index].label;
                                break;
                            }
                        }
                    }
                    nodes::set_name(tree, node, outline->tree.rename_text[0] ? outline->tree.rename_text : nullptr);
                    event.renamed = node;
                }
            }
            if (outline->_drop_source != 0 && options.move)
            {
                _outline_apply_drop(tree, outline, &event);
            }
            return event;
        }

        void clear_nodes_outline(nodes_outline_t *outline)
        {
            clear_tree(&outline->tree);
            if (outline->_rows.allocator)
            {
                list_free(&outline->_rows);
                list_free(&outline->_labels);
                list_free(&outline->_label_offsets);
            }
            *outline = {};
        }

        bool nodes_outline_selected(const nodes_outline_t &outline, nodes::node_t node) { return node.handle.value != 0 && tree_selected(outline.tree, node.handle.value); }

        void nodes_outline_select(nodes_outline_t *outline, nodes::node_t node, bool selected)
        {
            if (node.handle.value == 0)
            {
                return;
            }
            if (selected)
            {
                tree_select(&outline->tree, node.handle.value);
            }
            else
            {
                tree_deselect(&outline->tree, node.handle.value);
            }
        }

        void nodes_outline_reveal(nodes_outline_t *outline, nodes::node_t node)
        {
            if (node.handle.value != 0)
            {
                tree_reveal(&outline->tree, node.handle.value);
            }
        }

        // ---- the properties -------------------------------------------------------------------

        // One value's place: a column of the type or of an aspect, and a part of it
        struct _value_place_t
        {
            nodes::tree_t *tree;
            nodes::node_t node;
            nodes::aspect_t aspect; // {} = the type's column
            nodes::column_t column;
            uint32_t offset;
            uint32_t size;
            nodes::value_kind_t kind;
            const nodes::column_description_t *description; // the column's or the member's: its range, step, names, flags
            bool read_only;
            uint64_t key; // the controls' identity in the grid
        };

        static const uint8_t *_read(const _value_place_t &place)
        {
            const void *bytes = place.aspect.index != 0 ? nodes::aspect_field_const(place.tree, place.node, place.aspect, place.column) : nodes::field_const(place.tree, place.node, place.column);
            return bytes ? (const uint8_t *)bytes + place.offset : nullptr;
        }

        // The write, through the door that moves the column's version and the node's
        static void _write(const _value_place_t &place, const void *value, uint32_t size)
        {
            void *bytes = place.aspect.index != 0 ? nodes::aspect_field(place.tree, place.node, place.aspect, place.column) : nodes::field(place.tree, place.node, place.column);
            if (bytes)
            {
                memcpy((uint8_t *)bytes + place.offset, value, size);
            }
        }

        static void _hex(builder_t builder, const uint8_t *bytes, uint32_t size)
        {
            constexpr uint32_t SHOWN = 24;
            char text[SHOWN * 3 + 32];
            uint32_t length = 0;
            static const char DIGITS[] = "0123456789abcdef";
            for (uint32_t index = 0; index < size && index < SHOWN; index++)
            {
                text[length++] = DIGITS[bytes[index] >> 4];
                text[length++] = DIGITS[bytes[index] & 15];
                text[length++] = ' ';
            }
            text[length > 0 ? length - 1 : 0] = 0;
            if (size > SHOWN)
            {
                snprintf(text + length - 1, sizeof(text) - (length - 1), " ... %u bytes", size);
            }
            text_muted(builder, size == 0 ? "no bytes" : text);
        }

        // The integer kinds' own range, where the description gives none; int64 unbounded (both 0)
        static void _integer_range(nodes::value_kind_t kind, float64_t *minimum, float64_t *maximum)
        {
            *minimum = 0.0;
            *maximum = 0.0;
            if (kind == nodes::value_kind_t::int8)
            {
                *minimum = -128.0;
                *maximum = 127.0;
            }
            else if (kind == nodes::value_kind_t::uint8)
            {
                *maximum = 255.0;
            }
            else if (kind == nodes::value_kind_t::int16)
            {
                *minimum = -32768.0;
                *maximum = 32767.0;
            }
            else if (kind == nodes::value_kind_t::uint16)
            {
                *maximum = 65535.0;
            }
            else if (kind == nodes::value_kind_t::int32)
            {
                *minimum = -2147483648.0;
                *maximum = 2147483647.0;
            }
            else if (kind == nodes::value_kind_t::uint32)
            {
                *maximum = 4294967295.0;
            }
            else if (kind == nodes::value_kind_t::uint64)
            {
                *maximum = 9223372036854775807.0; // the field holds an int64: a value past it is shown as its text
            }
        }

        // an integer kind's value, widened: signed kinds sign-extended, unsigned ones not
        static int64_t _integer_read(nodes::value_kind_t kind, const uint8_t *bytes)
        {
            uint32_t size = nodes::value_kind_size(kind);
            bool is_signed = kind == nodes::value_kind_t::int8 || kind == nodes::value_kind_t::int16 || kind == nodes::value_kind_t::int32 || kind == nodes::value_kind_t::int64;
            uint64_t value = 0;
            memcpy(&value, bytes, size); // little-endian: the low bytes
            if (is_signed && size < 8 && (value >> (size * 8 - 1)) & 1)
            {
                value |= ~0ull << (size * 8);
            }
            return (int64_t)value;
        }

        // the integer written back at its kind's width, its low bytes (the field clamped it to the kind's range)
        static void _integer_write(const _value_place_t &place, int64_t value)
        {
            _write(place, &value, nodes::value_kind_size(place.kind));
        }

        static void _field_event(const _value_place_t &place, const field_event_t &edited, nodes_properties_event_t *event)
        {
            if (edited.changed)
            {
                event->changed = place.column;
            }
            if (edited.committed)
            {
                event->committed = place.column;
            }
        }

        // ---- a float's notch and places ----------------------------------------

        // Where nothing said a step: a hundredth of the range when there is one, else `unbounded` - a tenth for a
        // number, a degree for an angle. The field's own would be a thousandth, a notch a hand barely sees.
        static float64_t _step_or_default(float64_t minimum, float64_t maximum, float64_t step, float64_t unbounded)
        {
            if (step > 0.0)
            {
                return step;
            }
            return maximum > minimum ? (maximum - minimum) / 100.0 : unbounded;
        }

        // Three places, or what a finer step needs: a coarse notch never rounds away what was typed, as the field's own
        // rule would from a step of 0.1 (one place)
        static uint32_t _places(float64_t step)
        {
            constexpr uint32_t MOST = 6; // the number field's own limit
            float64_t scaled = fabs(step);
            uint32_t needed = MOST;
            for (uint32_t places = 0; places < MOST; places++)
            {
                if (fabs(scaled - floor(scaled + 0.5)) < 1e-9)
                {
                    needed = places;
                    break;
                }
                scaled *= 10.0;
            }
            return needed > 3 ? needed : 3;
        }

        // ---- a rotation as three angles ----------------------------------------

        constexpr float64_t _DEGREES_A_RADIAN = 57.295779513082320876798;

        // What the pane showed and the quaternion it made, under the rotation field's id while the field is declared:
        // shown again while the stored quaternion is still that one, so an edit never jumps - a pole does not turn 90
        // into 89.99 and a spin of the other two - and taken from the quaternion again when it is another.
        struct _held_angles_t
        {
            float32_t degrees[3];
            quaternion_t made;
        };

        static state_kind_t _held_angles_kind(context_t owner)
        {
            return register_state(owner, "ui.nodes.angles", sizeof(_held_angles_t), alignof(_held_angles_t), state_lifetime_t::while_declared);
        }

        // one turn within 1e-6 a component, either sign: a game that renormalises a rotation every frame keeps the
        // angles the pane showed
        static bool _same_turn(quaternion_t first, quaternion_t second)
        {
            float32_t sign = first.x * second.x + first.y * second.y + first.z * second.z + first.w * second.w < 0.0f ? -1.0f : 1.0f;
            return fabsf(first.x - sign * second.x) <= 1e-6f && fabsf(first.y - sign * second.y) <= 1e-6f && fabsf(first.z - sign * second.z) <= 1e-6f && fabsf(first.w - sign * second.w) <= 1e-6f;
        }

        // A quaternion as X, Y and Z in degrees, edited through quaternion_from_euler; nothing is written until a field
        // changes. The field's id carries the node, so another node's rotation is never shown with these angles.
        static void _rotation_control(builder_t builder, const _value_place_t &place, const uint8_t *bytes, nodes_properties_event_t *event)
        {
            quaternion_t stored;
            memcpy(&stored, bytes, sizeof(stored));
            const char *label = format(builder, "##%llx", (unsigned long long)hash_combine(place.key, place.node.handle.value));
            uint64_t field = id(builder, label);
            state_kind_t kind = _held_angles_kind(context(builder));
            const _held_angles_t *held = (const _held_angles_t *)state(builder, field, kind);
            float32_t degrees[3];
            if (held && _same_turn(held->made, stored))
            {
                memcpy(degrees, held->degrees, sizeof(degrees));
            }
            else
            {
                vector3_t radians = quaternion_to_euler(stored);
                // + 0: an angle of -0 (atan2's answer for a turn of none from one side) shows as 0, not "-0.000"
                degrees[0] = (float32_t)((float64_t)radians.x * _DEGREES_A_RADIAN + 0.0);
                degrees[1] = (float32_t)((float64_t)radians.y * _DEGREES_A_RADIAN + 0.0);
                degrees[2] = (float32_t)((float64_t)radians.z * _DEGREES_A_RADIAN + 0.0);
            }
            const nodes::column_description_t *said = place.description;
            float64_t minimum = said ? said->minimum : 0.0;
            float64_t maximum = said ? said->maximum : 0.0;
            float64_t step = _step_or_default(minimum, maximum, said ? said->step : 0.0, 1.0);
            field_event_t edited = vector_field(builder, label, degrees, 3, {.minimum = minimum, .maximum = maximum, .step = step, .decimals = _places(step), .read_only = place.read_only});
            if (edited.changed && !place.read_only)
            {
                quaternion_t made = quaternion_from_euler({(float32_t)((float64_t)degrees[0] / _DEGREES_A_RADIAN), (float32_t)((float64_t)degrees[1] / _DEGREES_A_RADIAN), (float32_t)((float64_t)degrees[2] / _DEGREES_A_RADIAN)});
                _write(place, &made, sizeof(made));
                _held_angles_t *kept = (_held_angles_t *)write_state(builder, field, kind);
                if (kept)
                {
                    memcpy(kept->degrees, degrees, sizeof(degrees));
                    kept->made = made;
                }
            }
            _field_event(place, edited, event);
        }

        // One value's control, by its kind, inside an open row
        static void _value_control(builder_t builder, const _value_place_t &place, nodes_properties_event_t *event)
        {
            const uint8_t *bytes = _read(place);
            if (!bytes)
            {
                return;
            }
            const char *label = format(builder, "##%llx", (unsigned long long)place.key);
            if (place.size < nodes::value_kind_size(place.kind))
            {
                text_muted(builder, format(builder, "%u bytes", place.size)); // less than its kind reads: never a byte past it
                return;
            }
            float64_t minimum = place.description ? place.description->minimum : 0.0;
            float64_t maximum = place.description ? place.description->maximum : 0.0;
            float64_t step = place.description ? place.description->step : 0.0;
            bool angle = place.description && (place.description->flags & nodes::COLUMN_ANGLE) != 0; // degrees shown, radians kept
            float64_t float_step = _step_or_default(minimum, maximum, step, angle ? 1.0 : 0.1);
            uint32_t float_places = _places(float_step);
            switch (place.kind)
            {
            case nodes::value_kind_t::boolean:
            {
                bool value = bytes[0] != 0;
                if (place.read_only)
                {
                    text(builder, value ? "true" : "false");
                }
                else if (checkbox(builder, label, &value))
                {
                    uint8_t written = value ? 1 : 0;
                    _write(place, &written, 1);
                    event->changed = place.column;
                    event->committed = place.column;
                }
                return;
            }
            case nodes::value_kind_t::int8:
            case nodes::value_kind_t::uint8:
            case nodes::value_kind_t::int16:
            case nodes::value_kind_t::uint16:
            case nodes::value_kind_t::int32:
            case nodes::value_kind_t::uint32:
            case nodes::value_kind_t::int64:
            case nodes::value_kind_t::uint64:
            {
                int64_t value = _integer_read(place.kind, bytes);
                if (place.kind == nodes::value_kind_t::uint64 && value < 0)
                {
                    // past int64's range: its unsigned text, read-only - a number field would hand it over negative
                    text(builder, format(builder, "%llu", (unsigned long long)(uint64_t)value));
                    return;
                }
                const nodes::column_description_t *said = place.description;
                if (said && said->value_count > 0 && value >= 0 && (uint64_t)value < said->value_count)
                {
                    // a value with names: one of them
                    if (place.read_only)
                    {
                        text(builder, said->value_names[value]);
                        return;
                    }
                    uint32_t selected = (uint32_t)value;
                    if (dropdown(builder, label, said->value_names, said->value_count, &selected))
                    {
                        _integer_write(place, (int64_t)selected);
                        event->changed = place.column;
                        event->committed = place.column;
                    }
                    return;
                }
                if (minimum == maximum)
                {
                    _integer_range(place.kind, &minimum, &maximum);
                }
                number_field_options_t number = {.minimum = minimum, .maximum = maximum, .step = step, .read_only = place.read_only};
                field_event_t edited = number_field(builder, label, &value, number);
                if (edited.changed)
                {
                    _integer_write(place, value);
                }
                _field_event(place, edited, event);
                return;
            }
            case nodes::value_kind_t::float32:
            {
                float32_t kept;
                memcpy(&kept, bytes, sizeof(kept));
                float32_t value = angle ? (float32_t)((float64_t)kept * _DEGREES_A_RADIAN) : kept;
                field_event_t edited = number_field(builder, label, &value, {.minimum = minimum, .maximum = maximum, .step = float_step, .decimals = float_places, .read_only = place.read_only});
                if (edited.changed)
                {
                    kept = angle ? (float32_t)((float64_t)value / _DEGREES_A_RADIAN) : value;
                    _write(place, &kept, sizeof(kept));
                }
                _field_event(place, edited, event);
                return;
            }
            case nodes::value_kind_t::float64:
            {
                float64_t kept;
                memcpy(&kept, bytes, sizeof(kept));
                float64_t value = angle ? kept * _DEGREES_A_RADIAN : kept;
                field_event_t edited = number_field(builder, label, &value, {.minimum = minimum, .maximum = maximum, .step = float_step, .decimals = float_places, .read_only = place.read_only});
                if (edited.changed)
                {
                    kept = angle ? value / _DEGREES_A_RADIAN : value;
                    _write(place, &kept, sizeof(kept));
                }
                _field_event(place, edited, event);
                return;
            }
            case nodes::value_kind_t::quaternion:
                _rotation_control(builder, place, bytes, event);
                return;
            case nodes::value_kind_t::vector2:
            case nodes::value_kind_t::vector3:
            case nodes::value_kind_t::vector4:
            {
                uint32_t count = nodes::value_kind_size(place.kind) / sizeof(float32_t);
                float32_t values[4];
                memcpy(values, bytes, count * sizeof(float32_t));
                field_event_t edited = vector_field(builder, label, values, count, {.minimum = minimum, .maximum = maximum, .step = _step_or_default(minimum, maximum, step, 0.1), .decimals = _places(_step_or_default(minimum, maximum, step, 0.1)), .read_only = place.read_only});
                if (edited.changed && !place.read_only)
                {
                    _write(place, values, count * sizeof(float32_t));
                }
                _field_event(place, edited, event);
                return;
            }
            case nodes::value_kind_t::color:
            {
                color_t value;
                memcpy(&value, bytes, sizeof(value));
                field_event_t edited = color_field(builder, label, &value, {.alpha = true, .read_only = place.read_only});
                if (edited.changed)
                {
                    _write(place, &value, sizeof(value));
                }
                _field_event(place, edited, event);
                return;
            }
            case nodes::value_kind_t::string:
            {
                // the column's own bytes, its size the field's capacity: the text handed over always fits it - cut at
                // size - 1 where the column holds no terminator inside its size
                if (place.size == 0)
                {
                    return;
                }
                allocator_t *scratch = allocator_temporary();
                char *value = (char *)allocate(scratch, place.size + 1, 1);
                size_t held = strnlen((const char *)bytes, place.size - 1);
                memcpy(value, bytes, held);
                memset(value + held, 0, place.size + 1 - held);
                field_event_t edited = text_field(builder, label, value, place.size, {.read_only = place.read_only});
                if (edited.changed)
                {
                    size_t length = strnlen(value, place.size);
                    memset(value + length, 0, place.size - length);
                    _write(place, value, place.size);
                }
                _field_event(place, edited, event);
                free(scratch, value, place.size + 1);
                return;
            }
            case nodes::value_kind_t::node_reference:
            {
                nodes::node_t target;
                memcpy(&target, bytes, sizeof(target));
                if (target.handle.value == 0)
                {
                    text_muted(builder, "none");
                    return;
                }
                if (!nodes::valid(place.tree, target))
                {
                    text_muted(builder, format(builder, "#%u, gone", handle_index(target.handle)));
                    return;
                }
                const char *target_name = nodes::name(place.tree, target);
                const char *shown = target_name ? format(builder, "%s##%llx", target_name, (unsigned long long)place.key) : format(builder, "#%u##%llx", handle_index(target.handle), (unsigned long long)place.key);
                if (link(builder, shown))
                {
                    event->followed = target; // reported, never done: what following means is the app's
                }
                return;
            }
            case nodes::value_kind_t::matrix4:
            {
                float32_t values[16];
                memcpy(values, bytes, sizeof(values));
                text_muted(builder, format(builder, "translation (%g, %g, %g)", (float64_t)values[12], (float64_t)values[13], (float64_t)values[14]));
                return;
            }
            case nodes::value_kind_t::transform2x3:
            {
                float32_t values[6];
                memcpy(values, bytes, sizeof(values));
                text_muted(builder, format(builder, "(%g %g %g %g), translation (%g, %g)", (float64_t)values[0], (float64_t)values[1], (float64_t)values[2], (float64_t)values[3], (float64_t)values[4], (float64_t)values[5]));
                return;
            }
            case nodes::value_kind_t::raw:
            case nodes::value_kind_t::handle:
            case nodes::value_kind_t::structure:
                _hex(builder, bytes, place.size);
                return;
            }
        }

        // whether a kind is shown only with the `raw` option: its bytes and nothing else
        static bool _bytes_only(nodes::value_kind_t kind) { return kind == nodes::value_kind_t::raw || kind == nodes::value_kind_t::handle || kind == nodes::value_kind_t::structure; }

        // A column's row, or its members' group
        static void _column_rows(builder_t builder, properties_t *properties, nodes::tree_t *tree, nodes::node_t node, nodes::aspect_t aspect, nodes::column_t column, const nodes_properties_options_t &options, nodes_properties_event_t *event)
        {
            nodes::column_description_t said = nodes::column_description(tree, column);
            if ((said.flags & nodes::COLUMN_HIDDEN) && !options.hidden)
            {
                return;
            }
            bool transient = (said.flags & nodes::COLUMN_TRANSIENT) != 0;
            if (transient && !options.transient)
            {
                return;
            }
            bool read_only = transient || (said.flags & nodes::COLUMN_READ_ONLY) != 0;
            const char *column_name = nodes::column_name(tree, column);
            uint32_t members = nodes::member_count(tree, column);
            uint64_t key = ((uint64_t)aspect.index << 40) | ((uint64_t)column.index << 16);
            if (members == 0)
            {
                nodes::value_kind_t kind = nodes::column_kind(tree, column);
                if (_bytes_only(kind) && !options.raw)
                {
                    return;
                }
                property_options_t row = {.tooltip = said.description, .read_only = read_only};
                if (begin_property(builder, properties, column_name, row))
                {
                    _value_place_t place = {tree, node, aspect, column, 0, nodes::column_size(tree, column), kind, &said, read_only, key};
                    _value_control(builder, place, event);
                    end_property(builder, properties);
                }
                return;
            }
            if (!begin_property_group(builder, properties, column_name))
            {
                return;
            }
            for (uint32_t member_index = 0; member_index < members; member_index++)
            {
                nodes::member_t member = nodes::member(tree, column, member_index);
                if (_bytes_only(member.kind) && !options.raw)
                {
                    continue;
                }
                // a member by what it says, its column's flags still over it
                nodes::column_description_t member_said = nodes::member_description(tree, column, member_index);
                if ((member_said.flags & nodes::COLUMN_HIDDEN) && !options.hidden)
                {
                    continue;
                }
                bool member_transient = (member_said.flags & nodes::COLUMN_TRANSIENT) != 0;
                if (member_transient && !options.transient)
                {
                    continue;
                }
                bool member_read_only = read_only || member_transient || (member_said.flags & nodes::COLUMN_READ_ONLY) != 0;
                if (begin_property(builder, properties, member.name, {.tooltip = member_said.description, .read_only = member_read_only}))
                {
                    _value_place_t place = {tree, node, aspect, column, member.offset, member.size, member.kind, &member_said, member_read_only, key | (member_index + 1)};
                    _value_control(builder, place, event);
                    end_property(builder, properties);
                }
            }
            end_property_group(builder, properties);
        }

        nodes_properties_event_t nodes_properties(builder_t builder, nodes::tree_t *tree, nodes::node_t node, properties_t *properties, const nodes_properties_options_t &options, source_t source)
        {
            nodes_properties_event_t event = {};
            if (!nodes::valid(tree, node))
            {
                text_muted(builder, "No node", {.source = source});
                return event;
            }
            if (!begin_properties(builder, properties, {.filter = options.filter, .striped = true, .small = options.small}, source))
            {
                return event;
            }
            nodes::type_t type = nodes::type_of(tree, node);
            // the node itself
            if (begin_property(builder, properties, "Name"))
            {
                const char *name = nodes::name(tree, node);
                if (options.rename)
                {
                    char text[256];
                    snprintf(text, sizeof(text), "%s", name ? name : "");
                    field_event_t edited = text_field(builder, "##name", text, sizeof(text), {.placeholder = format(builder, "#%u", handle_index(node.handle))});
                    if (edited.changed)
                    {
                        nodes::set_name(tree, node, text[0] ? text : nullptr);
                        event.renamed = true;
                    }
                }
                else
                {
                    text(builder, name ? name : format(builder, "#%u", handle_index(node.handle)));
                }
                end_property(builder, properties);
            }
            if (begin_property(builder, properties, "Type", {.read_only = true}))
            {
                text(builder, nodes::type_name(tree, type));
                end_property(builder, properties);
            }
            if (begin_property(builder, properties, "Slot", {.read_only = true}))
            {
                text_muted(builder, format(builder, "#%u", handle_index(node.handle))); // the index alone: a generation is seeded per tree, noise to a reader
                end_property(builder, properties);
            }
            if (begin_property(builder, properties, "Enabled"))
            {
                bool enabled = nodes::enabled(tree, node);
                if (checkbox(builder, "##enabled", &enabled))
                {
                    nodes::set_enabled(tree, node, enabled);
                    event.enabled_changed = true;
                }
                end_property(builder, properties);
            }
            // the type's columns, then each aspect's
            uint32_t columns = nodes::column_count(tree, type);
            if (columns > 0 && begin_property_group(builder, properties, nodes::type_name(tree, type)))
            {
                for (uint32_t column_index = 0; column_index < columns; column_index++)
                {
                    _column_rows(builder, properties, tree, node, {}, nodes::column_at(tree, type, column_index), options, &event);
                }
                end_property_group(builder, properties);
            }
            uint32_t aspects = nodes::aspect_count(tree);
            for (uint32_t aspect_index = 1; aspect_index <= aspects; aspect_index++)
            {
                nodes::aspect_t aspect = {aspect_index};
                if (!nodes::type_has_aspect(tree, type, aspect) || !begin_property_group(builder, properties, nodes::aspect_name(tree, aspect)))
                {
                    continue;
                }
                uint32_t aspect_columns = nodes::aspect_column_count(tree, aspect);
                for (uint32_t column_index = 0; column_index < aspect_columns; column_index++)
                {
                    _column_rows(builder, properties, tree, node, aspect, nodes::column_at(tree, aspect, column_index), options, &event);
                }
                end_property_group(builder, properties);
            }
            end_properties(builder, properties, source);
            return event;
        }
    } // namespace ui
} // namespace pyco
