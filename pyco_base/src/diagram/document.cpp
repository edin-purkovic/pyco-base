// pyco_base/src/diagram/document.cpp - a diagram's .pdoc form: one record the app
// adds where it likes, its counter and a block a kind, written in id order and read all or nothing -
// one client of the door a graph is written and restored through in any format.

#include "internal.h"
#include <stdio.h>

namespace pyco
{
    namespace diagram
    {
        static const char *const TURN_WORDS[] = {"none", "quarter", "half", "three_quarters"};
        static const char *const SIDE_WORDS[] = {"automatic", "left", "right", "top", "bottom"};
        static const char *const PLACEMENT_WORDS[] = {"row", "spaced", "at"};
        static const char *const DIRECTION_WORDS[] = {"both", "in", "out"};
        static const char *const CAPACITY_WORDS[] = {"any", "one"};
        static const char *const SHAPE_WORDS[] = {"curve", "straight", "orthogonal"};
        static const char *const OUTLINE_WORDS[] = {"none", "rectangle", "rounded", "pill", "diamond", "parallelogram", "hexagon", "document", "cylinder", "subroutine", "ellipse"};
        static_assert(PYCO_COUNT_OF(OUTLINE_WORDS) == (uint32_t)outline_t::ellipse + 1, "an outline with no word of its own in the .pdoc form");

        // ---- writing ----------------------------------------------------------------------------

        void graph_write(document::record_t *record, const graph_t &graph)
        {
            const graph_records_t records = graph_records(graph);
            document::write_uint64(record, string("next"), records.next);
            document::writer_t nodes = document::write(record, string("nodes"));
            for (uint32_t index = 0; index < records.node_count; index++)
            {
                const node_description_t &node = records.nodes[index];
                document::write_uint64(&nodes, node.id);
                document::write_float64(&nodes, node.x);
                document::write_float64(&nodes, node.y);
                document::write_float32(&nodes, node.width);
                document::write_float32(&nodes, node.height);
                document::write_float32(&nodes, node.open_width);
                document::write_float32(&nodes, node.open_height);
                document::write_bool(&nodes, node.collapsed);
                document::write_enum(&nodes, TURN_WORDS, PYCO_COUNT_OF(TURN_WORDS), (uint32_t)node.turn & 3u);
                document::write_bool(&nodes, node.mirror);
                document::write_uint64(&nodes, node.frame.id);
                document::write_bool(&nodes, node.is_frame);
                document::write_bool(&nodes, node.pinned);
                document::write_enum(&nodes, OUTLINE_WORDS, PYCO_COUNT_OF(OUTLINE_WORDS), (uint32_t)node.outline);
                document::write_line(&nodes);
            }
            document::write_end(&nodes);
            document::writer_t ports = document::write(record, string("ports"));
            for (uint32_t index = 0; index < records.port_count; index++)
            {
                const port_description_t &port = records.ports[index];
                document::write_uint64(&ports, port.id);
                document::write_uint64(&ports, port.node.id);
                document::write_text(&ports, string(port.name));
                document::write_enum(&ports, SIDE_WORDS, PYCO_COUNT_OF(SIDE_WORDS), (uint32_t)port.side);
                document::write_enum(&ports, PLACEMENT_WORDS, PYCO_COUNT_OF(PLACEMENT_WORDS), (uint32_t)port.placement);
                document::write_float32(&ports, port.offset);
                document::write_float32(&ports, port.written_offset);
                document::write_text(&ports, string(port.kind ? port.kind : ""));
                document::write_enum(&ports, DIRECTION_WORDS, PYCO_COUNT_OF(DIRECTION_WORDS), (uint32_t)port.direction);
                document::write_enum(&ports, CAPACITY_WORDS, PYCO_COUNT_OF(CAPACITY_WORDS), (uint32_t)port.capacity);
                document::write_line(&ports);
            }
            document::write_end(&ports);
            document::writer_t joints = document::write(record, string("joints"));
            for (uint32_t index = 0; index < records.joint_count; index++)
            {
                const joint_description_t &joint = records.joints[index];
                document::write_uint64(&joints, joint.id);
                document::write_float64(&joints, joint.x);
                document::write_float64(&joints, joint.y);
                document::write_uint64(&joints, joint.frame.id);
                document::write_line(&joints);
            }
            document::write_end(&joints);
            document::writer_t wires = document::write(record, string("wires"));
            for (uint32_t index = 0; index < records.wire_count; index++)
            {
                const wire_description_t &wire = records.wires[index];
                document::write_uint64(&wires, wire.id);
                document::write_uint64(&wires, wire.from.id);
                document::write_uint64(&wires, wire.to.id);
                document::write_enum(&wires, SHAPE_WORDS, PYCO_COUNT_OF(SHAPE_WORDS), (uint32_t)wire.shape);
                document::write_line(&wires);
            }
            document::write_end(&wires);
        }

        // ---- reading ----------------------------------------------------------------------------

        static bool _refuse(const _form_rows_t *rows, uint32_t line, const char *what)
        {
            set_error("%s:%u: diagram: %s", rows->record->path ? rows->record->path : "diagram", line, what);
            return false;
        }

        static uint32_t _line_of(const document::entry_t &attribute, uint32_t row) { return attribute.line ? attribute.line + 1 + row : 0; }

        static bool _read_enum(document::reader_t *reader, const char *const *names, uint32_t count, uint32_t *value) { return document::read_enum(reader, names, count, value); }

        // A row's reader naming the file its record came from: an entry does not know its record,
        // so a reader of one says the path only where its caller hands it over, as read(record, key)
        // does - or a word refused in a row is said of "document".
        static document::reader_t _row_reader(const _form_rows_t *rows, const document::entry_t &attribute, uint32_t row)
        {
            document::reader_t reader = document::read_line(attribute, row);
            reader.path = rows->record->path;
            return reader;
        }

        static bool _read_nodes(_form_rows_t *rows, const document::entry_t &attribute)
        {
            for (uint32_t row = 0; row < document::line_count(attribute); row++)
            {
                document::reader_t reader = _row_reader(rows, attribute, row);
                node_description_t node = {};
                uint32_t turn = 0;
                uint32_t outline = 0;
                if (!document::read_uint64(&reader, &node.id) || !document::read_float64(&reader, &node.x) || !document::read_float64(&reader, &node.y) ||
                    !document::read_float32(&reader, &node.width) || !document::read_float32(&reader, &node.height) || !document::read_float32(&reader, &node.open_width) ||
                    !document::read_float32(&reader, &node.open_height) || !document::read_bool(&reader, &node.collapsed) ||
                    !_read_enum(&reader, TURN_WORDS, PYCO_COUNT_OF(TURN_WORDS), &turn) || !document::read_bool(&reader, &node.mirror) ||
                    !document::read_uint64(&reader, &node.frame.id) || !document::read_bool(&reader, &node.is_frame) || !document::read_bool(&reader, &node.pinned) ||
                    !_read_enum(&reader, OUTLINE_WORDS, PYCO_COUNT_OF(OUTLINE_WORDS), &outline) || !document::read_end(&reader))
                {
                    return false;
                }
                node.turn = (rotation_t)turn;
                node.outline = (outline_t)outline;
                list_push(&rows->nodes, node);
                list_push(&rows->lines[0], _line_of(attribute, row));
            }
            return true;
        }

        static bool _read_ports(_form_rows_t *rows, const document::entry_t &attribute)
        {
            for (uint32_t row = 0; row < document::line_count(attribute); row++)
            {
                document::reader_t reader = _row_reader(rows, attribute, row);
                port_description_t port = {};
                string_t name = {};
                string_t kind = {};
                uint32_t side = 0, placement = 0, direction = 0, capacity = 0;
                bool read = document::read_uint64(&reader, &port.id) && document::read_uint64(&reader, &port.node.id) &&
                            document::read_text(&reader, rows->allocator, &name);
                if (name.data)
                {
                    list_push(&rows->texts, name);
                }
                read = read && _read_enum(&reader, SIDE_WORDS, PYCO_COUNT_OF(SIDE_WORDS), &side) &&
                       _read_enum(&reader, PLACEMENT_WORDS, PYCO_COUNT_OF(PLACEMENT_WORDS), &placement) && document::read_float32(&reader, &port.offset) &&
                       document::read_float32(&reader, &port.written_offset) &&
                       document::read_text(&reader, rows->allocator, &kind);
                if (kind.data)
                {
                    list_push(&rows->texts, kind);
                }
                read = read && _read_enum(&reader, DIRECTION_WORDS, PYCO_COUNT_OF(DIRECTION_WORDS), &direction) &&
                       _read_enum(&reader, CAPACITY_WORDS, PYCO_COUNT_OF(CAPACITY_WORDS), &capacity) && document::read_end(&reader);
                if (!read)
                {
                    return false;
                }
                port.name = name.data;
                port.kind = kind.data && kind.data[0] ? kind.data : nullptr;
                port.side = (side_t)side;
                port.placement = (placement_t)placement;
                port.direction = (direction_t)direction;
                port.capacity = (capacity_t)capacity;
                list_push(&rows->ports, port);
                list_push(&rows->lines[1], _line_of(attribute, row));
            }
            return true;
        }

        static bool _read_joints(_form_rows_t *rows, const document::entry_t &attribute)
        {
            for (uint32_t row = 0; row < document::line_count(attribute); row++)
            {
                document::reader_t reader = _row_reader(rows, attribute, row);
                joint_description_t joint = {};
                if (!document::read_uint64(&reader, &joint.id) || !document::read_float64(&reader, &joint.x) || !document::read_float64(&reader, &joint.y) ||
                    !document::read_uint64(&reader, &joint.frame.id) || !document::read_end(&reader))
                {
                    return false;
                }
                list_push(&rows->joints, joint);
                list_push(&rows->lines[2], _line_of(attribute, row));
            }
            return true;
        }

        static bool _read_wires(_form_rows_t *rows, const document::entry_t &attribute)
        {
            for (uint32_t row = 0; row < document::line_count(attribute); row++)
            {
                document::reader_t reader = _row_reader(rows, attribute, row);
                wire_description_t wire = {};
                uint32_t shape = 0;
                if (!document::read_uint64(&reader, &wire.id) || !document::read_uint64(&reader, &wire.from.id) || !document::read_uint64(&reader, &wire.to.id) ||
                    !_read_enum(&reader, SHAPE_WORDS, PYCO_COUNT_OF(SHAPE_WORDS), &shape) || !document::read_end(&reader))
                {
                    return false;
                }
                wire.shape = (shape_t)shape;
                list_push(&rows->wires, wire);
                list_push(&rows->lines[3], _line_of(attribute, row));
            }
            return true;
        }

        bool _form_read_rows(const document::record_t &record, allocator_t *allocator, _form_rows_t *rows)
        {
            *rows = {};
            rows->record = &record;
            rows->allocator = allocator;
            list_init(&rows->nodes, allocator);
            list_init(&rows->ports, allocator);
            list_init(&rows->joints, allocator);
            list_init(&rows->wires, allocator);
            for (uint32_t kind = 0; kind < 4; kind++)
            {
                list_init(&rows->lines[kind], allocator);
            }
            list_init(&rows->texts, allocator);
            bool read = true;
            bool counted = false;
            for (uint32_t index = 0; read && index < record.entries.length; index++)
            {
                const document::entry_t &entry = *record.entries.data[index];
                if (entry.kind != document::entry_kind_t::attribute)
                {
                    continue;
                }
                if (string_equals(entry.key, string("next")))
                {
                    document::reader_t reader = document::read(entry);
                    reader.path = record.path;
                    read = document::read_uint64(&reader, &rows->next) && document::read_end(&reader);
                    if (read && !rows->next)
                    {
                        read = _refuse(rows, entry.line, "`next` is never 0: the counter mints from 1"); // the door would read it as just past the highest id: the form keeps its counter
                    }
                    counted = read;
                }
                else if (string_equals(entry.key, string("nodes")))
                {
                    read = _read_nodes(rows, entry);
                }
                else if (string_equals(entry.key, string("ports")))
                {
                    read = _read_ports(rows, entry);
                }
                else if (string_equals(entry.key, string("joints")))
                {
                    read = _read_joints(rows, entry);
                }
                else if (string_equals(entry.key, string("wires")))
                {
                    read = _read_wires(rows, entry);
                }
                else
                {
                    char what[128];
                    snprintf(what, sizeof(what), "an unknown key '%.*s'", (int)entry.key.length, entry.key.data);
                    read = _refuse(rows, entry.line, what);
                }
            }
            if (read && !counted)
            {
                read = _refuse(rows, record.line, "no `next`, the counter every id stands under");
            }
            return read;
        }

        graph_records_t _form_records(const _form_rows_t &rows)
        {
            graph_records_t records = {};
            records.next = rows.next;
            records.nodes = rows.nodes.data;
            records.node_count = rows.nodes.length;
            records.ports = rows.ports.data;
            records.port_count = rows.ports.length;
            records.joints = rows.joints.data;
            records.joint_count = rows.joints.length;
            records.wires = rows.wires.data;
            records.wire_count = rows.wires.length;
            return records;
        }

        uint32_t _form_line(const _form_rows_t &rows, const _refusal_at_t &at)
        {
            uint32_t kind = (uint32_t)at.element - 1;
            return kind < 4 && at.index < rows.lines[kind].length ? rows.lines[kind].data[at.index] : rows.record->line;
        }

        void _form_rows_free(_form_rows_t *rows)
        {
            for (uint32_t index = 0; index < rows->texts.length; index++)
            {
                free(rows->allocator, (void *)rows->texts.data[index].data, (size_t)rows->texts.data[index].length + 1);
            }
            list_free(&rows->texts);
            list_free(&rows->nodes);
            list_free(&rows->ports);
            list_free(&rows->joints);
            list_free(&rows->wires);
            for (uint32_t kind = 0; kind < 4; kind++)
            {
                list_free(&rows->lines[kind]);
            }
        }

        bool graph_read(const document::record_t &record, graph_t *graph)
        {
            _form_rows_t rows = {};
            bool read = _form_read_rows(record, graph->allocator ? graph->allocator : allocator_default(), &rows);
            // through the door, which asks every row what a restore asks and touches the caller's graph only
            // where every one stands; a refusal said with the row's line
            if (read)
            {
                _refusal_at_t at = _graph_restore(_form_records(rows), graph);
                if (at.refusal != _refusal_t::none)
                {
                    read = _refuse(&rows, _form_line(rows, at), _refusal_words(at.refusal));
                }
            }
            _form_rows_free(&rows);
            return read;
        }
    } // namespace diagram
} // namespace pyco
