// schema.cpp - what a document may contain: types with fields, built from code or loaded from
// a .pdoc twin; validate() and defaults. A consumer of the DOM: nothing in the format changes.

#include "internal.h"
#include <stdarg.h>

namespace pyco
{
    namespace document
    {
        static const char *const FIELD_KIND_NAMES[] = {"boolean", "int32", "uint32", "int64", "uint64", "float32", "float64", "identifier", "text", "bytes", "vector2", "vector3", "vector4", "quaternion", "color", "matrix4", "reference", "enumeration", "any"};
        static const char *const NAME_RULE_NAMES[] = {"optional", "required", "none"};
        static_assert(PYCO_COUNT_OF(FIELD_KIND_NAMES) == (uint32_t)field_kind_t::any + 1, "FIELD_KIND_NAMES must mirror field_kind_t");
        static_assert(PYCO_COUNT_OF(NAME_RULE_NAMES) == (uint32_t)name_rule_t::none + 1, "NAME_RULE_NAMES must mirror name_rule_t");

        const char *field_kind_name(field_kind_t kind) { return (uint32_t)kind < PYCO_COUNT_OF(FIELD_KIND_NAMES) ? FIELD_KIND_NAMES[(uint32_t)kind] : "?"; }
        const char *name_rule_name(name_rule_t rule) { return (uint32_t)rule < PYCO_COUNT_OF(NAME_RULE_NAMES) ? NAME_RULE_NAMES[(uint32_t)rule] : "?"; }

        // ---- the schema ------------------------------------------------------------------

        static void _schema_ensure(schema_t *schema)
        {
            if (schema->_arena_allocator.allocate)
            {
                return;
            }
            schema->allocator = schema->allocator ? schema->allocator : allocator_default();
            arena_init(&schema->_arena, schema->allocator, ARENA_BLOCK_SIZE);
            schema->_arena_allocator = arena_allocator(&schema->_arena);
            list_init(&schema->types, &schema->_arena_allocator);
        }

        void schema_destroy(schema_t *schema)
        {
            arena_free(&schema->_arena);
            *schema = {};
        }

        void schema_init(allocator_t *allocator, schema_t *schema)
        {
            schema_destroy(schema);
            schema->allocator = allocator;
            _schema_ensure(schema);
        }

        schema_type_t *schema_find_type(const schema_t &schema, string_t name)
        {
            for (uint32_t type_index = 0; type_index < schema.types.length; type_index++)
            {
                if (string_equals(schema.types.data[type_index]->name, name))
                {
                    return schema.types.data[type_index];
                }
            }
            return nullptr;
        }

        schema_field_t *schema_find_field(const schema_type_t &type, string_t key)
        {
            for (const schema_type_t *walk = &type; walk; walk = walk->base)
            {
                for (uint32_t field_index = 0; field_index < walk->fields.length; field_index++)
                {
                    if (string_equals(walk->fields.data[field_index]->key, key))
                    {
                        return walk->fields.data[field_index];
                    }
                }
            }
            return nullptr;
        }

        bool schema_derives(const schema_type_t &type, const schema_type_t &base)
        {
            for (const schema_type_t *walk = &type; walk; walk = walk->base)
            {
                if (walk == &base)
                {
                    return true;
                }
            }
            return false;
        }

        static bool _allows_unknown(const schema_type_t &type)
        {
            for (const schema_type_t *walk = &type; walk; walk = walk->base)
            {
                if (walk->allow_unknown)
                {
                    return true;
                }
            }
            return false;
        }

        schema_type_t *schema_add_type(schema_t *schema, const schema_type_description_t &description)
        {
            _schema_ensure(schema);
            string_t name = string(description.name);
            if (!_is_identifier(name))
            {
                set_error("schema: type name '%s' is not an identifier", description.name ? description.name : "");
                return nullptr;
            }
            if (schema_find_type(*schema, name))
            {
                set_error("schema: type '%s' is already defined", description.name);
                return nullptr;
            }
            schema_type_t *base = nullptr;
            if (description.base)
            {
                base = schema_find_type(*schema, string(description.base));
                if (!base)
                {
                    set_error("schema: type '%s': base '%s' is not defined", description.name, description.base);
                    return nullptr;
                }
            }
            // Every room first - the type, its name, its place in `types` - then the push: a refused one leaves the schema as
            // it was
            schema_type_t *type = allocate_struct<schema_type_t>(&schema->_arena_allocator);
            if (!type || !_copy_string(&schema->_arena_allocator, name, &type->name) || !list_reserve_more(&schema->types, 1))
            {
                set_error("schema: the room for a type was refused ('%.64s'): the schema is as it was", description.name); // the refusal first: a name may be any length
                return nullptr;
            }
            type->base = base;
            type->name_rule = description.name_rule;
            type->allow_unknown = description.allow_unknown;
            list_init(&type->fields, &schema->_arena_allocator);
            type->_schema = schema;
            type->_index = schema->types.length;
            list_push_reserved(&schema->types) = type;
            return type;
        }

        // ---- reading one value of a kind ---------------------------------------------------

        struct _check_t
        {
            const document_t *document; // for references; null when checking a default
            const schema_t *schema;
            bool reference_missing;      // set by a failed reference lookup, so the problem can say so
            failure_t failure;           // validate's reads report here and not to the log: its problems are its report (failure_t)
            list_t<problem_t> *problems; // validate's: where its problems go
            bool refused;                // a problem's room, or a read's, was refused, said once: the validation is not whole and answers false
        };

        // The record named `name` whose type is `base` or derives from it.
        static const record_t *_find_reference(const _check_t &check, string_t base_name, string_t name)
        {
            const schema_type_t *base = schema_find_type(*check.schema, base_name);
            for (uint32_t record_index = 0; record_index < check.document->records.length; record_index++)
            {
                const record_t *record = check.document->records.data[record_index];
                if (!string_equals(record->name, name))
                {
                    continue;
                }
                if (string_equals(record->type, base_name))
                {
                    return record;
                }
                const schema_type_t *type = schema_find_type(*check.schema, record->type);
                if (base && type && schema_derives(*type, *base))
                {
                    return record;
                }
            }
            return nullptr;
        }

        static bool _reference_fail(_check_t *check, reader_t *reader, const schema_field_t &field, string_t name)
        {
            check->reference_missing = true;
            reader->failed = true;
            if (reader->_failure)
            {
                reader->_failure->line = reader->line;
                reader->_failure->column = 0;
                reader->_failure->offset = 0;
                snprintf(reader->_failure->message, sizeof(reader->_failure->message), "'%.*s' refers to %.*s '%.*s', which does not exist", (int)field.key.length, field.key.data,
                         (int)field.reference_type.length, field.reference_type.data, (int)name.length, name.data);
                reader->_failure->cause = failure_cause_t::text;
                return false;
            }
            char position[filesystem::MAXIMUM_PATH + 32];
            if (reader->line)
            {
                snprintf(position, sizeof(position), "%s:%u", reader->path ? reader->path : "document", reader->line);
            }
            else
            {
                snprintf(position, sizeof(position), "%s", reader->path ? reader->path : "document");
            }
            set_error("%s: '%.*s' refers to %.*s '%.*s', which does not exist", position, (int)field.key.length, field.key.data, (int)field.reference_type.length, field.reference_type.data, (int)name.length, name.data);
            return false;
        }

        // Consumes one value of the field's kind; false + error() (the reader's message).
        static bool _read_kind(_check_t *check, reader_t *reader, const schema_field_t &field)
        {
            switch (field.kind)
            {
            case field_kind_t::boolean:
            {
                bool value;
                return read_bool(reader, &value);
            }
            case field_kind_t::int32:
            {
                int32_t value;
                return read_int32(reader, &value);
            }
            case field_kind_t::uint32:
            {
                uint32_t value;
                return read_uint32(reader, &value);
            }
            case field_kind_t::int64:
            {
                int64_t value;
                return read_int64(reader, &value);
            }
            case field_kind_t::uint64:
            {
                uint64_t value;
                return read_uint64(reader, &value);
            }
            case field_kind_t::float32:
            {
                float32_t value;
                return read_float32(reader, &value);
            }
            case field_kind_t::float64:
            {
                float64_t value;
                return read_float64(reader, &value);
            }
            case field_kind_t::identifier:
            {
                string_t value;
                return read_identifier(reader, &value);
            }
            case field_kind_t::text:
            case field_kind_t::bytes: // inline: a base64 string; the rows form is checked by the entry
            {
                string_t value;
                if (!read_text(reader, allocator_temporary(), &value))
                {
                    return false;
                }
                return true;
            }
            case field_kind_t::vector2:
            {
                vector2_t value;
                return read_vector2(reader, &value);
            }
            case field_kind_t::vector3:
            {
                vector3_t value;
                return read_vector3(reader, &value);
            }
            case field_kind_t::vector4:
            {
                vector4_t value;
                return read_vector4(reader, &value);
            }
            case field_kind_t::quaternion:
            {
                quaternion_t value;
                return read_quaternion(reader, &value);
            }
            case field_kind_t::color:
            {
                color_t value;
                return read_color(reader, &value);
            }
            case field_kind_t::matrix4:
            {
                matrix4_t value;
                return read_matrix4(reader, &value);
            }
            case field_kind_t::reference:
            {
                string_t name;
                if (!read_identifier(reader, &name))
                {
                    return false;
                }
                if (check->document && !_find_reference(*check, field.reference_type, name))
                {
                    return _reference_fail(check, reader, field, name);
                }
                return true;
            }
            case field_kind_t::enumeration:
            {
                const char **names = allocate_array<const char *>(allocator_temporary(), field.names.length);
                for (uint32_t name_index = 0; name_index < field.names.length; name_index++)
                {
                    names[name_index] = field.names.data[name_index].data;
                }
                uint32_t value;
                return read_enum(reader, names, field.names.length, &value);
            }
            case field_kind_t::any:
            default:
            {
                switch (peek(reader))
                {
                case token_t::number:
                {
                    float64_t value;
                    return read_float64(reader, &value);
                }
                case token_t::identifier:
                {
                    string_t value;
                    return read_identifier(reader, &value);
                }
                case token_t::string:
                {
                    string_t value;
                    return read_text(reader, allocator_temporary(), &value);
                }
                case token_t::end:
                default:
                    return read_end(reader); // nothing, or a malformed token: the error names it
                }
            }
            }
        }

        // The whole value: one of the kind, or any number when the field is a list (`any` is the whole value by definition).
        static bool _read_value(_check_t *check, reader_t *reader, const schema_field_t &field)
        {
            if (field.list || field.kind == field_kind_t::any)
            {
                while (!at_end(reader))
                {
                    if (!_read_kind(check, reader, field))
                    {
                        return false;
                    }
                }
                return read_end(reader); // at_end() is also true after a malformed token; read_end names it
            }
            return _read_kind(check, reader, field) && read_end(reader);
        }

        schema_field_t *schema_add_field(schema_type_t *type, const schema_field_description_t &description)
        {
            schema_t *schema = type->_schema;
            string_t key = string(description.key);
            if (!_is_identifier(key))
            {
                set_error("schema: type '%.*s': field key '%s' is not an identifier", (int)type->name.length, type->name.data, description.key ? description.key : "");
                return nullptr;
            }
            if (schema_find_field(*type, key))
            {
                set_error("schema: type '%.*s': field '%s' is already defined (on the type or a base)", (int)type->name.length, type->name.data, description.key);
                return nullptr;
            }
            if (description.kind == field_kind_t::reference && (!description.reference_type || !_is_identifier(string(description.reference_type))))
            {
                set_error("schema: type '%.*s', field '%s': a reference needs the record type it refers to", (int)type->name.length, type->name.data, description.key);
                return nullptr;
            }
            if (description.kind == field_kind_t::enumeration && (description.name_count == 0 || !description.names))
            {
                set_error("schema: type '%.*s', field '%s': an enumeration needs its names", (int)type->name.length, type->name.data, description.key);
                return nullptr;
            }
            if (description.kind == field_kind_t::bytes && description.list)
            {
                set_error("schema: type '%.*s', field '%s': bytes cannot be a list", (int)type->name.length, type->name.data, description.key);
                return nullptr;
            }
            for (uint32_t name_index = 0; name_index < description.name_count; name_index++)
            {
                if (!description.names[name_index] || !_is_identifier(string(description.names[name_index])))
                {
                    set_error("schema: type '%.*s', field '%s': enumeration name '%s' is not an identifier", (int)type->name.length, type->name.data, description.key, description.names[name_index] ? description.names[name_index] : "");
                    return nullptr;
                }
            }
            // Every room first, then the push: a refused one leaves the type as it was, what it had made the arena's
            schema_field_t *field = allocate_struct<schema_field_t>(&schema->_arena_allocator);
            bool had = field && _copy_string(&schema->_arena_allocator, key, &field->key) && list_reserve_more(&type->fields, 1);
            if (had)
            {
                list_init(&field->names, &schema->_arena_allocator);
                had = list_reserve(&field->names, description.name_count);
            }
            if (had && description.reference_type)
            {
                had = _copy_string(&schema->_arena_allocator, string(description.reference_type), &field->reference_type);
            }
            for (uint32_t name_index = 0; had && name_index < description.name_count; name_index++)
            {
                string_t copied = {};
                had = _copy_string(&schema->_arena_allocator, string(description.names[name_index]), &copied);
                if (had)
                {
                    list_push_reserved(&field->names) = copied;
                }
            }
            if (had && description.default_value)
            {
                had = _copy_string(&schema->_arena_allocator, string(description.default_value), &field->default_value);
            }
            if (!had)
            {
                set_error("schema: the room for a field was refused (type '%.*s', field '%.64s'): the type is as it was", (int)minimum(type->name.length, 64u), type->name.data, description.key);
                return nullptr;
            }
            field->kind = description.kind;
            field->optional = description.optional;
            field->list = description.list;
            field->repeated = description.repeated;
            field->type = type;
            if (description.default_value)
            {
                field->has_default = true;
                reader_t reader = {};
                reader.cursor = field->default_value.data;
                reader.end = field->default_value.data + field->default_value.length;
                reader.key = field->key;
                reader.path = "schema";
                _check_t check = {nullptr, schema, false};
                reader._failure = &check.failure; // the read's words alone, into the one message this failure makes
                if (!_read_value(&check, &reader, *field))
                {
                    set_error("schema: type '%.*s', field '%s': the default does not read as %s%s: %s", (int)type->name.length, type->name.data, description.key, description.list ? "a list of " : "", field_kind_name(description.kind), check.failure.message);
                    return nullptr; // the node stays in the arena; the schema is not changed
                }
            }
            field->_index = type->fields.length;
            list_push_reserved(&type->fields) = field;
            return field;
        }

        // ---- validate --------------------------------------------------------------------

        // **A problem whole or none**: its room and its words first, then the push. A refused one is the
        // validation's, said once - never a problem lost, which would read as a document with one fewer, perhaps none.
        static void _problem_refused(_check_t *check)
        {
            if (!check->refused)
            {
                check->refused = true;
                set_error("schema: a room the validation needed was refused (a problem's or a read's): it is not whole");
            }
        }

        static void _problem_push(_check_t *check, problem_kind_t kind, const record_t *record, const entry_t *entry, const schema_field_t *field, char *message)
        {
            problem_t &problem = list_push_reserved(check->problems);
            problem.kind = kind;
            problem.record = record;
            problem.entry = entry;
            problem.field = field;
            problem.line = entry ? entry->line : (record ? record->line : 0);
            problem.message = message;
        }

        static void _record_position(char *buffer, size_t size, const document_t &document, const record_t *record, uint32_t line)
        {
            const char *path = document.path ? document.path : "document";
            int written = line ? snprintf(buffer, size, "%s:%u: ", path, line) : snprintf(buffer, size, "%s: ", path);
            if (record && written > 0 && (size_t)written < size)
            {
                if (record->name.length)
                {
                    snprintf(buffer + written, size - (size_t)written, "%.*s %.*s: ", (int)record->type.length, record->type.data, (int)record->name.length, record->name.data);
                }
                else
                {
                    snprintf(buffer + written, size - (size_t)written, "%.*s: ", (int)record->type.length, record->type.data);
                }
            }
        }

        // **A problem's message is its words alone**, made at their length on the problems' own allocator:
        // the place is the problem's - its record, line and column - and problem_format() puts it in front. A message
        // that carried its path first was cut by a long one before its words began.
        static void _problem_message(_check_t *check, problem_kind_t kind, const record_t *record, const entry_t *entry, const schema_field_t *field, const char *format, ...) PYCO_PRINTF_LIKE(6, 7);
        static void _problem_message(_check_t *check, problem_kind_t kind, const record_t *record, const entry_t *entry, const schema_field_t *field, const char *format, ...)
        {
            if (!list_reserve_more(check->problems, 1))
            {
                _problem_refused(check);
                return;
            }
            va_list arguments;
            va_start(arguments, format);
            char *message = string_format_variadic(check->problems->allocator, format, arguments);
            va_end(arguments);
            if (!message)
            {
                _problem_refused(check);
                return;
            }
            _problem_push(check, kind, record, entry, field, message);
        }

        // A read failed and said so into the check's record rather than to the log: its words are the key and what went
        // wrong, and its place is the line and the column the read stopped at - a list's row, perhaps, not the key's. A read
        // refused its room is no bad value: the check refused, as its own rooms are.
        static void _problem_reader(_check_t *check, problem_kind_t kind, const record_t *record, const entry_t *entry, const schema_field_t *field, const failure_t &failure)
        {
            if (failure.cause == failure_cause_t::refused)
            {
                _problem_refused(check);
                return;
            }
            char *message = list_reserve_more(check->problems, 1) ? string_duplicate(check->problems->allocator, failure.message) : nullptr;
            if (!message)
            {
                _problem_refused(check);
                return;
            }
            _problem_push(check, kind, record, entry, field, message);
            if (failure.line)
            {
                check->problems->data[check->problems->length - 1].line = failure.line;
                check->problems->data[check->problems->length - 1].column = failure.column;
            }
        }

        uint32_t _edit_distance(string_t first, string_t second) // Levenshtein, for "did you mean"; ui/theme.cpp asks it about a theme file's group names
        {
            constexpr uint32_t LIMIT = 64;
            if (first.length > LIMIT || second.length > LIMIT)
            {
                return LIMIT;
            }
            uint32_t previous[LIMIT + 1];
            uint32_t current[LIMIT + 1];
            for (uint32_t column = 0; column <= second.length; column++)
            {
                previous[column] = column;
            }
            for (uint32_t row = 1; row <= first.length; row++)
            {
                current[0] = row;
                for (uint32_t column = 1; column <= second.length; column++)
                {
                    uint32_t substitution = previous[column - 1] + (first.data[row - 1] == second.data[column - 1] ? 0 : 1);
                    uint32_t deletion = previous[column] + 1;
                    uint32_t insertion = current[column - 1] + 1;
                    current[column] = minimum(substitution, minimum(deletion, insertion));
                }
                memcpy(previous, current, sizeof(uint32_t) * (second.length + 1));
            }
            return previous[second.length];
        }

        static const schema_field_t *_nearest_field(const schema_type_t &type, string_t key)
        {
            const schema_field_t *best = nullptr;
            uint32_t best_distance = 3; // at most two edits away
            for (const schema_type_t *walk = &type; walk; walk = walk->base)
            {
                for (uint32_t field_index = 0; field_index < walk->fields.length; field_index++)
                {
                    const schema_field_t *field = walk->fields.data[field_index];
                    uint32_t distance = _edit_distance(key, field->key);
                    if (distance < best_distance)
                    {
                        best_distance = distance;
                        best = field;
                    }
                }
            }
            return best;
        }

        static void _validate_entry(_check_t *check, const record_t &record, const schema_field_t &field, const entry_t &entry)
        {
            if (field.kind == field_kind_t::bytes && entry.rows.length)
            {
                uint8_t *data = nullptr;
                size_t size = 0;
                if (!_read_bytes(*find(record, entry.key), record.path, allocator_temporary(), &data, &size, &check->failure)) // the first of the key, as read_bytes(record, key) reads
                {
                    _problem_reader(check, problem_kind_t::bad_value, &record, &entry, &field, check->failure);
                }
                return;
            }
            reader_t reader = read(entry);
            reader.path = record.path;
            reader._failure = &check->failure;
            check->reference_missing = false;
            if (!_read_value(check, &reader, field))
            {
                _problem_reader(check, check->reference_missing ? problem_kind_t::bad_reference : problem_kind_t::bad_value, &record, &entry, &field, check->failure);
            }
        }

        bool validate(const document_t &document, const schema_t &schema, list_t<problem_t> *problems)
        {
            uint32_t before = problems->length;
            _check_t check = {&document, &schema, false};
            check.problems = problems;
            for (uint32_t record_index = 0; record_index < document.records.length; record_index++)
            {
                const record_t &record = *document.records.data[record_index];
                const schema_type_t *type = schema_find_type(schema, record.type);
                if (!type)
                {
                    if (!schema.allow_unknown_types)
                    {
                        _problem_message(&check, problem_kind_t::unknown_type, &record, nullptr, nullptr, "unknown record type '%.*s'", (int)record.type.length, record.type.data);
                    }
                    continue;
                }
                if (type->name_rule == name_rule_t::required && record.name.length == 0)
                {
                    _problem_message(&check, problem_kind_t::name_rule, &record, nullptr, nullptr, "needs a name");
                }
                else if (type->name_rule == name_rule_t::none && record.name.length)
                {
                    _problem_message(&check, problem_kind_t::name_rule, &record, nullptr, nullptr, "does not take a name");
                }
                bool allow_unknown = _allows_unknown(*type);
                for (uint32_t entry_index = 0; entry_index < record.entries.length; entry_index++)
                {
                    const entry_t &entry = *record.entries.data[entry_index];
                    if (entry.kind != entry_kind_t::attribute)
                    {
                        continue;
                    }
                    const schema_field_t *field = schema_find_field(*type, entry.key);
                    if (!field)
                    {
                        if (!allow_unknown)
                        {
                            const schema_field_t *nearest = _nearest_field(*type, entry.key);
                            if (nearest)
                            {
                                _problem_message(&check, problem_kind_t::unknown_key, &record, &entry, nearest, "unknown key '%.*s' (did you mean '%.*s'?)", (int)entry.key.length, entry.key.data, (int)nearest->key.length, nearest->key.data);
                            }
                            else
                            {
                                _problem_message(&check, problem_kind_t::unknown_key, &record, &entry, nullptr, "unknown key '%.*s'", (int)entry.key.length, entry.key.data);
                            }
                        }
                        continue;
                    }
                    if (!field->repeated && find(record, entry.key) != &entry)
                    {
                        _problem_message(&check, problem_kind_t::repeated_key, &record, &entry, field, "'%.*s' appears more than once", (int)entry.key.length, entry.key.data);
                        continue;
                    }
                    _validate_entry(&check, record, *field, entry);
                }
                for (const schema_type_t *walk = type; walk; walk = walk->base)
                {
                    for (uint32_t field_index = 0; field_index < walk->fields.length; field_index++)
                    {
                        const schema_field_t &field = *walk->fields.data[field_index];
                        if (!field.optional && !field.has_default && !has(record, field.key))
                        {
                            _problem_message(&check, problem_kind_t::missing_field, &record, nullptr, &field, "missing '%.*s'", (int)field.key.length, field.key.data);
                        }
                    }
                }
            }
            return problems->length == before && !check.refused;
        }

        int problem_format(const problem_t &problem, char *buffer, size_t size)
        {
            const char *path = problem.record && problem.record->path ? problem.record->path : "document";
            const char *words = problem.message ? problem.message : "";
            char place[32] = {};
            if (problem.line && problem.column)
            {
                snprintf(place, sizeof(place), ":%u:%u", problem.line, problem.column);
            }
            else if (problem.line)
            {
                snprintf(place, sizeof(place), ":%u", problem.line);
            }
            if (!problem.record)
            {
                return snprintf(buffer, size, "%s%s: %s", path, place, words);
            }
            const record_t &record = *problem.record;
            if (record.name.length)
            {
                return snprintf(buffer, size, "%s%s: %.*s %.*s: %s", path, place, (int)record.type.length, record.type.data, (int)record.name.length, record.name.data, words);
            }
            return snprintf(buffer, size, "%s%s: %.*s: %s", path, place, (int)record.type.length, record.type.data, words);
        }

        void free_problems(allocator_t *allocator, list_t<problem_t> *problems)
        {
            PYCO_ASSERT(problems);
            for (uint32_t index = 0; index < problems->length; index++)
            {
                const char *message = problems->data[index].message;
                if (message)
                {
                    pyco::free(allocator, (void *)message, strlen(message) + 1);
                }
            }
            list_free(problems);
        }

        bool rename(record_t *record, entry_t *entry, string_t key)
        {
            PYCO_ASSERT(entry->_index < record->entries.length && record->entries.data[entry->_index] == entry);
            PYCO_ASSERT(_is_identifier(key));
            string_t copied = {};
            if (!_copy_string(record->_allocator, key, &copied))
            {
                set_error("document: the room to rename was refused ('%.*s'): it is as it was", (int)minimum(entry->key.length, 64u), entry->key.data);
                return false;
            }
            entry->key = copied;
            entry->source = {};
            return true;
        }

        reader_t read(const schema_t &schema, const record_t &record, string_t key)
        {
            reader_t reader = read(record, key);
            if (!reader.missing)
            {
                return reader;
            }
            const schema_type_t *type = schema_find_type(schema, record.type);
            const schema_field_t *field = type ? schema_find_field(*type, key) : nullptr;
            if (!field || !field->has_default)
            {
                return reader; // failed + missing
            }
            reader = {};
            reader.cursor = field->default_value.data;
            reader.end = field->default_value.data + field->default_value.length;
            reader.key = field->key;
            reader.path = record.path;
            reader.line = record.line;
            reader.missing = true;
            return reader;
        }

        // ---- the .pdoc twin ---------------------------------------------------------------

        // The schema of schema files, built with the API: a typo in a schema file is a validate() problem.
        static bool _meta_schema(allocator_t *allocator, schema_t *meta)
        {
            schema_init(allocator, meta);
            schema_type_t *schema_type = schema_add_type(meta, {.name = "schema", .name_rule = name_rule_t::none});
            schema_type_t *type_type = schema_add_type(meta, {.name = "type", .name_rule = name_rule_t::required});
            schema_type_t *field_type = schema_add_type(meta, {.name = "field", .name_rule = name_rule_t::required});
            bool ok = schema_type && type_type && field_type;
            ok = ok && schema_add_field(schema_type, {.key = "allow_unknown_types", .kind = field_kind_t::boolean, .optional = true});
            ok = ok && schema_add_field(type_type, {.key = "base", .kind = field_kind_t::identifier, .optional = true});
            ok = ok && schema_add_field(type_type, {.key = "name", .kind = field_kind_t::enumeration, .optional = true, .names = NAME_RULE_NAMES, .name_count = PYCO_COUNT_OF(NAME_RULE_NAMES)});
            ok = ok && schema_add_field(type_type, {.key = "allow_unknown", .kind = field_kind_t::boolean, .optional = true});
            ok = ok && schema_add_field(field_type, {.key = "type", .kind = field_kind_t::identifier});
            ok = ok && schema_add_field(field_type, {.key = "kind", .kind = field_kind_t::enumeration, .names = FIELD_KIND_NAMES, .name_count = PYCO_COUNT_OF(FIELD_KIND_NAMES)});
            ok = ok && schema_add_field(field_type, {.key = "default", .kind = field_kind_t::any, .optional = true});
            ok = ok && schema_add_field(field_type, {.key = "optional", .kind = field_kind_t::boolean, .optional = true});
            ok = ok && schema_add_field(field_type, {.key = "list", .kind = field_kind_t::boolean, .optional = true});
            ok = ok && schema_add_field(field_type, {.key = "repeated", .kind = field_kind_t::boolean, .optional = true});
            ok = ok && schema_add_field(field_type, {.key = "reference", .kind = field_kind_t::identifier, .optional = true});
            ok = ok && schema_add_field(field_type, {.key = "names", .kind = field_kind_t::identifier, .optional = true, .list = true});
            PYCO_ASSERT(ok);
            return ok;
        }

        static bool _schema_fail(const document_t &document, const record_t &record, const char *format, ...) PYCO_PRINTF_LIKE(3, 4);
        static bool _schema_fail(const document_t &document, const record_t &record, const char *format, ...)
        {
            char position[filesystem::MAXIMUM_PATH + 96];
            _record_position(position, sizeof(position), document, &record, record.line);
            char text[LOG_BUFFER_SIZE]; // the words, bounded as error() is
            va_list arguments;
            va_start(arguments, format);
            vsnprintf(text, sizeof(text), format, arguments);
            va_end(arguments);
            set_error("%s%s", position, text);
            return false;
        }

        static bool _schema_from_document(schema_t *schema, const document_t &document)
        {
            schema_t meta = {};
            _meta_schema(schema->allocator, &meta);
            list_t<problem_t> problems = {};
            list_init(&problems, schema->allocator);
            bool ok = validate(document, meta, &problems);
            if (!ok)
            {
                char text[LOG_BUFFER_SIZE];
                problem_format(problems.data[0], text, sizeof(text));
                set_error("%s", text);
            }
            free_problems(schema->allocator, &problems);
            schema_destroy(&meta);
            if (!ok)
            {
                return false;
            }
            for (record_t *flags = find_next((document_t *)&document, string("schema"), nullptr); flags; flags = find_next((document_t *)&document, string("schema"), flags))
            {
                read_bool(*flags, string("allow_unknown_types"), &schema->allow_unknown_types);
            }
            // types first, bases once every type exists, fields last: order in the file does not matter
            for (record_t *record = find_next((document_t *)&document, string("type"), nullptr); record; record = find_next((document_t *)&document, string("type"), record))
            {
                schema_type_description_t description = {};
                description.name = record->name.data;
                uint32_t rule = 0;
                read_enum(*record, string("name"), NAME_RULE_NAMES, PYCO_COUNT_OF(NAME_RULE_NAMES), &rule);
                description.name_rule = (name_rule_t)rule;
                read_bool(*record, string("allow_unknown"), &description.allow_unknown);
                if (!schema_add_type(schema, description))
                {
                    return _schema_fail(document, *record, "%s", error()); // formatted into its own words before set_error writes
                }
            }
            for (record_t *record = find_next((document_t *)&document, string("type"), nullptr); record; record = find_next((document_t *)&document, string("type"), record))
            {
                string_t base_name;
                if (!read_identifier(*record, string("base"), &base_name))
                {
                    continue;
                }
                schema_type_t *type = schema_find_type(*schema, record->name);
                schema_type_t *base = schema_find_type(*schema, base_name);
                if (!base)
                {
                    return _schema_fail(document, *record, "base '%.*s' is not defined", (int)base_name.length, base_name.data);
                }
                if (schema_derives(*base, *type))
                {
                    return _schema_fail(document, *record, "base '%.*s' would make a cycle", (int)base_name.length, base_name.data);
                }
                type->base = base;
            }
            for (record_t *record = find_next((document_t *)&document, string("field"), nullptr); record; record = find_next((document_t *)&document, string("field"), record))
            {
                string_t type_name;
                read_identifier(*record, string("type"), &type_name);
                schema_type_t *type = schema_find_type(*schema, type_name);
                if (!type)
                {
                    return _schema_fail(document, *record, "type '%.*s' is not defined", (int)type_name.length, type_name.data);
                }
                schema_field_description_t description = {};
                description.key = record->name.data;
                uint32_t kind = 0;
                read_enum(*record, string("kind"), FIELD_KIND_NAMES, PYCO_COUNT_OF(FIELD_KIND_NAMES), &kind);
                description.kind = (field_kind_t)kind;
                const entry_t *default_entry = find(*record, string("default"));
                if (default_entry)
                {
                    if (default_entry->rows.length)
                    {
                        return _schema_fail(document, *record, "a default must be inline");
                    }
                    description.default_value = default_entry->value.length ? default_entry->value.data : "";
                }
                read_bool(*record, string("optional"), &description.optional);
                read_bool(*record, string("list"), &description.list);
                read_bool(*record, string("repeated"), &description.repeated);
                string_t reference_type = {};
                if (read_identifier(*record, string("reference"), &reference_type))
                {
                    string_t copied = {};
                    if (!_copy_string(allocator_temporary(), reference_type, &copied)) // a span into the document: 0-terminate it
                    {
                        return _schema_fail(document, *record, "the room to read it was refused");
                    }
                    description.reference_type = copied.data;
                }
                const entry_t *names_entry = find(*record, string("names"));
                list_t<const char *> names = {};
                list_init(&names, allocator_temporary());
                if (names_entry)
                {
                    reader_t reader = read(*names_entry);
                    while (!at_end(&reader))
                    {
                        string_t name;
                        if (!read_identifier(&reader, &name))
                        {
                            break;
                        }
                        string_t copied = {};
                        if (!_copy_string(allocator_temporary(), name, &copied) || !list_push(&names, copied.data))
                        {
                            return _schema_fail(document, *record, "the room to read it was refused");
                        }
                    }
                    description.names = names.data;
                    description.name_count = names.length;
                }
                if (description.default_value) // a span into the document: 0-terminate it
                {
                    string_t copied = {};
                    if (!_copy_string(allocator_temporary(), string_t{description.default_value, default_entry->value.length}, &copied))
                    {
                        return _schema_fail(document, *record, "the room to read it was refused");
                    }
                    description.default_value = copied.data;
                }
                if (!schema_add_field(type, description))
                {
                    return _schema_fail(document, *record, "%s", error()); // formatted into its own words before set_error writes
                }
            }
            return true;
        }

        bool schema_parse(allocator_t *allocator, const char *text, size_t length, schema_t *schema, const char *path)
        {
            schema_init(allocator, schema);
            document_t document = {};
            if (!parse(allocator, text, length, &document, path))
            {
                schema_destroy(schema);
                return false;
            }
            bool ok = _schema_from_document(schema, document);
            destroy(&document);
            if (!ok)
            {
                schema_destroy(schema);
            }
            return ok;
        }

        bool schema_load(allocator_t *allocator, const char *path, schema_t *schema)
        {
            schema_init(allocator, schema);
            document_t document = {};
            if (!load(allocator, path, &document))
            {
                schema_destroy(schema);
                return false;
            }
            bool ok = _schema_from_document(schema, document);
            destroy(&document);
            if (!ok)
            {
                schema_destroy(schema);
            }
            return ok;
        }

        // The schema as a document's records - whole, or false on a refused room, said by the door that refused it; the
        // caller then lets the document go, so nothing half-made is written.
        static bool _emit_schema(document_t *document, const schema_t &schema)
        {
            if (schema.allow_unknown_types)
            {
                record_t *flags = add(document, string("schema"), string(""));
                if (!flags || !write_bool(flags, string("allow_unknown_types"), true) || !add_blank(flags))
                {
                    return false;
                }
            }
            for (uint32_t type_index = 0; type_index < schema.types.length; type_index++)
            {
                const schema_type_t &type = *schema.types.data[type_index];
                record_t *record = add(document, string("type"), type.name);
                if (!record || (type.base && !write_identifier(record, string("base"), type.base->name)) ||
                    (type.name_rule != name_rule_t::optional && !write_identifier(record, string("name"), string(name_rule_name(type.name_rule)))) ||
                    (type.allow_unknown && !write_bool(record, string("allow_unknown"), true)))
                {
                    return false;
                }
                for (uint32_t field_index = 0; field_index < type.fields.length; field_index++)
                {
                    const schema_field_t &field = *type.fields.data[field_index];
                    record_t *field_record = add(document, string("field"), field.key);
                    if (!field_record || !write_identifier(field_record, string("type"), type.name) || !write_identifier(field_record, string("kind"), string(field_kind_name(field.kind))))
                    {
                        return false;
                    }
                    if (field.has_default)
                    {
                        writer_t writer = write(field_record, string("default"));
                        if (!write_end(&writer) || !_copy_string(field_record->_allocator, field.default_value, &writer.entry->value)) // value text as given
                        {
                            return false;
                        }
                    }
                    if ((field.optional && !write_bool(field_record, string("optional"), true)) || (field.list && !write_bool(field_record, string("list"), true)) ||
                        (field.repeated && !write_bool(field_record, string("repeated"), true)) || (field.reference_type.length && !write_identifier(field_record, string("reference"), field.reference_type)))
                    {
                        return false;
                    }
                    if (field.names.length)
                    {
                        writer_t writer = write(field_record, string("names"));
                        for (uint32_t name_index = 0; name_index < field.names.length; name_index++)
                        {
                            write_identifier(&writer, field.names.data[name_index]);
                        }
                        if (!write_end(&writer))
                        {
                            return false;
                        }
                    }
                    record = field_record;
                }
                if (type_index + 1 < schema.types.length && !add_blank(record))
                {
                    return false;
                }
            }
            return true;
        }

        char *schema_write(allocator_t *allocator, const schema_t &schema)
        {
            document_t document = {};
            init(allocator, &document);
            char *text = _emit_schema(&document, schema) ? write(allocator, document) : nullptr; // refused: null, said
            destroy(&document);
            return text;
        }

        bool schema_save(const schema_t &schema, const char *path)
        {
            document_t document = {};
            init(schema.allocator, &document);
            bool ok = _emit_schema(&document, schema) && save(document, path); // refused: false, said, the file as it was
            destroy(&document);
            return ok;
        }

    } // namespace document
} // namespace pyco
