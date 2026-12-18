// provider.cpp - the `.psl` language provider.
//
// The compiler's half of `text::language_provider_t`: what `pyco-shaders` knows about a
// shader source, offered to `ui::code_editor` through the seam every language uses.
//
// Unlike the `.pdoc` provider this one is **not** synchronous when it does not have to be. A
// shader of a few hundred lines is preprocessed, parsed, checked and emitted for every entry
// point in it, which is milliseconds rather than microseconds - so given a `jobs` context the
// analysis runs on a worker, and the frame that typed the character pays nothing at all. Without
// one it compiles inside `analyse`, which is what a tool with no worker pool gets and is still
// correct: the seam's rule is that the answer names the version it was computed at, not when it
// arrives.
//
// The hand-over is the one place two threads meet, and it is a list under the provider's own
// lock: a worker that has compiled pushes its job onto it and touches nothing else, and the main
// thread takes the whole list at its next query - which the editor makes every frame - and
// publishes each result there. Only the main thread ever writes the published lists, so a query
// never reads a list being replaced under it. A first cut published through `jobs::run_on_main`
// and, when that queue was full, from the worker itself - a write into the lists the main
// thread was reading at that moment, which is a race whatever the comment beside it said.
//
// Hover, definition and signature help are answered from `program_t::symbols` - one reference per identifier the checker resolved, so a
// position is looked up rather than a name. They were null in the first cut, when the only thing
// the compiler published about a source was its reflection: no struct, no function, no local,
// and no way to tell a word in a comment from the declaration it happens to spell.

#include "../pyco_shaders.h"
#include "internal.h" // the compiler's own word tables: what an editor completes with, so the two cannot disagree
#include <string.h>
#include <stdarg.h> // va_list: a query's text measured, then written
#include <stdio.h>  // snprintf: the reflection's answers are formatted for a person to read
#include <stdlib.h>

namespace pyco
{
    namespace shaders
    {
        constexpr uint32_t MAXIMUM_PROVIDER_DIAGNOSTICS = 512;

        // ---- what is kept per document -------------------------------------------------------

        // One editor document: the published lists the main thread hands out, replaced whole at
        // each publish, and the version they were computed at.
        struct _provider_document_t
        {
            uint64_t identity;
            uint64_t version;
            arena_t arena;
            list_t<pyco::text::diagnostic_t> diagnostics;
            list_t<pyco::text::fold_range_t> folds;
            // The compiled program is kept, not just its messages: `hover` and `completions` are
            // answered out of the reflection, which is the whole reason a compiler is a better
            // provider than a lexer. The text is kept beside it because the request's copy is
            // freed at the end of the analysis and these answers outlive it.
            program_t program;
            bool has_program;
            string_t text;
            list_t<uint32_t> line_starts;
        };

        struct _analysis_job_t;

        struct _provider_state_t
        {
            allocator_t *allocator; // used from the workers too, for the compiler's own allocations: the default one, or one that is thread-safe
            target_t target;
            jobs::context_t jobs;
            list_t<_provider_document_t *> documents;
            jobs::wait_group_t group; // what close and free wait on: a job must not outlive the state it hands its result to
            // The hand-over: what the workers have compiled and the main thread has not yet
            // published, in the order they finished. The lock covers this chain and nothing else.
            // **The chain is threaded through the jobs themselves**: handing a job
            // over asks for nothing, so no refusal can lose a compiled job - and its program, and
            // the request it was made for - between a worker and the main thread.
            mutex_t completed_lock;
            _analysis_job_t *completed_first;
            _analysis_job_t *completed_last;
        };

        // What crosses to the worker and back. The request's text is the provider's to free, and
        // it is freed here - on the main thread, after the result has been published - because the
        // allocator it came from is the document's and is not promised to be thread-safe.
        struct _analysis_job_t
        {
            _provider_state_t *state;
            pyco::text::analysis_request_t request;
            program_t program;
            bool compiled;
            _analysis_job_t *next; // the completed chain's link, under the state's lock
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
            // sends the version again.
            _provider_document_t *entry = allocate_struct<_provider_document_t>(state->allocator);
            if (!entry)
            {
                set_error("shader provider: the room for a document was refused");
                return nullptr;
            }
            entry->identity = identity;
            arena_init(&entry->arena, state->allocator, 16 * 1024);
            list_init(&entry->diagnostics, state->allocator, 16);
            list_init(&entry->folds, state->allocator, 16);
            list_init(&entry->line_starts, state->allocator, 64);
            if (!list_push(&state->documents, entry))
            {
                set_error("shader provider: the room for a document was refused");
                list_free(&entry->diagnostics);
                list_free(&entry->folds);
                list_free(&entry->line_starts);
                arena_free(&entry->arena);
                free(state->allocator, entry, sizeof(_provider_document_t));
                return nullptr;
            }
            return entry;
        }

        // ---- the text as lines -----------------------------------------------------------------

        // The compiler speaks lines and columns, the seam bytes: the text kept
        // and its line starts - built once per analysis, by `text::line_starts` - are both sides'.
        struct _lines_t
        {
            list_t<uint32_t> starts; // the entry's own, borrowed
            string_t text;
        };

        static string_t _line(const _lines_t &lines, uint32_t line)
        {
            if (line >= lines.starts.length)
            {
                return {};
            }
            uint32_t begin = lines.starts.data[line];
            uint32_t end = line + 1 < lines.starts.length ? lines.starts.data[line + 1] : lines.text.length;
            while (end > begin && (lines.text.data[end - 1] == '\n' || lines.text.data[end - 1] == '\r'))
            {
                end--;
            }
            return {lines.text.data + begin, end - begin};
        }

        static bool _identifier_byte(char character)
        {
            return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || (character >= '0' && character <= '9') || character == '_';
        }

        // The compiler reports a point - "cube.psl:14:9: error: ..." - and a point is not
        // something a squiggle can be drawn under. The word at the column is: it is what the
        // message is about in every case the compiler produces, and where there is no word (the
        // end of a line, a stray bracket) it is the one byte the column names. Widening here and
        // not in the editor is deliberate - this is the only side that has the text the column was
        // measured in.
        static void _word_at(const _lines_t &lines, uint32_t line, uint32_t column, uint32_t *begin_out, uint32_t *end_out)
        {
            string_t text = _line(lines, line);
            uint32_t at = minimum(column, text.length);
            uint32_t begin = at;
            uint32_t end = at;
            while (begin && _identifier_byte(text.data[begin - 1]))
            {
                begin--;
            }
            while (end < text.length && _identifier_byte(text.data[end]))
            {
                end++;
            }
            if (end == begin)
            {
                end = at + 1; // not a word at all - the end of a line, a stray bracket: the one byte the column names
            }
            uint32_t start = line < lines.starts.length ? lines.starts.data[line] : lines.text.length;
            *begin_out = minimum(start + begin, lines.text.length);
            *end_out = minimum(start + end, lines.text.length);
        }

        // A refused copy is a null text with the length it would have had cleared, and error() says
        // so; an empty one is {} too, since nothing is kept for it.
        static string_t _keep(arena_t *arena, const char *text, uint32_t length)
        {
            if (!length)
            {
                return {};
            }
            char *copy = (char *)arena_allocate(arena, (size_t)length + 1, 1);
            if (!copy)
            {
                set_error("shader provider: the room to keep %u bytes was refused", length);
                return {};
            }
            memcpy(copy, text, length);
            copy[length] = 0;
            return {copy, length};
        }

        // ---- the compiler's messages -------------------------------------------------------------

        // "name:line:column: severity: text", one per line, which is the form every diagnostic in
        // this compiler is written in (docs/shaders.md). A line that is not in that form - a note
        // wrapped onto its own line, a variant header - is carried as a message on line 1 rather
        // than dropped: a person has to be able to read everything the compiler said.
        static bool _split_message(string_t line, uint32_t *number, uint32_t *column, pyco::text::severity_t *severity, string_t *text)
        {
            uint32_t colons[3] = {0, 0, 0};
            uint32_t found = 0;
            for (uint32_t at = 0; at < line.length && found < 3; at++)
            {
                if (line.data[at] == ':')
                {
                    colons[found++] = at;
                }
            }
            if (found < 3 || colons[1] <= colons[0] + 1 || colons[2] <= colons[1] + 1)
            {
                return false;
            }
            uint32_t values[2] = {0, 0};
            for (uint32_t part = 0; part < 2; part++)
            {
                uint32_t begin = colons[part] + 1;
                uint32_t end = colons[part + 1];
                if (end <= begin)
                {
                    return false;
                }
                for (uint32_t at = begin; at < end; at++)
                {
                    if (line.data[at] < '0' || line.data[at] > '9')
                    {
                        return false;
                    }
                    values[part] = values[part] * 10 + (uint32_t)(line.data[at] - '0');
                }
            }
            *number = values[0];
            *column = values[1];
            uint32_t at = colons[2] + 1;
            while (at < line.length && line.data[at] == ' ')
            {
                at++;
            }
            *severity = pyco::text::severity_t::error;
            string_t rest = {line.data + at, line.length - at};
            if (rest.length >= 8 && memcmp(rest.data, "warning:", 8) == 0)
            {
                *severity = pyco::text::severity_t::warning;
                at += 8;
            }
            else if (rest.length >= 6 && memcmp(rest.data, "error:", 6) == 0)
            {
                at += 6;
            }
            else if (rest.length >= 5 && memcmp(rest.data, "note:", 5) == 0)
            {
                *severity = pyco::text::severity_t::information;
                at += 5;
            }
            while (at < line.length && line.data[at] == ' ')
            {
                at++;
            }
            *text = {line.data + at, line.length - at};
            return true;
        }

        // ---- the brackets, for folding -----------------------------------------------------------

        // The fold ranges are the source's own braces, counted outside its strings and comments -
        // the same rule the editor's language descriptor uses when no provider answers, computed
        // here once per analysis instead of walked per fold. A block whose closing brace *leads*
        // its line ends above that line, which is what keeps the `}` visible under the `{` it
        // belongs to (and the same one so the two never disagree).
        static void _fold_ranges_of(const _lines_t &lines, list_t<pyco::text::fold_range_t> *out)
        {
            uint32_t stack[64];
            uint32_t depth = 0;
            bool in_block_comment = false;
            for (uint32_t line = 0; line < lines.starts.length; line++)
            {
                string_t text = _line(lines, line);
                bool in_string = false;
                char quote = 0;
                for (uint32_t at = 0; at < text.length; at++)
                {
                    char character = text.data[at];
                    if (in_block_comment)
                    {
                        if (character == '*' && at + 1 < text.length && text.data[at + 1] == '/')
                        {
                            in_block_comment = false;
                            at++;
                        }
                        continue;
                    }
                    if (in_string)
                    {
                        if (character == '\\' && at + 1 < text.length)
                        {
                            at++;
                        }
                        else if (character == quote)
                        {
                            in_string = false;
                        }
                        continue;
                    }
                    if (character == '/' && at + 1 < text.length && text.data[at + 1] == '/')
                    {
                        break; // the rest of the line is a comment
                    }
                    if (character == '/' && at + 1 < text.length && text.data[at + 1] == '*')
                    {
                        in_block_comment = true;
                        at++;
                        continue;
                    }
                    if (character == '"' || character == '\'')
                    {
                        in_string = true;
                        quote = character;
                        continue;
                    }
                    if (character == '{')
                    {
                        if (depth < PYCO_COUNT_OF(stack))
                        {
                            stack[depth] = line;
                        }
                        depth++;
                        continue;
                    }
                    if (character == '}' && depth)
                    {
                        depth--;
                        if (depth >= PYCO_COUNT_OF(stack))
                        {
                            continue;
                        }
                        uint32_t head = stack[depth];
                        uint32_t first = 0;
                        while (first < text.length && (text.data[first] == ' ' || text.data[first] == '\t'))
                        {
                            first++;
                        }
                        uint32_t last = (first == at) ? (line ? line - 1 : line) : line;
                        if (last > head)
                        {
                            uint32_t end = last + 1 < lines.starts.length ? lines.starts.data[last + 1] : lines.text.length; // its last line's end, in bytes
                            if (!list_push(out, pyco::text::fold_range_t{lines.starts.data[head], end}))
                            {
                                // Refused, and said: the folds found so far stand, the rest are left out.
                                set_error("shader provider: the room for a fold was refused");
                                return;
                            }
                        }
                    }
                }
            }
        }

        // ---- the analysis ---------------------------------------------------------------------

        static void _compile(_analysis_job_t *job)
        {
            program_description_t description = {};
            description.source = job->request.text.data;
            description.name = "shader.psl";
            description.allocator = job->state->allocator; // never allocator_temporary(): the result crosses back to the main thread
            description.symbols = true;                    // hover, definition and signature help are answered from them
            job->program = compile_program(job->state->target, description);
            job->compiled = true;
        }

        static void _free_job(_analysis_job_t *job)
        {
            _provider_state_t *state = job->state;
            free(&job->program);
            pyco::text::free_analysis_request(&job->request);
            free(state->allocator, job, sizeof(_analysis_job_t));
        }

        // The main thread's half: the compiler's output turned into what the seam publishes, and
        // everything the job owned released. This runs either inside `analyse` (no jobs context)
        // or from the drain below; either way it is the main thread and nothing else is touching
        // the lists. A result older than what is already published is dropped unread - the
        // editor sends one analysis at a time per document, but the seam does not make a provider
        // depend on that.
        static void _publish(_analysis_job_t *job)
        {
            _provider_state_t *state = job->state;
            // The entry was made before the job, so none here is a document closed meanwhile, which
            // nothing waits on: a publish asks for no room of its own beyond the entry's, whose refusals publish a version.
            _provider_document_t *entry = _document_for(state, job->request.document, false);
            if (!entry || job->request.version < entry->version)
            {
                _free_job(job);
                return;
            }
            // The previous program and text go before the arena they were kept beside is reset.
            if (entry->has_program)
            {
                free(&entry->program);
                entry->has_program = false;
            }
            arena_reset(&entry->arena);
            list_clear(&entry->diagnostics);
            list_clear(&entry->folds);
            list_clear(&entry->line_starts);
            entry->text = _keep(&entry->arena, job->request.text.data, job->request.text.length);
            if ((job->request.text.length && !entry->text.data) || !pyco::text::line_starts(entry->text, &entry->line_starts))
            {
                // Refused, and said: this version's analysis is an empty one - no diagnostic, no
                // fold and no program to answer a hover from - and the next edit asks again.
                entry->text = {};
                list_clear(&entry->line_starts);
                entry->version = job->request.version;
                _free_job(job);
                return;
            }
            _lines_t lines = {entry->line_starts, entry->text};
            _fold_ranges_of(lines, &entry->folds);

            string_t messages = job->program.messages ? string(job->program.messages) : string_t{};
            uint32_t at = 0;
            while (at < messages.length && entry->diagnostics.length < MAXIMUM_PROVIDER_DIAGNOSTICS)
            {
                uint32_t end = at;
                while (end < messages.length && messages.data[end] != '\n')
                {
                    end++;
                }
                string_t line = {messages.data + at, end - at};
                at = end + 1;
                if (!line.length)
                {
                    continue;
                }
                uint32_t number = 0;
                uint32_t column = 0;
                pyco::text::severity_t severity = pyco::text::severity_t::error;
                string_t text = {};
                pyco::text::diagnostic_t diagnostic = {};
                bool split = _split_message(line, &number, &column, &severity, &text) && number;
                if (split)
                {
                    // The compiler counts lines and columns from 1 and a column is a byte, so the
                    // conversion is a subtraction - and then the point is widened to the word it
                    // sits in, here, where the text it was measured in is.
                    _word_at(lines, number - 1, column ? column - 1 : 0, &diagnostic.begin, &diagnostic.end);
                    diagnostic.severity = severity;
                    diagnostic.message = _keep(&entry->arena, text.data, text.length);
                }
                else
                {
                    diagnostic.begin = 0;
                    diagnostic.end = minimum(maximum(_line(lines, 0).length, 1u), entry->text.length);
                    diagnostic.severity = pyco::text::severity_t::error;
                    diagnostic.message = _keep(&entry->arena, line.data, line.length);
                }
                if (diagnostic.message.data || !(split ? text.length : line.length))
                {
                    // one whose message was refused is left out, said by _keep; one the list refuses is left out, said here,
                    // and so are the rest of this version's
                    if (!list_push(&entry->diagnostics, diagnostic))
                    {
                        set_error("shader provider: the room for a diagnostic was refused");
                        break;
                    }
                }
            }
            entry->version = job->request.version;
            // The program itself is what `hover` and `completions` are answered from, so it is
            // taken out of the job rather than freed with it.
            entry->program = job->program;
            entry->has_program = true;
            job->program = {};
            _free_job(job);
        }

        // The worker's half ends here: the compiled job goes onto the completed list and the
        // worker touches nothing else of the state.
        static void _compile_job(void *user_data, uint32_t worker_index)
        {
            PYCO_UNUSED(worker_index);
            _analysis_job_t *job = (_analysis_job_t *)user_data;
            _compile(job);
            _provider_state_t *state = job->state;
            lock(state->completed_lock);
            job->next = nullptr;
            if (state->completed_last)
            {
                state->completed_last->next = job;
            }
            else
            {
                state->completed_first = job;
            }
            state->completed_last = job;
            unlock(state->completed_lock);
            // The result is published by the next query, which an editor's frame makes: a loop
            // that is asleep (`application::pacing_t::on_demand`) is woken for that frame.
            // Nothing in a process with no application - the compiler's own tool.
            application::wake();
        }

        // Everything the workers have finished, published in the order it finished - on the main
        // thread, at every query and before anything is released. The chain is taken whole under
        // the lock and published outside it, so a worker finishing during the publish waits for
        // nothing but two pointers - and the taking asks for nothing.
        static void _drain(_provider_state_t *state)
        {
            if (!jobs::is_valid(state->jobs))
            {
                return;
            }
            lock(state->completed_lock);
            _analysis_job_t *taken = state->completed_first;
            state->completed_first = nullptr;
            state->completed_last = nullptr;
            unlock(state->completed_lock);
            while (taken)
            {
                _analysis_job_t *next = taken->next; // read before _publish frees the job
                _publish(taken);
                taken = next;
            }
        }

        // Every room a version needs before it can be published is had here, on the main thread, and a refusal answers
        // false: the entry first, then the job. The editor then marks nothing sent and sends the version
        // again; once this answers true, every refusal left publishes a version (_publish's own). The request is the
        // provider's to free either way.
        static bool _analyse(void *user_data, const pyco::text::analysis_request_t &request)
        {
            _provider_state_t *state = (_provider_state_t *)user_data;
            pyco::text::analysis_request_t dropped = request;
            if (!_document_for(state, request.document, true))
            {
                pyco::text::free_analysis_request(&dropped); // refused, and said by _document_for
                return false;
            }
            _analysis_job_t *job = allocate_struct<_analysis_job_t>(state->allocator);
            if (!job)
            {
                set_error("shader provider: the room for an analysis was refused");
                pyco::text::free_analysis_request(&dropped);
                return false;
            }
            job->state = state;
            job->request = request;
            if (jobs::is_valid(state->jobs) && jobs::run(state->jobs, {_compile_job, job}, &state->group))
            {
                return true; // the worker compiles and hands the job back; the next query publishes it
            }
            _compile(job);
            _publish(job);
            return true;
        }

        // ---- what the reflection knows -----------------------------------------------------
        //
        // This is the half a lexer cannot do at all. A uniform's type, a texture's texel type,
        // the members of a block - none of it is in the text where the name is used, and all of
        // it is in what the compiler worked out. Answering from the reflection rather than from
        // a second scan of the source is also what keeps the editor and the shader from ever
        // disagreeing: if the compiler did not see it, the editor does not offer it.

        // The language's own spelling of a type: `float3`, `float4x4`, `int`. The reflection
        // carries the shape rather than the name, and this is the one place that turns it back.
        static void _type_name(value_type_t type, char *text, size_t capacity)
        {
            const char *scalar = _scalar_name(type.scalar); // the compiler's own spelling, from its internal tables
            if (type.columns > 1)
            {
                snprintf(text, capacity, "%s%ux%u", scalar, type.rows, type.columns);
            }
            else if (type.rows > 1)
            {
                snprintf(text, capacity, "%s%u", scalar, type.rows);
            }
            else
            {
                snprintf(text, capacity, "%s", scalar);
            }
        }

        static bool _same(string_t text, const char *name) { return name && text.length == (uint32_t)strlen(name) && memcmp(text.data, name, text.length) == 0; }

        // ---- what the symbol table answers ---------------------------------------------------
        //
        // Hover, go to definition and signature help all begin with the same question - *what is
        // the thing at this position* - and the compiler already answered it while it was
        // checking. `program_t::symbols` keeps one reference per identifier it resolved, so this
        // is a search by position and never a search by name: a word in a comment has no
        // reference and is answered with nothing, and two members spelled `position` are two
        // symbols rather than whichever the scan met first.

        // The editor asks in bytes; the compiler counts lines and columns from 1, and a column is a
        // byte. One conversion each way, here, over the text the answers are about.
        static const symbol_reference_t *_reference(const _provider_document_t &entry, uint32_t at)
        {
            pyco::text::position_t place = pyco::text::position_at(entry.text, entry.line_starts, at);
            return reference_at(entry.program.symbols, place.line + 1, place.column + 1);
        }

        static uint32_t _offset_of(const _provider_document_t &entry, uint32_t line, uint32_t column) // 1-based, as the compiler counts
        {
            return pyco::text::offset_at(entry.text, entry.line_starts, {line ? line - 1 : 0, column ? column - 1 : 0});
        }

        // What the *reflection* adds to a global the shader actually uses: the stride of a
        // storage buffer's element, a texture's texel type, the slot the driver binds it at.
        // **A query's answer, built at its own length in the query's scratch**: every piece asked, a refusal
        // the answer none, said once - never a text cut at a buffer, never a range clamped to a cut. The signature's
        // parameter ranges are this builder's lengths, so they are always the text's own.
        struct _text_t
        {
            list_t<char> text;
            bool refused;
        };

        static void _text_begin(_text_t *builder, allocator_t *scratch)
        {
            *builder = {};
            list_init(&builder->text, scratch, 256); // a refused first room is grown by the first piece, asked
        }

        static void _text_add(_text_t *builder, const char *piece, uint32_t length)
        {
            if (builder->refused || !length)
            {
                return;
            }
            uint64_t needed = (uint64_t)builder->text.length + length;
            if (needed > UINT32_MAX || !list_resize(&builder->text, (uint32_t)needed))
            {
                builder->refused = true;
                return;
            }
            memcpy(builder->text.data + builder->text.length - length, piece, length);
        }

        static void _text_add(_text_t *builder, const char *piece) { _text_add(builder, piece ? piece : "", (uint32_t)strlen(piece ? piece : "")); }

        // Measured, then written at its length: a long name or owner is never cut.
        static void _text_format(_text_t *builder, const char *format, ...)
        {
            if (builder->refused)
            {
                return;
            }
            va_list arguments;
            va_start(arguments, format);
            int measured = vsnprintf(nullptr, 0, format, arguments);
            va_end(arguments);
            uint64_t needed = (uint64_t)builder->text.length + (uint64_t)(measured < 0 ? 0 : measured) + 1;
            if (measured < 0 || needed > UINT32_MAX || !list_resize(&builder->text, (uint32_t)needed))
            {
                builder->refused = true; // a negative measure is an encoding error, which no format here makes
                return;
            }
            va_start(arguments, format);
            vsnprintf(builder->text.data + builder->text.length - (uint32_t)measured - 1, (size_t)measured + 1, format, arguments);
            va_end(arguments);
            builder->text.length--; // the terminator is the end's, below
        }

        // The answer: the text, terminated, in the scratch - or none, said once, where any of its rooms was refused.
        static bool _text_end(_text_t *builder, string_t *out)
        {
            if (!builder->refused && list_push(&builder->text, '\0'))
            {
                *out = {builder->text.data, builder->text.length - 1};
                return true;
            }
            set_error("shader provider: the room for a query's text was refused");
            *out = {};
            return false;
        }

        // A resource's name is unique among globals, so this lookup cannot pick the wrong one -
        // and a resource nothing uses has no reflection entry at all, which is why the symbol's
        // own spelling is what the caller falls back to.
        static bool _resource_detail(const program_t &program, const char *name, _text_t *text)
        {
            char type[64];
            for (uint32_t index = 0; index < program.entry_count; index++)
            {
                const reflection_t &reflection = program.entries[index].reflection;
                for (uint32_t texture = 0; texture < reflection.texture_count; texture++)
                {
                    if (_same(string(name), reflection.textures[texture].name))
                    {
                        _type_name(reflection.textures[texture].texel, type, sizeof(type));
                        _text_format(text, "slot %u, samples as %s", reflection.textures[texture].slot, type);
                        return true;
                    }
                }
                for (uint32_t sampler = 0; sampler < reflection.sampler_count; sampler++)
                {
                    if (_same(string(name), reflection.samplers[sampler].name))
                    {
                        _text_format(text, "slot %u", reflection.samplers[sampler].slot);
                        return true;
                    }
                }
                for (uint32_t buffer = 0; buffer < reflection.storage_buffer_count; buffer++)
                {
                    const storage_buffer_t &storage = reflection.storage_buffers[buffer];
                    if (_same(string(name), storage.name))
                    {
                        _text_format(text, "slot %u, %u byte(s) per element", storage.slot, storage.element_size);
                        return true;
                    }
                }
                for (uint32_t texture = 0; texture < reflection.storage_texture_count; texture++)
                {
                    const storage_texture_t &storage = reflection.storage_textures[texture];
                    if (_same(string(name), storage.name))
                    {
                        _type_name(storage.texel, type, sizeof(type));
                        _text_format(text, "slot %u, %s texels", storage.slot, type);
                        return true;
                    }
                }
            }
            return false;
        }

        // A function's or an intrinsic's signature as one line: "float4 sample(texture, sampler, coordinate) -> float4".
        // `parameters` is filled with where each parameter sits in it - the builder's own lengths, so a range is always
        // inside the text - which is what signature help lights as the caret moves between the commas.
        static uint32_t _signature_text(const symbol_t &symbol, _text_t *builder, pyco::text::range_t *parameters, uint32_t parameter_capacity)
        {
            uint32_t base = builder->text.length;
            _text_add(builder, symbol.name);
            _text_add(builder, "(");
            uint32_t count = 0;
            for (uint32_t index = 0; index < symbol.parameter_count && symbol.parameters; index++)
            {
                if (index)
                {
                    _text_add(builder, ", ");
                }
                uint32_t begin = builder->text.length - base;
                _text_add(builder, symbol.parameters[index]);
                if (count < parameter_capacity)
                {
                    parameters[count++] = {{0, begin}, {0, builder->text.length - base}};
                }
            }
            _text_add(builder, ")");
            if (symbol.type && symbol.type[0])
            {
                _text_add(builder, " -> ");
                _text_add(builder, symbol.type);
            }
            return count;
        }

        // The tooltip: what the declaration would look like written out, and under it what only
        // the compiler knows about it.
        static void _describe_symbol(const program_t &program, const symbol_t &symbol, _text_t *text)
        {
            switch (symbol.kind)
            {
            case symbol_kind_t::uniform_block:
                _text_format(text, "uniform %s\n\n@uniform(%u), %u byte(s), %u member(s)", symbol.name, symbol.slot, symbol.size, symbol.parameter_count);
                return;
            case symbol_kind_t::member:
                if (symbol.has_offset)
                {
                    _text_format(text, "%s %s\n\nin %s, offset %u, %u byte(s)", symbol.type, symbol.name, symbol.owner, symbol.offset, symbol.size);
                }
                else
                {
                    _text_format(text, "%s %s\n\nin %s", symbol.type, symbol.name, symbol.owner);
                }
                return;
            case symbol_kind_t::structure:
                if (symbol.size)
                {
                    // The size is the one the layout gave it - as a uniform block's member or as
                    // a storage buffer's element - and which of the two it was is not the hover's
                    // business, so it says the number and not a story about it.
                    _text_format(text, "struct %s\n\n%u member(s), %u byte(s)", symbol.name, symbol.parameter_count, symbol.size);
                }
                else
                {
                    _text_format(text, "struct %s\n\n%u member(s)", symbol.name, symbol.parameter_count);
                }
                return;
            case symbol_kind_t::resource:
                _text_format(text, "%s %s\n\n", symbol.type, symbol.name);
                if (!_resource_detail(program, symbol.name, text))
                {
                    _text_format(text, "slot %u, used by no entry point", symbol.slot);
                }
                return;
            case symbol_kind_t::shared:
                _text_format(text, "shared %s %s\n\nthreadgroup memory", symbol.type, symbol.name);
                return;
            case symbol_kind_t::swizzle:
                // The one thing worth saying about `.xy` is what it *is*, which is the one thing
                // the use does not show: the base's type is at its declaration, usually off screen.
                _text_format(text, "%s .%s\n\n%s of %s", symbol.type, symbol.name, symbol.parameter_count == 1 ? "component" : "components", symbol.owner);
                return;
            case symbol_kind_t::function:
                _signature_text(symbol, text, nullptr, 0);
                _text_add(text, "\n\nfunction");
                return;
            case symbol_kind_t::intrinsic:
                _signature_text(symbol, text, nullptr, 0);
                _text_add(text, "\n\nintrinsic");
                return;
            case symbol_kind_t::parameter:
                _text_format(text, "%s %s\n\nparameter of %s", symbol.type, symbol.name, symbol.owner ? symbol.owner : "a function");
                return;
            case symbol_kind_t::constant:
                _text_format(text, "const %s %s\n\nglobal constant", symbol.type, symbol.name);
                return;
            default:
                _text_format(text, "%s %s%s%s", symbol.type, symbol.name, symbol.owner ? "\n\nlocal in " : "", symbol.owner ? symbol.owner : "");
                return;
            }
        }

        // A query's text into the scratch the query was handed: refused, and said, the answer is none -
        // never a copy through a null answer.
        static bool _scratch_copy(allocator_t *scratch, const char *text, string_t *out)
        {
            uint32_t length = (uint32_t)strlen(text);
            char *copy = allocate_array<char>(scratch, (size_t)length + 1);
            if (!copy)
            {
                set_error("shader provider: the room for a query's text was refused");
                return false;
            }
            memcpy(copy, text, (size_t)length + 1);
            *out = {copy, length};
            return true;
        }

        static bool _hover(void *user_data, uint64_t identity, uint32_t at, pyco::text::hover_t *out, uint64_t *version, allocator_t *scratch)
        {
            _provider_state_t *state = (_provider_state_t *)user_data;
            _drain(state); // a compilation that finished on a worker is published before it is asked about
            _provider_document_t *entry = _document_for(state, identity, false);
            *version = entry ? entry->version : 0;
            if (!entry || !entry->has_program)
            {
                return false;
            }
            const symbol_reference_t *reference = _reference(*entry, at);
            if (!reference)
            {
                return false; // a comment, a keyword, a type name, the space between two words
            }
            // Into the scratch the query was handed, at its own length. The arena beside the published lists is reset by
            // the next analysis, and a hover the editor is still holding would be pointing at whatever the next compile
            // wrote over it.
            _text_t text = {};
            _text_begin(&text, scratch);
            _describe_symbol(entry->program, entry->program.symbols.symbols[reference->symbol], &text);
            out->begin = _offset_of(*entry, reference->line, reference->column);
            out->end = minimum(out->begin + reference->length, entry->text.length);
            return _text_end(&text, &out->text);
        }

        static bool _definition(void *user_data, uint64_t identity, uint32_t at, pyco::text::location_t *out, uint64_t *version, allocator_t *scratch)
        {
            PYCO_UNUSED(scratch);
            _provider_state_t *state = (_provider_state_t *)user_data;
            _drain(state);
            _provider_document_t *entry = _document_for(state, identity, false);
            *version = entry ? entry->version : 0;
            if (!entry || !entry->has_program)
            {
                return false;
            }
            const symbol_reference_t *reference = _reference(*entry, at);
            if (!reference)
            {
                return false;
            }
            const symbol_t &symbol = entry->program.symbols.symbols[reference->symbol];
            if (!symbol.line)
            {
                return false; // an intrinsic: named by the language, declared nowhere
            }
            // `path` stays null: a `.psl` file has no includes, so every definition is in the
            // document that asked, and the view moves its own caret.
            out->path = nullptr;
            out->offset = _offset_of(*entry, symbol.line, symbol.column);
            return true;
        }

        // ---- signature help -------------------------------------------------------------------
        //
        // Deliberately *lexical*, not a walk of anything the parser built: signature help is
        // asked while the text is broken ("sample(tex, " is not a call any parse produced), so a
        // table of call spans would be missing exactly when it is wanted. The scan runs forward
        // from the start of the file to the caret keeping a stack of open parentheses - which is
        // also what makes it right about comments, about nesting and about a call whose arguments
        // span lines - and only the callee's *name* is handed to the symbol table, which is the
        // part guessing would get wrong.

        struct _call_frame_t
        {
            uint32_t line, column; // the '(' , 1-based
            uint32_t argument;     // commas passed at this depth
            uint32_t name_line, name_column, name_length;
        };
        constexpr uint32_t MAXIMUM_CALL_DEPTH = 16;

        // The identifier that ends just before `offset`, skipping the spaces between it and the
        // parenthesis.
        static bool _name_before(string_t text, uint32_t offset, uint32_t *begin, uint32_t *length)
        {
            uint32_t at = offset;
            while (at && (text.data[at - 1] == ' ' || text.data[at - 1] == '\t'))
            {
                at--;
            }
            uint32_t end = at;
            while (at && _identifier_byte(text.data[at - 1]))
            {
                at--;
            }
            if (end == at || (text.data[at] >= '0' && text.data[at] <= '9'))
            {
                return false;
            }
            *begin = at;
            *length = end - at;
            return true;
        }

        static bool _enclosing_call(const _provider_document_t &entry, uint32_t at, _call_frame_t *frame)
        {
            string_t text = entry.text;
            uint32_t caret = minimum(at, text.length);
            _call_frame_t stack[MAXIMUM_CALL_DEPTH];
            uint32_t depth = 0;
            uint32_t line = 1;
            uint32_t column = 1;
            bool line_comment = false;
            bool block_comment = false;
            for (uint32_t index = 0; index < caret; index++)
            {
                char character = text.data[index];
                if (character == '\n')
                {
                    line++;
                    column = 1;
                    line_comment = false;
                    continue;
                }
                if (line_comment)
                {
                    column++;
                    continue;
                }
                if (block_comment)
                {
                    block_comment = !(character == '*' && index + 1 < caret && text.data[index + 1] == '/');
                    column++;
                    continue;
                }
                if (character == '/' && index + 1 < caret && (text.data[index + 1] == '/' || text.data[index + 1] == '*'))
                {
                    line_comment = text.data[index + 1] == '/';
                    block_comment = !line_comment;
                    column++;
                    continue;
                }
                if (character == '(')
                {
                    if (depth < MAXIMUM_CALL_DEPTH)
                    {
                        _call_frame_t open = {};
                        open.line = line;
                        open.column = column;
                        uint32_t begin = 0;
                        uint32_t length = 0;
                        if (_name_before(text, index, &begin, &length))
                        {
                            open.name_line = line;
                            open.name_column = column - (index - begin);
                            open.name_length = length;
                        }
                        stack[depth] = open;
                    }
                    depth++;
                }
                else if (character == ')')
                {
                    depth = depth ? depth - 1 : 0;
                }
                else if (character == ',' && depth && depth <= MAXIMUM_CALL_DEPTH)
                {
                    stack[depth - 1].argument++;
                }
                column++;
            }
            if (!depth || depth > MAXIMUM_CALL_DEPTH)
            {
                return false;
            }
            *frame = stack[depth - 1];
            return frame->name_length != 0;
        }

        static bool _signature(void *user_data, uint64_t identity, uint32_t at, pyco::text::signature_t *out, uint64_t *version, allocator_t *scratch)
        {
            _provider_state_t *state = (_provider_state_t *)user_data;
            _drain(state);
            _provider_document_t *entry = _document_for(state, identity, false);
            *version = entry ? entry->version : 0;
            if (!entry || !entry->has_program || !entry->text.length)
            {
                return false;
            }
            _call_frame_t frame = {};
            if (!_enclosing_call(*entry, at, &frame))
            {
                return false;
            }
            const symbol_t *symbol = nullptr;
            const symbol_reference_t *reference = reference_at(entry->program.symbols, frame.name_line, frame.name_column);
            if (reference)
            {
                symbol = &entry->program.symbols.symbols[reference->symbol];
            }
            else
            {
                // Nothing resolved there - the file is too broken to have been checked, which is
                // when signature help matters most. The name is enough: `.psl` has no
                // overloading, so a function's name names one function.
                string_t name = {entry->text.data + _offset_of(*entry, frame.name_line, frame.name_column), frame.name_length};
                for (uint32_t index = 0; index < entry->program.symbols.symbol_count && !symbol; index++)
                {
                    const symbol_t &candidate = entry->program.symbols.symbols[index];
                    bool callable = candidate.kind == symbol_kind_t::function || candidate.kind == symbol_kind_t::intrinsic;
                    symbol = callable && _same(name, candidate.name) ? &candidate : nullptr;
                }
            }
            if (!symbol || (symbol->kind != symbol_kind_t::function && symbol->kind != symbol_kind_t::intrinsic))
            {
                return false;
            }
            _text_t text = {};
            _text_begin(&text, scratch);
            *out = {};
            out->parameter_count = _signature_text(*symbol, &text, out->parameters, PYCO_COUNT_OF(out->parameters));
            out->active_parameter = frame.argument;
            return _text_end(&text, &out->text);
        }

        // Completion: the language's own words and the program's own names. The words come
        // straight from the compiler's tables - the same ones `_check_name` rejects a declaration
        // against - so an editor cannot offer a keyword the compiler does not have.
        static uint32_t _completions(void *user_data, uint64_t identity, uint32_t at, string_t prefix, pyco::text::completion_t *out, uint32_t capacity,
                                     uint64_t *version, allocator_t *scratch)
        {
            PYCO_UNUSED(at);
            PYCO_UNUSED(prefix);
            _provider_state_t *state = (_provider_state_t *)user_data;
            _drain(state);
            _provider_document_t *entry = _document_for(state, identity, false);
            *version = entry ? entry->version : 0;
            uint32_t count = 0;
            uint32_t words = 0;
            const char *const *table = _keywords(&words);
            for (uint32_t index = 0; index < words && count < capacity; index++)
            {
                out[count++] = {.label = string(table[index]), .kind = pyco::text::completion_kind_t::keyword};
            }
            table = _type_names(&words);
            for (uint32_t index = 0; index < words && count < capacity; index++)
            {
                out[count++] = {.label = string(table[index]), .kind = pyco::text::completion_kind_t::type};
            }
            table = _resource_type_names(&words);
            for (uint32_t index = 0; index < words && count < capacity; index++)
            {
                out[count++] = {.label = string(table[index]), .kind = pyco::text::completion_kind_t::type};
            }
            table = _constants(&words);
            for (uint32_t index = 0; index < words && count < capacity; index++)
            {
                out[count++] = {.label = string(table[index]), .kind = pyco::text::completion_kind_t::constant};
            }
            uint32_t intrinsics = 0;
            const intrinsic_t *functions = _intrinsic_table(&intrinsics);
            for (uint32_t index = 0; index < intrinsics && count < capacity; index++)
            {
                // The table has one row per family and per width, so a name repeats; the list is
                // of names and an editor offering `dot` four times is offering it wrong.
                bool listed = false;
                for (uint32_t seen = 0; seen < count && !listed; seen++)
                {
                    listed = _same(out[seen].label, functions[index].name);
                }
                if (!listed)
                {
                    out[count++] = {.label = string(functions[index].name), .kind = pyco::text::completion_kind_t::function};
                }
            }
            // And the program's own names, which are the ones that matter: a uniform, a texture,
            // a sampler. `sort_bias` puts them above the language's words, because a person
            // completing in their own shader means their own name far more often than `saturate`.
            if (entry && entry->has_program)
            {
                for (uint32_t index = 0; index < entry->program.entry_count && count < capacity; index++)
                {
                    const reflection_t &reflection = entry->program.entries[index].reflection;
                    for (uint32_t block = 0; block < reflection.uniform_block_count && count < capacity; block++)
                    {
                        const uniform_block_t &uniforms = reflection.uniform_blocks[block];
                        for (uint32_t member = 0; member < uniforms.member_count && count < capacity; member++)
                        {
                            const char *leaf = uniforms.members[member].name;
                            for (const char *scan = uniforms.members[member].name; scan && *scan; scan++)
                            {
                                leaf = *scan == '.' ? scan + 1 : leaf;
                            }
                            bool listed = false;
                            for (uint32_t seen = 0; seen < count && !listed; seen++)
                            {
                                listed = _same(out[seen].label, leaf);
                            }
                            if (!listed)
                            {
                                char type[64];
                                _type_name(uniforms.members[member].type, type, sizeof(type));
                                string_t detail = {};
                                if (_scratch_copy(scratch, type, &detail)) // refused: this completion is left out, said
                                {
                                    out[count++] = {.label = string(leaf), .detail = detail, .kind = pyco::text::completion_kind_t::variable, .sort_bias = 1};
                                }
                            }
                        }
                    }
                    for (uint32_t texture = 0; texture < reflection.texture_count && count < capacity; texture++)
                    {
                        out[count++] = {.label = string(reflection.textures[texture].name), .detail = string("texture"), .kind = pyco::text::completion_kind_t::variable, .sort_bias = 1};
                    }
                    for (uint32_t sampler = 0; sampler < reflection.sampler_count && count < capacity; sampler++)
                    {
                        out[count++] = {.label = string(reflection.samplers[sampler].name), .detail = string("sampler"), .kind = pyco::text::completion_kind_t::variable, .sort_bias = 1};
                    }
                }
            }
            return count;
        }

        static uint32_t _diagnostics(void *user_data, uint64_t identity, const pyco::text::diagnostic_t **out, uint64_t *version)
        {
            _provider_state_t *state = (_provider_state_t *)user_data;
            _drain(state);
            _provider_document_t *entry = _document_for(state, identity, false);
            *out = entry ? entry->diagnostics.data : nullptr;
            *version = entry ? entry->version : 0;
            return entry ? entry->diagnostics.length : 0;
        }

        static uint32_t _fold_ranges(void *user_data, uint64_t identity, const pyco::text::fold_range_t **out, uint64_t *version)
        {
            _provider_state_t *state = (_provider_state_t *)user_data;
            _drain(state);
            _provider_document_t *entry = _document_for(state, identity, false);
            *out = entry ? entry->folds.data : nullptr;
            *version = entry ? entry->version : 0;
            return entry ? entry->folds.length : 0;
        }

        static void _release(_provider_state_t *state, uint32_t index)
        {
            _provider_document_t *entry = state->documents.data[index];
            if (entry->has_program)
            {
                free(&entry->program);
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
            // A compilation of this document may be in flight, and its publish would make the
            // entry again: wait for the workers first and publish what they finished, then
            // release. Waiting here is what makes "the document is gone" mean it.
            if (jobs::is_valid(state->jobs))
            {
                jobs::wait(state->jobs, &state->group);
                _drain(state);
            }
            for (uint32_t index = 0; index < state->documents.length; index++)
            {
                if (state->documents.data[index]->identity == identity)
                {
                    _release(state, index);
                    return;
                }
            }
        }

        void editor_provider(editor_provider_t *provider, target_t target, jobs::context_t jobs, allocator_t *allocator)
        {
            if (!provider)
            {
                return;
            }
            free_editor_provider(provider);
            allocator_t *chosen = allocator ? allocator : allocator_default();
            _provider_state_t *state = allocate_struct<_provider_state_t>(chosen);
            *provider = {};
            if (!state)
            {
                // Refused, and said: the provider stays a zero one - every callback null, which the
                // code editor asks before it calls any - and free_editor_provider finds nothing to free.
                set_error("shader provider: the room for the provider was refused");
                return;
            }
            state->allocator = chosen;
            state->target = target;
            state->jobs = jobs;
            list_init(&state->documents, chosen, 2);
            if (jobs::is_valid(jobs))
            {
                state->completed_lock = mutex_create();
            }
            provider->_state = state;
            provider->provider.user_data = state;
            provider->provider.analyse = _analyse;
            provider->provider.diagnostics = _diagnostics;
            provider->provider.hover = _hover;
            provider->provider.definition = _definition;
            provider->provider.signature = _signature;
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
            if (jobs::is_valid(state->jobs))
            {
                jobs::wait(state->jobs, &state->group);
                _drain(state); // a result still on the chain would be freed with nobody to free it
                destroy(state->completed_lock);
            }
            while (state->documents.length)
            {
                _release(state, state->documents.length - 1);
            }
            list_free(&state->documents);
            allocator_t *allocator = state->allocator;
            free(allocator, state, sizeof(_provider_state_t));
            *provider = {};
        }
    } // namespace shaders
} // namespace pyco
