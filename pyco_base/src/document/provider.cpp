// provider.cpp - the `.pdoc` language provider.
//
// The `document` half of `text::language_provider_t`: what the format and a schema know about a
// file a person is editing, offered to `ui::code_editor` through the seam every language uses.
//
// It is **synchronous**, and that is not a shortcut: a `.pdoc` a person edits by hand is a few
// kilobytes and parses in microseconds, so the answer is published inside `analyse` and reports
// the version it was handed - which is the case the seam is cheapest in, because the editor then
// places every answer against the buffer itself with nothing to map.
//
// What it answers: the parse errors the format itself reports, the problems a schema finds
// (an unknown key, a value that does not read as its kind, a reference to a record that is not
// there, a required field that is absent), and one fold range per record. `hover`, `completions`,
// `definition` and `signature` are null and the seam says so honestly -
// the editor offers only what is answered.

#include "internal.h"

namespace pyco
{
    namespace document
    {
        // ---- what is kept per document ----------------------------------------------------

        // One editor document the provider has been asked about. The two published lists and
        // every string in them live in the entry's own arena, which is reset whole at each
        // analysis: a publish is one replacement, never a list being edited under a reader.
        struct _provider_document_t
        {
            uint64_t identity;
            uint64_t version;
            arena_t arena;
            list_t<pyco::text::diagnostic_t> diagnostics;
            list_t<pyco::text::fold_range_t> folds;
            // The parse itself is kept, not just what came out of it: `hover` and `completions`
            // are questions about a *place*, and the only thing that knows what record a line is
            // inside is the document that was parsed from it. The text is kept beside it for the
            // same reason - the request's copy is the provider's to free at the end of `analyse`,
            // and these answers outlive that.
            document_t parsed;
            bool parsed_ok;
            string_t text;
            list_t<uint32_t> line_starts;
        };

        struct _provider_state_t
        {
            allocator_t *allocator;
            const schema_t *schema;
            list_t<_provider_document_t *> documents;
        };

        static _provider_document_t *_document_for(_provider_state_t *state, uint64_t identity, bool make)
        {
            for (uint32_t index = 0; index < state->documents.length; index++)
            {
                if (state->documents.data[index]->identity == identity)
                {
                    return state->documents.data[index];
                }
            }
            if (!make)
            {
                return nullptr;
            }
            // Refused, and said: the document has no entry, and `_analyse` answers false - the editor
            // sends the version again. Before, the entry was written through unasked.
            _provider_document_t *entry = allocate_struct<_provider_document_t>(state->allocator);
            if (!entry)
            {
                set_error("document provider: the room for a document was refused");
                return nullptr;
            }
            entry->identity = identity;
            arena_init(&entry->arena, state->allocator, 16 * 1024);
            list_init(&entry->diagnostics, state->allocator, 16);
            list_init(&entry->folds, state->allocator, 16);
            list_init(&entry->line_starts, state->allocator, 64);
            if (!list_push(&state->documents, entry))
            {
                set_error("document provider: the room for a document was refused");
                list_free(&entry->diagnostics);
                list_free(&entry->folds);
                list_free(&entry->line_starts);
                arena_free(&entry->arena);
                free(state->allocator, entry, sizeof(_provider_document_t));
                return nullptr;
            }
            return entry;
        }

        // ---- the text as lines ----------------------------------------------------------------

        // The format reports lines, and the seam speaks bytes: the line starts of
        // the text being analysed - built once, by `text::line_starts` - are what turns "line 14"
        // into the bytes that are on it, and what a question's byte is turned back into a line by.
        static string_t _entry_line(const _provider_document_t &entry, uint32_t line)
        {
            if (line >= entry.line_starts.length)
            {
                return {};
            }
            uint32_t begin = entry.line_starts.data[line];
            uint32_t end = line + 1 < entry.line_starts.length ? entry.line_starts.data[line + 1] : entry.text.length;
            while (end > begin && (entry.text.data[end - 1] == '\n' || entry.text.data[end - 1] == '\r'))
            {
                end--;
            }
            return {entry.text.data + begin, end - begin};
        }

        // The bytes a problem on this line points at: the key when the problem names an entry and
        // that key is on the line, else everything on the line but its indentation. A squiggle
        // under a whole line of leading spaces says nothing; one under the key says which key.
        static void _span_on(const _provider_document_t &entry, uint32_t line, string_t key, uint32_t *begin_out, uint32_t *end_out)
        {
            string_t text = _entry_line(entry, line);
            uint32_t first = 0;
            while (first < text.length && (text.data[first] == ' ' || text.data[first] == '\t'))
            {
                first++;
            }
            uint32_t begin = first;
            uint32_t end = maximum(text.length, first + 1);
            if (key.length && key.length <= text.length)
            {
                for (uint32_t at = first; at + key.length <= text.length; at++)
                {
                    if (string_equals(string_t{text.data + at, key.length}, key))
                    {
                        begin = at;
                        end = at + key.length;
                        break;
                    }
                }
            }
            uint32_t start = line < entry.line_starts.length ? entry.line_starts.data[line] : entry.text.length;
            *begin_out = start + begin;
            *end_out = minimum(start + end, entry.text.length); // an empty line's one byte is its line break; at the text's end, a point the editor widens
        }

        static string_t _keep(arena_t *arena, const char *text)
        {
            if (!text || !text[0])
            {
                return {};
            }
            uint32_t length = (uint32_t)strlen(text);
            char *copy = (char *)arena_allocate(arena, (size_t)length + 1, 1);
            memcpy(copy, text, (size_t)length + 1);
            return {copy, length};
        }

        // The schema's own name for a problem, as the diagnostic's `code`: what a problems panel
        // groups by and what a test asserts on, rather than the wording of a message.
        static const char *_problem_code(problem_kind_t kind)
        {
            switch (kind)
            {
            case problem_kind_t::unknown_type:
                return "unknown_type";
            case problem_kind_t::name_rule:
                return "name_rule";
            case problem_kind_t::unknown_key:
                return "unknown_key";
            case problem_kind_t::repeated_key:
                return "repeated_key";
            case problem_kind_t::bad_value:
                return "bad_value";
            case problem_kind_t::bad_reference:
                return "bad_reference";
            case problem_kind_t::missing_field:
                return "missing_field";
            default:
                return "";
            }
        }

        // ---- the analysis --------------------------------------------------------------------

        // Synchronous: every answer is published here, so it answers true once it has an entry to publish into, and
        // false, the request freed, when that entry's room is refused.
        static bool _analyse(void *user_data, const pyco::text::analysis_request_t &request)
        {
            _provider_state_t *state = (_provider_state_t *)user_data;
            pyco::text::analysis_request_t taken = request;
            _provider_document_t *entry = _document_for(state, taken.document, true);
            if (!entry)
            {
                pyco::text::free_analysis_request(&taken); // refused, and said by _document_for
                return false;
            }
            // The previous parse points into the previous arena, so it goes first: destroy, then
            // reset, then copy the text, then parse from the copy.
            if (entry->parsed_ok)
            {
                destroy(&entry->parsed);
                entry->parsed_ok = false;
            }
            arena_reset(&entry->arena);
            list_clear(&entry->diagnostics);
            list_clear(&entry->folds);
            list_clear(&entry->line_starts);
            entry->text = {};
            char *copy = taken.text.length ? (char *)arena_allocate(&entry->arena, (size_t)taken.text.length + 1, 1) : nullptr;
            if (copy)
            {
                memcpy(copy, taken.text.data, taken.text.length);
                copy[taken.text.length] = 0;
                entry->text = {copy, taken.text.length};
            }
            else if (taken.text.length)
            {
                set_error("document provider: the room to analyse %u bytes was refused", taken.text.length);
            }
            if ((taken.text.length && !copy) || !pyco::text::line_starts(entry->text, &entry->line_starts))
            {
                // Refused, and said: this version's analysis is an empty one - no diagnostic and no
                // fold - and the next edit asks again.
                entry->text = {};
                list_clear(&entry->line_starts);
                entry->version = taken.version;
                pyco::text::free_analysis_request(&taken);
                return true;
            }
            allocator_t *scratch = allocator_temporary();

            // A text being typed is wrong most of the time, and that is this analysis's answer and
            // no failure of the program: the parse hands its failure here, in numbers, and says
            // nothing to the log (failure_t). The two numbers are 1-based and the column is a
            // byte, which is exactly what a diagnostic wants.
            document_t &parsed = entry->parsed;
            failure_t failure;
            if (!parse(state->allocator, entry->text.data, entry->text.length, &parsed, "document", &failure))
            {
                pyco::text::diagnostic_t diagnostic = {};
                diagnostic.severity = pyco::text::severity_t::error;
                if (failure.line)
                {
                    _span_on(*entry, failure.line - 1, {}, &diagnostic.begin, &diagnostic.end);
                    if (failure.column)
                    {
                        diagnostic.begin = pyco::text::offset_at(entry->text, entry->line_starts, {failure.line - 1, failure.column - 1});
                    }
                    diagnostic.end = maximum(diagnostic.end, diagnostic.begin + 1);
                }
                diagnostic.message = _keep(&entry->arena, failure.message);
                list_push(&entry->diagnostics, diagnostic);
                entry->version = taken.version;
                pyco::text::free_analysis_request(&taken);
                return true;
            }

            // One fold per record: from its header line to the last line it holds. That is what a
            // `.pdoc` has to fold - a record is the format's only block - and it is exact, because
            // every node carries the line it was read from.
            for (uint32_t index = 0; index < parsed.records.length; index++)
            {
                const record_t &record = *parsed.records.data[index];
                uint32_t last = record.line;
                for (uint32_t entry_index = 0; entry_index < record.entries.length; entry_index++)
                {
                    const entry_t &attribute = *record.entries.data[entry_index];
                    if (attribute.kind == entry_kind_t::blank)
                    {
                        continue; // a trailing blank line belongs to the gap, not to the record
                    }
                    last = maximum(last, attribute.line + attribute.rows.length);
                }
                if (record.line && last > record.line)
                {
                    // Its header line's start to its last line's end, in bytes of this text.
                    uint32_t begin = pyco::text::offset_at(entry->text, entry->line_starts, {record.line - 1, 0});
                    uint32_t end = last < entry->line_starts.length ? entry->line_starts.data[last] : entry->text.length;
                    list_push(&entry->folds, pyco::text::fold_range_t{begin, end});
                }
            }

            if (state->schema)
            {
                list_t<problem_t> problems = {};
                list_init(&problems, scratch, 16);
                validate(parsed, *state->schema, &problems);
                for (uint32_t index = 0; index < problems.length; index++)
                {
                    const problem_t &problem = problems.data[index];
                    if (!problem.line)
                    {
                        continue; // a problem with the document as a whole has nowhere on a line to sit
                    }
                    pyco::text::diagnostic_t diagnostic = {};
                    if (problem.column)
                    {
                        // A read that stopped at a column - a list's later row, perhaps, where the key is not -
                        // is placed as a parse failure is: from that column to its line's end.
                        _span_on(*entry, problem.line - 1, {}, &diagnostic.begin, &diagnostic.end);
                        diagnostic.begin = pyco::text::offset_at(entry->text, entry->line_starts, {problem.line - 1, problem.column - 1});
                        diagnostic.end = maximum(diagnostic.end, diagnostic.begin + 1);
                    }
                    else
                    {
                        string_t key = problem.entry ? problem.entry->key : string_t{};
                        _span_on(*entry, problem.line - 1, key, &diagnostic.begin, &diagnostic.end);
                    }
                    diagnostic.severity = pyco::text::severity_t::error;
                    diagnostic.message = _keep(&entry->arena, problem.message); // the words alone: the diagnostic stands at the place
                    diagnostic.code = _keep(&entry->arena, _problem_code(problem.kind));
                    list_push(&entry->diagnostics, diagnostic);
                }
                free_problems(scratch, &problems);
            }
            entry->parsed_ok = true;
            entry->version = taken.version;
            pyco::text::free_analysis_request(&taken);
            return true;
        }

        // ---- what the schema knows about a place ---------------------------------------------

        // The record a line is inside: the last header at or above it. The document keeps every
        // node's source line, so this is a walk of the records and not a re-parse.
        static const record_t *_record_at(const _provider_document_t &entry, uint32_t line)
        {
            const record_t *found = nullptr;
            for (uint32_t index = 0; index < entry.parsed.records.length; index++)
            {
                const record_t *record = entry.parsed.records.data[index];
                if (record->line && record->line - 1 <= line)
                {
                    found = record;
                }
            }
            return found;
        }

        // Whether the line is an attribute (`- key: value`) and where its key is. That is the
        // whole of the format's shape at a position: a line either names a key or opens a record.
        static bool _attribute_line(string_t line, uint32_t *key_begin, uint32_t *key_end)
        {
            uint32_t at = 0;
            while (at < line.length && (line.data[at] == ' ' || line.data[at] == '\t'))
            {
                at++;
            }
            if (at + 1 >= line.length || line.data[at] != '-' || line.data[at + 1] != ' ')
            {
                return false;
            }
            at += 2;
            uint32_t begin = at;
            while (at < line.length && line.data[at] != ':')
            {
                at++;
            }
            *key_begin = begin;
            *key_end = at;
            return true;
        }

        static string_t _keep_scratch(allocator_t *allocator, string_t text)
        {
            if (!text.length)
            {
                return {};
            }
            char *copy = allocate_array<char>(allocator, text.length + 1);
            memcpy(copy, text.data, text.length);
            copy[text.length] = 0;
            return {copy, text.length};
        }

        // The schema's field for the key on a line, walking the base chain as `schema_find_field`
        // does. Null when the record's type is not in the schema, which is a problem the
        // diagnostics have already reported.
        static const schema_field_t *_field_at(const _provider_state_t *state, const _provider_document_t &entry, uint32_t line, string_t key)
        {
            const record_t *record = state->schema ? _record_at(entry, line) : nullptr;
            schema_type_t *type = record ? schema_find_type(*state->schema, record->type) : nullptr;
            return type ? schema_find_field(*type, key) : nullptr;
        }

        // Hover: what the schema says a field is. The type, whether it is a list or may repeat,
        // and the default a missing key would read as - which is the one thing about a `.pdoc`
        // that a person cannot see by looking at the file.
        static bool _hover(void *user_data, uint64_t identity, uint32_t asked, pyco::text::hover_t *out, uint64_t *version, allocator_t *scratch)
        {
            _provider_state_t *state = (_provider_state_t *)user_data;
            _provider_document_t *entry = _document_for(state, identity, false);
            *version = entry ? entry->version : 0;
            if (!entry || !entry->parsed_ok || !state->schema)
            {
                return false;
            }
            pyco::text::position_t at = pyco::text::position_at(entry->text, entry->line_starts, asked);
            string_t line = _entry_line(*entry, at.line);
            uint32_t key_begin = 0;
            uint32_t key_end = 0;
            if (!_attribute_line(line, &key_begin, &key_end) || at.column < key_begin || at.column > key_end)
            {
                return false; // not on a key: the value's own meaning is the app's, not the format's
            }
            string_t key = {line.data + key_begin, key_end - key_begin};
            const schema_field_t *field = _field_at(state, *entry, at.line, key);
            if (!field)
            {
                return false;
            }
            char text[512];
            int32_t written = snprintf(text, sizeof(text), "%.*s: %s%s%s", (int)field->key.length, field->key.data, field_kind_name(field->kind), field->list ? " list" : "",
                                       field->repeated ? " (repeated)" : "");
            if (field->has_default && field->default_value.length && written > 0 && written < (int32_t)sizeof(text))
            {
                snprintf(text + written, sizeof(text) - (size_t)written, "\n\ndefault: %.*s", (int)field->default_value.length, field->default_value.data);
            }
            else if (field->optional && written > 0 && written < (int32_t)sizeof(text))
            {
                snprintf(text + written, sizeof(text) - (size_t)written, "\n\noptional");
            }
            out->begin = entry->line_starts.data[at.line] + key_begin;
            out->end = entry->line_starts.data[at.line] + key_end;
            // Into the scratch the query was handed, never into the provider's own arena: the
            // seam says a live answer lives until the editor has read it and no longer, and the
            // arena beside the published lists is reset by the next analysis - which would leave
            // this string pointing at whatever came after it.
            out->text = _keep_scratch(scratch, string(text));
            return true;
        }

        // Completion: the schema's field keys on an attribute line, and its record types on a
        // line that opens one. The format has exactly those two places a name can go, which is
        // what makes this list short and right rather than everything the file contains.
        static uint32_t _completions(void *user_data, uint64_t identity, uint32_t asked, string_t prefix, pyco::text::completion_t *out, uint32_t capacity, uint64_t *version,
                                     allocator_t *scratch)
        {
            PYCO_UNUSED(prefix);
            PYCO_UNUSED(scratch);
            _provider_state_t *state = (_provider_state_t *)user_data;
            _provider_document_t *entry = _document_for(state, identity, false);
            *version = entry ? entry->version : 0;
            if (!entry || !state->schema || !capacity)
            {
                return 0;
            }
            pyco::text::position_t at = pyco::text::position_at(entry->text, entry->line_starts, asked);
            string_t line = _entry_line(*entry, at.line);
            uint32_t key_begin = 0;
            uint32_t key_end = 0;
            uint32_t count = 0;
            if (_attribute_line(line, &key_begin, &key_end))
            {
                const record_t *record = entry->parsed_ok ? _record_at(*entry, at.line) : nullptr;
                schema_type_t *type = record ? schema_find_type(*state->schema, record->type) : nullptr;
                for (const schema_type_t *walk = type; walk && count < capacity; walk = walk->base)
                {
                    for (uint32_t index = 0; index < walk->fields.length && count < capacity; index++)
                    {
                        const schema_field_t *field = walk->fields.data[index];
                        pyco::text::completion_t item = {};
                        item.label = field->key;
                        item.detail = string(field_kind_name(field->kind));
                        item.kind = pyco::text::completion_kind_t::field;
                        out[count++] = item;
                    }
                }
                return count;
            }
            for (uint32_t index = 0; index < state->schema->types.length && count < capacity; index++)
            {
                const schema_type_t *type = state->schema->types.data[index];
                pyco::text::completion_t item = {};
                item.label = type->name;
                item.detail = string(name_rule_name(type->name_rule));
                item.kind = pyco::text::completion_kind_t::type;
                out[count++] = item;
            }
            return count;
        }

        static uint32_t _diagnostics(void *user_data, uint64_t identity, const pyco::text::diagnostic_t **out, uint64_t *version)
        {
            _provider_document_t *entry = _document_for((_provider_state_t *)user_data, identity, false);
            *out = entry ? entry->diagnostics.data : nullptr;
            *version = entry ? entry->version : 0;
            return entry ? entry->diagnostics.length : 0;
        }

        static uint32_t _fold_ranges(void *user_data, uint64_t identity, const pyco::text::fold_range_t **out, uint64_t *version)
        {
            _provider_document_t *entry = _document_for((_provider_state_t *)user_data, identity, false);
            *out = entry ? entry->folds.data : nullptr;
            *version = entry ? entry->version : 0;
            return entry ? entry->folds.length : 0;
        }

        static void _release(_provider_state_t *state, uint32_t index)
        {
            _provider_document_t *entry = state->documents.data[index];
            if (entry->parsed_ok)
            {
                destroy(&entry->parsed);
            }
            list_free(&entry->line_starts);
            list_free(&entry->diagnostics);
            list_free(&entry->folds);
            arena_free(&entry->arena);
            free(state->allocator, entry, sizeof(_provider_document_t));
            list_remove_swap(&state->documents, index);
        }

        static void _close(void *user_data, uint64_t identity)
        {
            _provider_state_t *state = (_provider_state_t *)user_data;
            for (uint32_t index = 0; index < state->documents.length; index++)
            {
                if (state->documents.data[index]->identity == identity)
                {
                    _release(state, index);
                    return;
                }
            }
        }

        void editor_provider(editor_provider_t *provider, const schema_t *schema, allocator_t *allocator)
        {
            if (!provider)
            {
                return;
            }
            free_editor_provider(provider);
            allocator_t *chosen = allocator ? allocator : allocator_default();
            _provider_state_t *state = allocate_struct<_provider_state_t>(chosen);
            if (!state)
            {
                // Refused, and said, as the shader provider's twin: a zero provider,
                // every callback null, which the editor offers nothing from. Before, the state was written through.
                set_error("document provider: the room for the provider was refused");
                return;
            }
            state->allocator = chosen;
            state->schema = schema;
            list_init(&state->documents, chosen, 2);
            *provider = {};
            provider->_state = state;
            provider->provider.user_data = state;
            provider->provider.analyse = _analyse;
            provider->provider.diagnostics = _diagnostics;
            provider->provider.hover = _hover;
            provider->provider.completions = _completions;
            provider->provider.fold_ranges = _fold_ranges;
            provider->provider.close = _close;
        }

        void free_editor_provider(editor_provider_t *provider)
        {
            if (!provider || !provider->_state)
            {
                return;
            }
            _provider_state_t *state = (_provider_state_t *)provider->_state;
            while (state->documents.length)
            {
                _release(state, state->documents.length - 1);
            }
            list_free(&state->documents);
            allocator_t *allocator = state->allocator;
            free(allocator, state, sizeof(_provider_state_t));
            *provider = {};
        }
    } // namespace document
} // namespace pyco
