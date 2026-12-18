// intelligence.cpp - what a language provider brings, and where the editor puts it.
//
// A lexer knows what a word looks like. A provider knows what it means: what is wrong, what a
// name is, where it was defined, what may be typed next. The seam is `text::language_provider_t`
// and it is shaped like the language server protocol's requests, because that is the shape an
// app already has when it has a server - but pyco base has no client of its own, so nothing here
// knows about a process or a socket. It knows about two versions.
//
// **The two versions are the whole file.** `analyse` is handed a copy of the text at version V
// and returns at once; some time later the provider publishes an answer *about V*, by which time
// the buffer is at W. Every answer is therefore placed in two steps: (line, column) at V into an
// offset at V, through the line starts of the text that was sent - which is why they are kept -
// and then that offset through the edit journal from V to W, which is the same `map_range` that
// moves an anchor and a fold. A diagnostic whose word was deleted is dropped; one whose line was
// pushed down moves with it; and nothing is ever placed by pretending an old line number still
// means what it meant.
//
// The debounce and the acknowledgement are the other half of not blocking: the text has to settle
// for `analysis_delay` before the provider is asked, and it is never asked again until the version
// it was last given has come back. A provider that takes two seconds is asked every two seconds.

#include "internal.h"
#include <string.h> // memcpy

namespace pyco
{
    namespace ui
    {
        // ---- the provider ---------------------------------------------------------------------

        static void _close(_code_analysis_t *analysis)
        {
            if (analysis->provider && analysis->provider->close && analysis->identity)
            {
                analysis->provider->close(analysis->provider->user_data, analysis->identity);
            }
        }

        // The versions sent and their bridges, ended - the analysis's source let go: what a provider
        // no longer attached, or one replaced, could have answered for. `editor` is null once
        // free_code has freed it, and its bridges with it, or once a replacement ended them.
        static void _end_versions(pyco::text::editor_t *editor, _code_document_t *state)
        {
            _code_analysis_t *analysis = &state->analysis;
            _code_source_end(editor, state, analysis->source);
            analysis->source = {};
            for (uint32_t layer = 0; layer < (uint32_t)pyco::text::token_layer_t::count; layer++)
            {
                analysis->tokens_published[layer] = 0;
            }
        }

        static void _forget(pyco::text::editor_t *editor, _code_document_t *state)
        {
            _code_analysis_t *analysis = &state->analysis;
            _end_versions(editor, state);
            list_clear(&analysis->taken);
            list_clear(&analysis->fold_bytes);
            list_clear(&analysis->diagnostics);
            list_clear(&analysis->folds);
            list_clear(&analysis->reported);
            if (analysis->strings.backing)
            {
                arena_reset(&analysis->strings);
            }
            analysis->published = 0;
            analysis->acknowledged = 0;
            analysis->folds_published = 0;
            analysis->folds_answered = false;
            analysis->outstanding = false;
            analysis->pending = false;
            analysis->serial++;
            analysis->reported_serial = 0;
            analysis->reported_version = 0;
        }

        bool set_code_provider(code_document_t *document, const pyco::text::language_provider_t *provider)
        {
            _code_document_t *state = _code_ensure(document, nullptr);
            if (!state)
            {
                return false; // said, the document as it was
            }
            _code_analysis_t *analysis = &state->analysis;
            if (analysis->provider == provider)
            {
                return true;
            }
            _close(analysis);
            _forget(&document->editor, state);
            analysis->provider = provider;
            // The identity is the private state's own address: unique for as long as the document
            // lives, and `close`d before anything else can be given it. A counter would be a
            // static of its own, and there is no context here to keep one in.
            analysis->identity = provider ? (uint64_t)(uintptr_t)state : 0;
            analysis->settled = 0;                     // the next look asks: a provider set mid-session analyses what is there
            analysis->immediate = provider != nullptr; // ... and at once
            return true;
        }

        const pyco::text::language_provider_t *code_provider(const code_document_t &document)
        {
            return document._state ? document._state->analysis.provider : nullptr;
        }

        uint64_t code_document_identity(const code_document_t &document) { return document._state ? document._state->analysis.identity : 0; }

        void _code_analysis_free(_code_document_t *state)
        {
            _code_analysis_t *analysis = &state->analysis;
            _close(analysis);
            _end_versions(nullptr, state); // their bridges went with the editor, which free_code frees first
            list_free(&analysis->taken);
            list_free(&analysis->fold_bytes);
            list_free(&analysis->diagnostics);
            list_free(&analysis->reported);
            list_free(&analysis->folds);
            arena_free(&analysis->strings);
        }

        void _code_analysis_drop(_code_document_t *state)
        {
            // The text was replaced whole: nothing published is about it. The answers are the
            // provider's to give again and it will, at the next analysis - so they are dropped
            // silently, unlike an anchor, which nothing but the person who set it can restore. The
            // replacement ended every bridge already (editor_set_text).
            _code_analysis_t *analysis = &state->analysis;
            _end_versions(nullptr, state);
            list_clear(&analysis->taken);
            list_clear(&analysis->fold_bytes);
            list_clear(&analysis->diagnostics);
            list_clear(&analysis->folds);
            analysis->serial++;
            analysis->published = 0;
            analysis->acknowledged = 0;
            analysis->everything = true; // the next request carries no records: nothing can be said about what moved
            analysis->immediate = true;  // a text no answer is about yet: its first look goes at once
            analysis->folds_published = 0;
            analysis->folds_answered = false;
        }

        // ---- placing an answer -------------------------------------------------------------------

        // The version an answer is about, if it is still held: its bridge to now and the length of the
        // text sent at it. An answer about a version that is not - never sent, older than the
        // window, or about a text replaced since - is left out rather than put somewhere plausible.
        static const _code_sent_t *_held(const code_document_t &document, uint64_t version)
        {
            return document._state ? _code_source_held(document, document._state->analysis.source, version) : nullptr;
        }

        // A range in bytes of its version, placed now. An empty range - a compiler that reports a
        // point, which most do - becomes the byte it points at, so a squiggle has something to sit
        // under; `false` is "its text is gone", `map_range`'s answer.
        static bool _place_bytes(const pyco::text::editor_t &editor, const _code_sent_t &sent, uint32_t from, uint32_t to, uint32_t *begin, uint32_t *end)
        {
            uint32_t length = pyco::text::buffer_length(editor.buffer);
            if (to <= from)
            {
                uint32_t at = 0;
                pyco::text::bridge_map(editor, sent.bridge, from, pyco::text::map_side_t::before, &at);
                *begin = minimum(at, length);
                *end = minimum(at + 1, length);
                return *end > *begin || length == 0;
            }
            if (!pyco::text::bridge_map_range(editor, sent.bridge, &from, &to))
            {
                return false; // every byte it named was deleted
            }
            *begin = minimum(from, length);
            *end = minimum(to, length);
            return *end > *begin;
        }

        // False on a refused room, `*out` untouched.
        static bool _keep(arena_t *arena, string_t text, string_t *out)
        {
            if (!text.length)
            {
                *out = {};
                return true;
            }
            char *copy = (char *)arena_allocate(arena, (size_t)text.length + 1, 1);
            if (!copy)
            {
                return false;
            }
            memcpy(copy, text.data, text.length);
            copy[text.length] = 0;
            *out = {copy, text.length};
            return true;
        }

        // ---- reading what was published ---------------------------------------------------------

        // Into room its caller had for every one, so the insert is never refused.
        static void _sorted_insert(list_t<_code_diagnostic_t> *list, const _code_diagnostic_t &diagnostic)
        {
            PYCO_ASSERT(list->length < list->capacity);
            uint32_t at = list->length;
            while (at && list->data[at - 1].begin > diagnostic.begin)
            {
                at--;
            }
            list_insert(list, at, diagnostic);
        }

        // The diagnostics kept as they were said, in bytes of the version they were computed at -
        // placed later, at every read of a text that has moved, through that version's bridge.
        static void _take_diagnostics(const code_document_t &document, _code_document_t *state, const pyco::text::diagnostic_t *published, uint32_t count, uint64_t version)
        {
            _code_analysis_t *analysis = &state->analysis;
            const _code_sent_t *sent = _held(document, version);
            uint32_t kept = minimum(count, MAXIMUM_DIAGNOSTICS);
            // The room for every one first: refused, nothing is taken and the version is not marked taken, so
            // the next look takes it again - never a list short of what was said.
            if (sent && !list_reserve(&analysis->taken, kept))
            {
                set_error("ui: the room for %u diagnostic(s) was refused: they are taken again at the next look", kept);
                return;
            }
            list_clear(&analysis->taken);
            if (!analysis->strings.backing)
            {
                arena_init(&analysis->strings, state->allocator, 16 * 1024);
            }
            arena_reset(&analysis->strings);
            analysis->serial++;
            analysis->published = version;
            if (!sent)
            {
                return; // about a version no longer held: that far gone, and left out rather than put somewhere
            }
            for (uint32_t index = 0; index < kept; index++)
            {
                _code_diagnostic_t taken = {};
                taken.begin = minimum(published[index].begin, sent->length); // bytes of its version, as said: clamped to that text and nothing else
                taken.end = maximum(minimum(published[index].end, sent->length), taken.begin);
                taken.severity = published[index].severity;
                if (!_keep(&analysis->strings, published[index].message, &taken.message) || !_keep(&analysis->strings, published[index].code, &taken.code))
                {
                    set_error("ui: the room for a diagnostic's words was refused: they are taken again at the next look");
                    list_clear(&analysis->taken);
                    analysis->published = 0; // not taken: asked again
                    return;
                }
                _sorted_insert(&analysis->taken, taken);
            }
            if (count > kept)
            {
                log_warn("ui: a code document's provider published %u diagnostics; the first %u are kept (ui::MAXIMUM_DIAGNOSTICS)", count, kept);
            }
        }

        // The fold ranges, **byte ranges** of their version - a range's first line's start to its last
        // line's end - placed as a view's folds are: gone when wholly deleted, let go when left on
        // one line, and a line written in front of a head is not taken into it (`map_line` took it:
        // the head line answered for an insertion at its start).
        static void _take_folds(const code_document_t &document, _code_document_t *state, const pyco::text::fold_range_t *published, uint32_t count, uint64_t version)
        {
            _code_analysis_t *analysis = &state->analysis;
            list_clear(&analysis->fold_bytes);
            analysis->folds_published = version;
            analysis->folds_answered = true;
            analysis->serial++;
            const _code_sent_t *sent = _held(document, version);
            if (!sent)
            {
                return;
            }
            uint32_t kept = minimum(count, MAXIMUM_PROVIDER_FOLD_RANGES);
            for (uint32_t index = 0; index < kept; index++)
            {
                uint32_t begin = minimum(published[index].begin, sent->length);
                uint32_t end = minimum(published[index].end, sent->length);
                if (end > begin)
                {
                    list_push(&analysis->fold_bytes, _code_fold_bytes_t{begin, end}); // one line or less is let go when placed
                }
            }
        }

        // **The placed forms, derived**: the diagnostics and the fold ranges as the rest of the editor
        // reads them, in current bytes and lines, placed from what was taken through its version's
        // bridge. Once a version of the text - the frame's first look after an edit - and once a
        // publish: the diagnostics' count times a bridge's two searches, never the edits since.
        void _code_analysis_place(const code_document_t &document)
        {
            _code_document_t *state = document._state;
            _code_analysis_t *analysis = &state->analysis;
            const pyco::text::editor_t &editor = document.editor;
            if (analysis->placed_version == editor.buffer.version && analysis->placed_serial == analysis->serial)
            {
                return;
            }
            // The room for every one placed first: refused, nothing placed is changed, and the place is asked
            // again at the next read, its version not marked placed.
            if (!list_reserve(&analysis->diagnostics, analysis->taken.length))
            {
                set_error("ui: the room to place %u diagnostic(s) was refused: they are placed at the next read", analysis->taken.length);
                return;
            }
            analysis->placed_version = editor.buffer.version;
            analysis->placed_serial = analysis->serial;
            list_clear(&analysis->diagnostics);
            const _code_sent_t *sent = _held(document, analysis->published);
            for (uint32_t index = 0; sent && index < analysis->taken.length; index++)
            {
                _code_diagnostic_t placed = analysis->taken.data[index];
                if (_place_bytes(editor, *sent, placed.begin, placed.end, &placed.begin, &placed.end))
                {
                    _sorted_insert(&analysis->diagnostics, placed); // in order but for a point and a range that began together, whose sides part them
                }
            }
            list_clear(&analysis->folds);
            sent = _held(document, analysis->folds_published);
            for (uint32_t index = 0; sent && index < analysis->fold_bytes.length; index++)
            {
                uint32_t begin = analysis->fold_bytes.data[index].begin;
                uint32_t end = analysis->fold_bytes.data[index].end;
                if (!pyco::text::bridge_map_range(editor, sent->bridge, &begin, &end))
                {
                    continue; // wholly deleted
                }
                uint32_t first = pyco::text::buffer_line_of(editor.buffer, begin);
                uint32_t last = pyco::text::buffer_line_of(editor.buffer, end > begin ? end - 1 : begin);
                if (last <= first)
                {
                    continue; // left on one line: there is nothing left to hide
                }
                list_push(&analysis->folds, _code_fold_lines_t{first, last});
            }
        }

        // Whatever the provider has published since the last look, and the acknowledgement that
        // lets the next analysis go out. The acknowledgement is the *published version*, read from
        // whichever of the two position-free queries the provider has: a provider with neither
        // publishes nothing this could ever wait for, so its calls are acknowledged as they are
        // made and the delay alone paces them.
        void _code_analysis_read(const code_document_t &document)
        {
            _code_document_t *state = document._state;
            if (!state || !state->analysis.provider)
            {
                return;
            }
            _code_analysis_t *analysis = &state->analysis;
            const pyco::text::language_provider_t *provider = analysis->provider;
            bool observable = false;
            uint64_t seen = 0;
            if (provider->diagnostics)
            {
                observable = true;
                const pyco::text::diagnostic_t *published = nullptr;
                uint64_t version = 0;
                uint32_t count = provider->diagnostics(provider->user_data, analysis->identity, &published, &version);
                seen = maximum(seen, version);
                if (version && version != analysis->published)
                {
                    _take_diagnostics(document, state, published, count, version);
                }
            }
            if (provider->fold_ranges)
            {
                observable = true;
                const pyco::text::fold_range_t *published = nullptr;
                uint64_t version = 0;
                uint32_t count = provider->fold_ranges(provider->user_data, analysis->identity, &published, &version);
                seen = maximum(seen, version);
                if (version && version != analysis->folds_published)
                {
                    _take_folds(document, state, published, count, version);
                }
            }
            if (provider->tokens)
            {
                // A layer's version acknowledges a send as a list's does: what the syntax layer answers
                // fast lets the next analysis go out while the semantic one is still being computed.
                observable = true;
                for (uint32_t layer = 0; layer < (uint32_t)pyco::text::token_layer_t::count; layer++)
                {
                    const pyco::text::token_span_t *spans = nullptr;
                    uint64_t version = 0;
                    provider->tokens(provider->user_data, analysis->identity, (pyco::text::token_layer_t)layer, &spans, &version);
                    seen = maximum(seen, version);
                    analysis->tokens_published[layer] = maximum(analysis->tokens_published[layer], version);
                }
            }
            if (analysis->outstanding && (!observable || seen >= analysis->sent))
            {
                // What was sent is what is acknowledged: no list reports a version later than one
                // it was handed, so this is `sent` for every provider, and the version every live
                // question is asked in from here.
                analysis->outstanding = false;
                analysis->acknowledged = analysis->sent;
            }
        }

        // ---- the request ------------------------------------------------------------------------

        // **A send is whole or not made**: the source, the edits' copy and the text's snapshot are had before
        // anything is marked sent, and the provider's answer is had too. Refused, said where, nothing is
        // marked and the version stays pending: the next look sends it.
        static bool _send(code_document_t *document, _code_document_t *state)
        {
            _code_analysis_t *analysis = &state->analysis;
            const pyco::text::language_provider_t *provider = analysis->provider;
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            allocator_t *allocator = state->allocator;
            // The version kept - its bridge from the text sent to now - before the provider is
            // called: a synchronous one publishes inside `analyse`, about exactly this text. A send is
            // a snapshot of the analysis's own source, whose bound is the window: an
            // answer about a version past it is that far gone.
            if (!_code_source_slot(*document, analysis->source))
            {
                analysis->source = _code_source_add(state, ANALYSIS_VERSIONS_HELD);
                if (!_code_source_slot(*document, analysis->source))
                {
                    return false; // its room refused, and said
                }
            }
            // The edits since the previous request, copied out of the journal: the records are the
            // buffer's own and are valid only until the next edit, and this request may be sitting
            // on a worker's queue for a second. `edits` null is "everything changed", which is what
            // a provider with no incremental path reads anyway.
            pyco::text::analysis_request_t request = {};
            const pyco::text::edit_record_t *records = nullptr;
            uint32_t count = 0;
            if (!analysis->everything && analysis->sent && pyco::text::buffer_edits_since(buffer, analysis->sent, &records, &count) && count)
            {
                pyco::text::edit_record_t *copy = allocate_array<pyco::text::edit_record_t>(allocator, count);
                if (!copy)
                {
                    set_error("ui: the room to send %u edit(s) to a code provider was refused: it is sent at the next look", count);
                    return false;
                }
                memcpy(copy, records, (size_t)count * sizeof(pyco::text::edit_record_t));
                request.edits = copy;
                request.edit_count = count;
            }
            code_snapshot_t snapshot = {};
            if (!take_code_snapshot(document, analysis->source, allocator, &snapshot))
            {
                free(allocator, (void *)request.edits, (size_t)request.edit_count * sizeof(pyco::text::edit_record_t)); // said by the snapshot
                return false;
            }
            request.document = analysis->identity;
            request.version = snapshot.version;
            request.allocator = allocator;
            request.text = snapshot.text; // the provider's now, freed with the request
            // Marked sent only once taken: a provider that could not take it has freed it and said why,
            // and the version stays pending - the next look sends it, as one whose own room was refused above.
            if (!provider->analyse(provider->user_data, request))
            {
                return false;
            }
            analysis->sent = request.version;
            analysis->outstanding = true;
            analysis->immediate = false; // the first look is out: what follows is a change, and waits
            analysis->pending = false;
            analysis->everything = false;
            return true;
        }

        // A version is let go once nothing the provider gives can be about it any more: every answer it
        // has - each token layer, the diagnostics, the fold ranges, and the live questions, which are
        // asked in the version acknowledged - has been published at that version or a later one, and
        // a provider's versions only move forward. And once the text it was from is gone (a whole
        // replacement ends every bridge). An answer the provider has that has published nothing yet
        // could still be about any version, so the window alone bounds them then.
        static void _release_versions(code_document_t *document, _code_document_t *state)
        {
            _code_analysis_t *analysis = &state->analysis;
            const pyco::text::language_provider_t *provider = analysis->provider;
            uint64_t oldest = UINT64_MAX;
            if (provider->tokens)
            {
                for (uint32_t layer = 0; layer < (uint32_t)pyco::text::token_layer_t::count; layer++)
                {
                    oldest = minimum(oldest, analysis->tokens_published[layer]);
                }
            }
            if (provider->diagnostics)
            {
                oldest = minimum(oldest, analysis->published);
            }
            if (provider->fold_ranges)
            {
                oldest = minimum(oldest, analysis->folds_published);
            }
            if (provider->hover || provider->definition || provider->completions || provider->signature)
            {
                oldest = minimum(oldest, analysis->acknowledged);
            }
            _code_source_release(document, analysis->source, oldest);
        }

        bool analyse_code(code_document_t *document, float64_t now, float64_t delay)
        {
            _code_document_t *state = document->_state; // a reader: with no state there is no provider to ask
            if (!state)
            {
                return false;
            }
            _code_analysis_t *analysis = &state->analysis;
            if (!analysis->provider || !analysis->provider->analyse)
            {
                return false;
            }
            _code_analysis_read(*document);
            _release_versions(document, state);
            const pyco::text::buffer_t &buffer = document->editor.buffer;
            if (analysis->settled != buffer.version)
            {
                analysis->settled = buffer.version;
                analysis->due = analysis->immediate ? now : now + (float64_t)(delay > 0.0 ? delay : (float64_t)ANALYSIS_DELAY);
                analysis->pending = true;
            }
            bool send = analysis->pending && now >= analysis->due && !analysis->outstanding && _send(document, state); // refused: still pending
            if (send)
            {
                _code_analysis_read(*document); // a synchronous provider published inside the call
            }
            _code_analysis_place(*document); // what was published, placed for the text as it is now
            return send;
        }

        // The frame time the document's debounce may send at - `due`, the very value `analyse_code`
        // judges by - or infinity where nothing waits on a time: no provider, no version waiting,
        // or one out that a provider's publication brings back (it wakes the loop as it
        // publishes, by its contract).
        float64_t _code_analysis_due(code_document_t *document)
        {
            _code_document_t *state = document->_state; // a reader: no state, no provider, nothing waits
            if (!state)
            {
                return (float64_t)INFINITY;
            }
            const _code_analysis_t &analysis = state->analysis;
            if (!analysis.provider || !analysis.provider->analyse || !analysis.pending || analysis.outstanding)
            {
                return (float64_t)INFINITY;
            }
            return analysis.due;
        }

        // ---- what the rest of the editor asks --------------------------------------------------------

        int32_t _code_diagnostic_first_at(const _code_document_t &state, uint32_t offset)
        {
            const list_t<_code_diagnostic_t> &list = state.analysis.diagnostics;
            uint32_t low = 0;
            uint32_t high = list.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (list.data[middle].begin < offset)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            // Two diagnostics may overlap, so the first one that *covers* the offset can begin
            // before it: step back over the ones that still reach it.
            while (low && list.data[low - 1].end > offset)
            {
                low--;
            }
            return low < list.length ? (int32_t)low : -1;
        }

        uint32_t code_document_diagnostics(const code_document_t &document, const pyco::text::diagnostic_t **out)
        {
            if (out)
            {
                *out = nullptr;
            }
            _code_document_t *state = document._state;
            if (!state || !state->analysis.provider)
            {
                return 0;
            }
            _code_analysis_read(document);
            _code_sync(document); // placed after the read: a publish taken here is placed here
            _code_analysis_t *analysis = &state->analysis;
            const pyco::text::buffer_t &buffer = document.editor.buffer;
            if (analysis->reported_version != buffer.version || analysis->reported_serial != analysis->serial)
            {
                // In bytes of the text as it is now, as everything placed is: a panel that shows a
                // line and a column asks the buffer for them, which is the only thing that knows.
                list_clear(&analysis->reported);
                for (uint32_t index = 0; index < analysis->diagnostics.length; index++)
                {
                    const _code_diagnostic_t &placed = analysis->diagnostics.data[index];
                    pyco::text::diagnostic_t reported = {};
                    reported.begin = placed.begin;
                    reported.end = placed.end;
                    reported.severity = placed.severity;
                    reported.message = placed.message;
                    reported.code = placed.code;
                    list_push(&analysis->reported, reported);
                }
                analysis->reported_version = buffer.version;
                analysis->reported_serial = analysis->serial;
            }
            if (out)
            {
                *out = analysis->reported.data;
            }
            return analysis->reported.length;
        }

        // **A diagnostic's lines are its bytes' lines**: the line its first byte is on to the line its
        // last byte is on - `end` is exclusive, so one ending at a line's line feed is not on the line
        // after - and a point's line alone. Said once, for the gutter's question and the minimap's
        // marks, which must agree.
        void _code_diagnostic_lines(const pyco::text::buffer_t &buffer, uint32_t begin, uint32_t end, uint32_t *first, uint32_t *last)
        {
            *first = pyco::text::buffer_line_of(buffer, begin);
            *last = end > begin ? pyco::text::buffer_line_of(buffer, end - 1) : *first;
        }

        bool code_line_diagnostic(const code_document_t &document, uint32_t line, pyco::text::diagnostic_t *out)
        {
            const pyco::text::diagnostic_t *list = nullptr;
            uint32_t count = code_document_diagnostics(document, &list);
            const pyco::text::buffer_t &buffer = document.editor.buffer;
            bool found = false;
            pyco::text::severity_t worst = pyco::text::severity_t::hint;
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t first = 0;
                uint32_t last = 0;
                _code_diagnostic_lines(buffer, list[index].begin, list[index].end, &first, &last);
                if (line < first || line > last)
                {
                    continue;
                }
                // Error over warning over the rest, which is the order a gutter draws in: one mark
                // per line, and it says the worst thing on it. The worst so far is kept here and
                // not read back from `out`, which a caller asking only "is there one" leaves null.
                if (!found || (uint32_t)list[index].severity < (uint32_t)worst)
                {
                    found = true;
                    worst = list[index].severity;
                    if (out)
                    {
                        *out = list[index];
                    }
                }
            }
            return found;
        }

        bool _code_provider_folds(const code_document_t &document)
        {
            return document._state && document._state->analysis.folds_answered;
        }

        bool _code_provider_folds_awaited(const code_document_t &document)
        {
            const _code_document_t *state = document._state;
            return state && state->analysis.provider && state->analysis.provider->fold_ranges && !state->analysis.folds_answered;
        }

        bool _code_provider_fold_range(const code_document_t &document, uint32_t line, uint32_t *last_line)
        {
            if (!document._state)
            {
                return false;
            }
            const list_t<_code_fold_lines_t> &folds = document._state->analysis.folds;
            for (uint32_t index = 0; index < folds.length; index++)
            {
                if (folds.data[index].first_line == line)
                {
                    if (last_line)
                    {
                        *last_line = folds.data[index].last_line;
                    }
                    return true;
                }
            }
            return false;
        }

        // ---- the live queries ---------------------------------------------------------------
        //
        // Diagnostics and fold ranges are *published* - the provider hands over a list and the
        // editor moves it forward. Hover, definition, completion and signature help are the other
        // shape: a question about a place, asked now. So they need the mapping the other way
        // round, because the place is in the text as it is and the provider's answer is about the
        // text it was given. `text::bridge_unmap` through the acknowledged version's bridge is that
        // direction, and `exact` is what tells the two kinds of question apart:
        //
        // - "What is this word?" - hover and definition - needs an exact preimage. A provider
        //   knows nothing about text that did not exist when it looked, and answering about the
        //   word next door is worse than answering nothing.
        // - "Where in the structure am I?" - completion and signature help - does not. The caret
        //   is inside what was just typed, by definition; the place the edit began is the right
        //   place to ask about, and the prefix is carried separately anyway.
        static bool _published_offset(const code_document_t &document, uint32_t offset, bool need_exact, uint32_t *at)
        {
            _code_document_t *state = document._state;
            if (!state || !state->analysis.provider)
            {
                return false;
            }
            const _code_sent_t *sent = _held(document, state->analysis.acknowledged);
            if (!sent)
            {
                return false; // nothing analysed yet, or no longer held: there is no text to ask about
            }
            bool exact = true;
            uint32_t was = 0;
            pyco::text::bridge_unmap(document.editor, sent->bridge, offset, &was, &exact);
            if (need_exact && !exact)
            {
                return false;
            }
            *at = minimum(was, sent->length); // a byte of the text the provider saw, which is where it can say a line and a column
            return true;
        }

        bool _code_asked_offset(const code_document_t &document, uint32_t offset, uint32_t *at, uint64_t *version)
        {
            if (!_published_offset(document, offset, false, at))
            {
                return false;
            }
            *version = document._state->analysis.acknowledged;
            return true;
        }

        bool _code_hover_at(const code_document_t &document, uint32_t offset, pyco::text::hover_t *out, allocator_t *scratch)
        {
            const pyco::text::language_provider_t *provider = code_provider(document);
            if (!provider || !provider->hover)
            {
                return false;
            }
            _code_analysis_read(document); // a provider that publishes from a worker hands its result over here
            uint32_t at = 0;
            if (!_published_offset(document, offset, true, &at))
            {
                return false;
            }
            uint64_t version = 0;
            return provider->hover(provider->user_data, document._state->analysis.identity, at, out, &version, scratch);
        }

        uint32_t _code_completions_at(const code_document_t &document, uint32_t offset, string_t prefix, pyco::text::completion_t *out, uint32_t capacity, allocator_t *scratch,
                                      uint64_t *version)
        {
            if (version)
            {
                *version = 0;
            }
            const pyco::text::language_provider_t *provider = code_provider(document);
            if (!provider || !provider->completions || !capacity)
            {
                return 0;
            }
            _code_analysis_read(document);
            uint32_t at = 0;
            if (!_published_offset(document, offset, false, &at))
            {
                return 0;
            }
            uint64_t answered = 0;
            uint32_t count = provider->completions(provider->user_data, document._state->analysis.identity, at, prefix, out, capacity, &answered, scratch);
            if (version)
            {
                *version = answered ? answered : document._state->analysis.acknowledged; // unversioned: the version it was asked in
            }
            return minimum(count, capacity);
        }

        bool _code_resolve(const code_document_t &document, uint64_t key, pyco::text::completion_t *out, uint64_t *version, allocator_t *scratch)
        {
            const pyco::text::language_provider_t *provider = code_provider(document);
            *version = 0;
            if (!provider || !provider->resolve || !key)
            {
                return false;
            }
            uint64_t answered = 0;
            if (!provider->resolve(provider->user_data, document._state->analysis.identity, key, out, &answered, scratch))
            {
                return false;
            }
            *version = answered ? answered : document._state->analysis.acknowledged;
            return true;
        }

        bool _code_answer_range(const code_document_t &document, uint64_t version, bool untouched, uint32_t *begin, uint32_t *end)
        {
            const _code_sent_t *sent = _held(document, version ? version : _code_acknowledged(document));
            if (!sent || *begin > *end || *end > sent->length)
            {
                return false;
            }
            if (untouched)
            {
                return pyco::text::bridge_map_untouched(document.editor, sent->bridge, begin, end);
            }
            uint32_t from = 0;
            uint32_t to = 0;
            if (!pyco::text::bridge_map(document.editor, sent->bridge, *begin, pyco::text::map_side_t::before, &from) ||
                !pyco::text::bridge_map(document.editor, sent->bridge, *end, pyco::text::map_side_t::after, &to))
            {
                return false;
            }
            *begin = from;
            *end = maximum(from, to);
            return true;
        }

        bool _code_signature_at(const code_document_t &document, uint32_t offset, pyco::text::signature_t *out, allocator_t *scratch)
        {
            const pyco::text::language_provider_t *provider = code_provider(document);
            if (!provider || !provider->signature)
            {
                return false;
            }
            _code_analysis_read(document);
            uint32_t at = 0;
            if (!_published_offset(document, offset, false, &at))
            {
                return false;
            }
            uint64_t version = 0;
            return provider->signature(provider->user_data, document._state->analysis.identity, at, out, &version, scratch);
        }

        uint64_t _code_acknowledged(const code_document_t &document)
        {
            return document._state ? document._state->analysis.acknowledged : 0;
        }

        uint64_t _code_analysis_serial(const code_document_t &document)
        {
            return document._state ? document._state->analysis.serial : 0;
        }

        // A definition, with the two answers a caller has to tell apart: a place in this document,
        // already moved to where it is *now*, and a place in another file, which is the app's to
        // open because a document is the app's.
        _code_definition_t _code_definition_at(const code_document_t &document, uint32_t offset, allocator_t *scratch)
        {
            _code_definition_t answer = {};
            const pyco::text::language_provider_t *provider = code_provider(document);
            if (!provider || !provider->definition)
            {
                return answer;
            }
            _code_analysis_read(document);
            uint32_t at = 0;
            if (!_published_offset(document, offset, true, &at))
            {
                return answer;
            }
            pyco::text::location_t location = {};
            uint64_t version = 0;
            if (!provider->definition(provider->user_data, document._state->analysis.identity, at, &location, &version, scratch))
            {
                return answer;
            }
            answer.found = true;
            answer.position = location.position;
            if (location.path && location.path[0])
            {
                answer.path = location.path; // another file's line and column, which are the app's
                return answer;
            }
            // In this document, so it is placed like every other answer: into an offset in the
            // text the provider saw, and then forward through that version's bridge to the present.
            const _code_sent_t *sent = _held(document, version ? version : document._state->analysis.acknowledged);
            uint32_t now = 0;
            if (!sent || !pyco::text::bridge_map(document.editor, sent->bridge, minimum(location.offset, sent->length), pyco::text::map_side_t::before, &now))
            {
                answer.found = false;
                return answer;
            }
            answer.local = true;
            answer.offset = minimum(now, pyco::text::buffer_length(document.editor.buffer));
            return answer;
        }

        // ---- the two popups ------------------------------------------------------------------
        //
        // Hover and signature help are both a `popup` layer over the view that leaves the keyboard where it is, and both
        // are the component's rather than `ui::tooltip`'s: the anchor is a *word* or a *caret*, neither of which is an
        // element, and the dwell is measured against the word rather than against the item. `item_t::hover_time` is "hot
        // without a break", and a pointer sliding along a line never breaks it - so it would reach the delay for a word it
        // has only just arrived at, which is the one thing a hover must not do. **A popup, not a tooltip** (B8): what a
        // provider answered may be long and may hold the app's links, so it is hit - its wheel scrolls it, its links are
        // pressed - and the pointer may go into it.

        constexpr float32_t CODE_TOOLTIP_GAP = 6.0f;
        constexpr float32_t CODE_TOOLTIP_MEASURE_EM = 30.0f; // a hover that runs the width of the display is not a hover
        constexpr const char *CODE_HOVER_LAYER = "hover";
        constexpr const char *CODE_SIGNATURE_LAYER = "signature";

        // The tallest a popup stands, points: CODE_POPUP_MAXIMUM_HEIGHT_EM, and never more than half the window.
        static float32_t _code_popup_cap(builder_t builder)
        {
            _metrics_t metrics = _metrics(builder);
            return maximum(minimum(metrics.font_size * CODE_POPUP_MAXIMUM_HEIGHT_EM, frame_size(builder).y * 0.5f), metrics.font_size);
        }

        static box_t _code_tooltip_box(builder_t builder, const char *name)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            box_t sheet = {};
            sheet.id = name;
            sheet.width = fit(0.0f, metrics.font_size * CODE_TOOLTIP_MEASURE_EM);
            sheet.height = fit(0.0f, _code_popup_cap(builder)); // taller content scrolls inside it
            sheet.direction = direction_t::column;
            sheet.gap = points(metrics.spacing_y);
            sheet.padding = edges(metrics.padding_x, metrics.spacing_y);
            sheet.overflow = overflow_t::scroll_y;
            sheet.scrollbars = true;
            sheet.style.fill = solid(tokens.background_raised);
            sheet.style.border = solid(tokens.border);
            sheet.style.border_width = points(maximum(metrics.border_width, 1.0f));
            sheet.style.corner_radius = corners(metrics.corner_radius);
            if (tokens.shadow.a > 0.0f)
            {
                sheet.style.shadow = {.blur = points(12.0f), .offset = {0.0f, 3.0f}, .color = tokens.shadow};
            }
            return sheet;
        }

        // What the popup's content is handed (`code_popup_t`): the points it has across - the measure less the padding -
        // and down before it scrolls.
        static code_popup_t _code_popup_room(builder_t builder, code_popup_kind_t kind)
        {
            _metrics_t metrics = _metrics(builder);
            code_popup_t popup = {};
            popup.kind = kind;
            popup.width = metrics.font_size * CODE_TOOLTIP_MEASURE_EM - metrics.padding_x * 2.0f;
            popup.maximum_height = maximum(_code_popup_cap(builder) - metrics.spacing_y * 2.0f, 0.0f);
            return popup;
        }

        // A provider's text cut to CODE_POPUP_DOCUMENTATION_BYTES, back to the start of the UTF-8 sequence the cut falls
        // in: a stranger's, bounded before anything lays it out or an app is handed it. No bytes, no text.
        static string_t _code_popup_cut(string_t text)
        {
            if (!text.data || !text.length)
            {
                return {};
            }
            if (text.length <= CODE_POPUP_DOCUMENTATION_BYTES)
            {
                return text;
            }
            uint32_t end = CODE_POPUP_DOCUMENTATION_BYTES;
            while (end > 0 && ((uint8_t)text.data[end] & 0xC0) == 0x80)
            {
                end--; // a continuation byte: the cut goes before its sequence
            }
            return {text.data, end};
        }

        // Plain paragraphs, one leaf each rather than one leaf with blank lines in it: the seam says a provider's text is
        // "several paragraphs separated by blank lines", and this is what that means on a sheet - the gap between them is
        // the sheet's, so it reads like the two or three things it is rather than like one block with holes.
        static void _code_popup_paragraphs(builder_t builder, string_t text, float32_t measure, const char *name)
        {
            uint32_t at = 0;
            uint32_t paragraph = 0;
            while (at < text.length)
            {
                uint32_t end = at;
                while (end + 1 < text.length && !(text.data[end] == '\n' && text.data[end + 1] == '\n'))
                {
                    end++;
                }
                end = end + 1 < text.length ? end : text.length;
                string_t line = {text.data + at, end - at};
                if (line.length)
                {
                    ui::text(builder, line, {.wrap = pyco::text::wrap_t::word, .width = fit(0.0f, measure), .id = name, .key = paragraph + 1});
                }
                paragraph++;
                at = end + 2 <= text.length ? end + 2 : text.length;
            }
        }

        // The provider's part of a popup: the app's when it asks and declares something, else plain paragraphs. Each
        // kind's text drawn plain is listed here, so a kind added to `code_popup_kind_t` is named by -Wswitch.
        static void _code_popup_content(_code_frame_t *frame, const code_popup_t &popup)
        {
            builder_t builder = frame->builder;
            if (frame->options.popup && frame->options.popup(frame->options.popup_user_data, builder, popup))
            {
                return;
            }
            switch (popup.kind)
            {
            case code_popup_kind_t::hover:
                _code_popup_paragraphs(builder, popup.hover->text, popup.width, "hover");
                break;
            case code_popup_kind_t::signature:
                _code_popup_paragraphs(builder, popup.signature->parameter_documentation, popup.width, "parameter");
                _code_popup_paragraphs(builder, popup.signature->documentation, popup.width, "documentation");
                break;
            }
        }

        // Is the pointer inside the layer's sheet, as the last solve placed it? The sheet is named after its layer.
        static bool _code_pointer_in_layer(builder_t builder, uint64_t layer)
        {
            element_result_t sheet = element_result(builder, layer);
            if (!sheet.present || sheet.hidden)
            {
                return false;
            }
            vector2_t at = pointer(builder) * scale(builder); // the window's pixels, which the sheet's rectangle is in
            return at.x >= sheet.rectangle.x && at.y >= sheet.rectangle.y && at.x < sheet.rectangle.x + sheet.rectangle.width && at.y < sheet.rectangle.y + sheet.rectangle.height;
        }

        // The hover's content, in the order a person needs it: what is *wrong* first, because a
        // squiggle is why they are looking, and what the thing *is* after it.
        static bool _hover_content(_code_frame_t *frame, uint32_t begin, uint32_t end, string_t *message, pyco::text::severity_t *severity, pyco::text::hover_t *answer, bool *uncolored)
        {
            bool any = false;
            // Past the token bound, the hover says why the text is plain - its first line.
            uint32_t stops = 0;
            uint32_t line = pyco::text::buffer_line_of(frame->document->editor.buffer, begin);
            *uncolored = _code_color_stops(*frame->document, line, &stops) && begin >= stops;
            _code_document_t *state = frame->document->_state;
            if (state)
            {
                int32_t index = _code_diagnostic_first_at(*state, begin);
                const list_t<_code_diagnostic_t> &list = state->analysis.diagnostics;
                for (uint32_t at = index < 0 ? list.length : (uint32_t)index; at < list.length && list.data[at].begin < end; at++)
                {
                    if (list.data[at].end > begin && (!any || (uint32_t)list.data[at].severity < (uint32_t)*severity))
                    {
                        *message = list.data[at].message;
                        *severity = list.data[at].severity;
                        any = true;
                    }
                }
            }
            bool answered = _code_hover_at(*frame->document, begin, answer, _code_scratch());
            answer->text = answered ? _code_popup_cut(answer->text) : string_t{};
            return any || answer->text.length || *uncolored;
        }

        // The hover layer. Everything about *where* it is comes from the caller - the word and its
        // rectangle in the view's own points from its top-left - because that geometry is the view's and lives in view.cpp;
        // everything about *whether* is here.
        void _code_hover_layer(_code_frame_t *frame, bool over_word, uint32_t word_begin, uint32_t word_end, rectangle_t word_box)
        {
            _code_view_state_t *state = frame->state;
            _code_hover_t *hover = &state->hover;
            builder_t builder = frame->builder;
            uint64_t layer = child_id(frame->id, CODE_HOVER_LAYER);
            bool open_now = is_open(builder, layer);
            if (hover->open && hover->seen && !open_now)
            {
                // Open last frame and shut now, and not by this code, which clears `open` as it closes: the core closed
                // it - Escape, or a press outside. It stays shut until the pointer leaves the word.
                hover->dismissed = true;
                hover->from_caret = false;
            }
            hover->seen = open_now;
            if (frame->options.no_hover || frame->disabled)
            {
                over_word = false;
                hover->from_caret = false;
            }
            if (hover->from_caret)
            {
                // **A keyboard hover ends when the caret leaves its word, or the document is edited** (B8): it is a popup
                // over the text that takes the pointer, and one left hanging at a caret that moved away - or about a word
                // an edit may have made another - is in the way. Shut at once: it was never the pointer's, so no grace.
                uint32_t caret = pyco::text::editor_caret(frame->document->editor, frame->view->carets, 0).head;
                if (caret < hover->word_begin || caret > hover->word_end || frame->document->editor.buffer.version != hover->from_version)
                {
                    hover->from_caret = false;
                    hover->open = false;
                    hover->dwelling = false;
                }
            }
            if (hover->from_caret)
            {
                // Asked for from the keyboard: it is about the caret's word and it stays while the
                // caret is in it. A pointer resting somewhere else does not take it over - and
                // the anchor is the caret's own rectangle, because there is no pointer to take one
                // from and `{}` would hang the tooltip in the window's top-left corner.
                over_word = true;
                word_begin = hover->word_begin;
                word_end = hover->word_end;
                word_box = _code_caret_local(frame);
            }
            bool on_shown = over_word && word_begin == hover->shown_begin && word_end == hover->shown_end;
            bool same = over_word && hover->dwelling && word_begin == hover->word_begin && word_end == hover->word_end;
            if (!over_word)
            {
                hover->dwelling = false;
            }
            else if (!same)
            {
                // A different word is a different question, so the dwell starts again. This is the
                // whole reason the timer is here and not `item_t::hover_time`.
                hover->dwelling = true;
                hover->since = frame->now;
                hover->word_begin = word_begin;
                hover->word_end = word_end;
            }
            float64_t hover_at = hover->since + (float64_t)HOVER_DELAY; // the dwell's end: judged and asked as one
            bool ready = hover->dwelling && !hover->dismissed && (hover->from_caret || frame->now >= hover_at);
            if (hover->dwelling && !hover->dismissed && !ready)
            {
                // **The dwell asks for the frame it is reached in**: a pointer at
                // rest on a word sends nothing, and the layer is that frame's `open`, which lands at
                // its `end` and brings the frame that draws it.
                request_frame_at(builder, hover_at, frame->options.source);
            }
            // **What the popup is about** (B8): the dwelled word once its dwell is reached; until then, the word it
            // already shows, kept while the pointer is on it or inside the popup - its text read, scrolled, a link
            // pressed - and for CODE_HOVER_LEAVE_SECONDS after it left for anywhere else, the way into it.
            bool about = ready;
            if (ready)
            {
                hover->shown_begin = hover->word_begin;
                hover->shown_end = hover->word_end;
                hover->shown_box = word_box;
                hover->left_at = 0.0;
            }
            else if (hover->open && !hover->dismissed)
            {
                about = on_shown || _code_pointer_in_layer(builder, layer);
                if (about)
                {
                    hover->left_at = 0.0;
                }
                else
                {
                    if (hover->left_at <= 0.0)
                    {
                        hover->left_at = frame->now;
                    }
                    float64_t until = hover->left_at + (float64_t)CODE_HOVER_LEAVE_SECONDS;
                    about = frame->now < until;
                    if (about)
                    {
                        request_frame_at(builder, until, frame->options.source);
                    }
                }
            }
            string_t message = {};
            pyco::text::severity_t severity = pyco::text::severity_t::hint;
            pyco::text::hover_t answer = {};
            bool uncolored = false;
            // **Never over an open menu but its own** (kept from when it was a tooltip): withheld, it is
            // shut, and the dwell still running brings it back once the menu closes.
            bool wanted = about && !layer_withheld_by_menu(builder) && _hover_content(frame, hover->shown_begin, hover->shown_end, &message, &severity, &answer, &uncolored);
            hover->open = wanted;
            if (hover->dismissed && !on_shown)
            {
                // The pointer left the word it was dismissed on - cleared after this frame's answer, so the frame of the
                // dismissal shuts the popup whatever the pointer is over, rather than keeping it for the way into it.
                hover->dismissed = false;
            }
            if (!wanted)
            {
                hover->left_at = 0.0;
            }
            word_box = hover->shown_box;
            if (wanted && !open_now)
            {
                open(builder, layer,
                     {.kind = layer_kind_t::popup,
                      .anchor_id = frame->id,
                      .anchor_point = {word_box.x, word_box.y},
                      .at_point = true,
                      .placement = {.side = side_t::below, .align = alignment_t::start, .gap = CODE_TOOLTIP_GAP},
                      .focus = layer_focus_t::leave});
            }
            else if (!wanted && open_now)
            {
                close(builder, layer);
            }
            if (!wanted)
            {
                return;
            }
            floating_options_t placed = {};
            placed.kind = layer_kind_t::popup;
            placed.anchor_id = frame->id; // the word's point of the view: the layer rides it
            placed.anchor_point = {word_box.x, word_box.y + word_box.height};
            placed.at_point = true;
            placed.placement = {.side = side_t::below, .align = alignment_t::start, .gap = CODE_TOOLTIP_GAP};
            placed.focus = layer_focus_t::leave;
            if (!begin_floating(builder, layer, _code_tooltip_box(builder, CODE_HOVER_LAYER), placed))
            {
                return;
            }
            code_popup_t popup = _code_popup_room(builder, code_popup_kind_t::hover);
            const theme_t &tokens = *frame->tokens;
            if (uncolored)
            {
                const char *said = format(builder, "Colored to its first %u bytes: past them a line this long is drawn plain.", pyco::text::highlighter_bound(frame->document->highlighter));
                ui::text(builder, string(said), {.wrap = pyco::text::wrap_t::word, .width = fit(0.0f, popup.width), .style = {.text = solid(tokens.text_muted)}, .id = "uncolored"});
                if (message.length || answer.text.length)
                {
                    separator(builder);
                }
            }
            if (message.length)
            {
                color_t color = severity == pyco::text::severity_t::error ? tokens.error : (severity == pyco::text::severity_t::warning ? tokens.warning : tokens.text_muted);
                ui::text(builder, message, {.wrap = pyco::text::wrap_t::word, .width = fit(0.0f, popup.width), .style = {.text = solid(color)}, .id = "problem"});
            }
            if (answer.text.length)
            {
                if (message.length)
                {
                    separator(builder);
                }
                popup.hover = &answer;
                _code_popup_content(frame, popup);
            }
            end_floating(builder);
        }

        // Signature help: a popup *above* the caret, because it is about the call the caret is
        // inside and must not sit on top of what is being typed. It is asked again every frame the
        // caret or the text moved, and it closes the moment the answer is no - which is what "the
        // caret left the call" is, said by the only side that knows where the call ends. Escape or
        // a press outside it and the view (the core's popup rule) ends it too.
        void _code_signature_layer(_code_frame_t *frame)
        {
            _code_view_state_t *state = frame->state;
            builder_t builder = frame->builder;
            uint64_t layer = child_id(frame->id, CODE_SIGNATURE_LAYER);
            bool open_now = is_open(builder, layer);
            if (state->signature_open && state->signature_seen && !open_now)
            {
                state->signature_open = false; // the core closed it
            }
            state->signature_seen = open_now;
            pyco::text::signature_t answer = {};
            bool wanted = false;
            if (state->signature_open && !frame->disabled && !frame->options.no_hover)
            {
                uint32_t caret = pyco::text::editor_caret(frame->document->editor, frame->view->carets, 0).head;
                wanted = _code_signature_at(*frame->document, caret, &answer, _code_scratch()) && answer.text.length;
            }
            state->signature_open = wanted;
            // Never over an open menu but its own: kept wanted, and shown again once the menu closes.
            wanted = wanted && !layer_withheld_by_menu(builder);
            rectangle_t caret_box = _code_caret_local(frame);
            if (wanted && !open_now)
            {
                open(builder, layer,
                     {.kind = layer_kind_t::popup,
                      .anchor_id = frame->id,
                      .anchor_point = {caret_box.x, caret_box.y},
                      .at_point = true,
                      .placement = {.side = side_t::above, .align = alignment_t::start, .gap = CODE_TOOLTIP_GAP},
                      .focus = layer_focus_t::leave});
            }
            else if (!wanted && open_now)
            {
                close(builder, layer);
                state->signature_seen = false; // closed here, not by the core
            }
            if (!wanted)
            {
                return;
            }
            floating_options_t placed = {};
            placed.kind = layer_kind_t::popup;
            placed.anchor_id = frame->id; // the caret's point of the view
            placed.anchor_point = {caret_box.x, caret_box.y};
            placed.at_point = true;
            placed.placement = {.side = side_t::above, .align = alignment_t::start, .gap = CODE_TOOLTIP_GAP};
            placed.focus = layer_focus_t::leave;
            if (!begin_floating(builder, layer, _code_tooltip_box(builder, CODE_SIGNATURE_LAYER), placed))
            {
                return;
            }
            // One paragraph with one run: the active parameter is a byte range of the signature's
            // own text, so lighting it is a run and not a second element - the same reason a
            // completion row's matched characters are runs.
            allocator_t *scratch = _code_scratch();
            pyco::text::layout_options_t options = {};
            pyco::text::paragraph_t paragraph = pyco::text::layout(frame->text, frame->style, answer.text, options, scratch);
            float32_t width = paragraph.size.x / frame->scale;
            float32_t height = paragraph.size.y / frame->scale;
            box_t line = {};
            line.id = "signature";
            line.width = fixed(width);
            line.height = fixed(height);
            element_t element = ui::box(builder, line);
            text_run_t run = {};
            bool lit = _code_signature_run(answer, &run.byte_begin, &run.byte_end);
            if (lit)
            {
                run.paint = solid(frame->tokens->accent);
            }
            add_text(element_render(builder, element), paragraph, {0.0f, 0.0f}, solid(frame->tokens->text), lit ? &run : nullptr, lit ? 1u : 0u);
            // The documentation under the line (B8): the active parameter's, then the signature's own, each cut.
            answer.documentation = _code_popup_cut(answer.documentation);
            answer.parameter_documentation = _code_popup_cut(answer.parameter_documentation);
            if (answer.documentation.length || answer.parameter_documentation.length)
            {
                separator(builder);
                code_popup_t popup = _code_popup_room(builder, code_popup_kind_t::signature);
                popup.signature = &answer;
                _code_popup_content(frame, popup);
            }
            end_floating(builder);
        }

        // **The active parameter's bytes, from a range a provider handed out**: a provider is outside code
        // - the shaders' own, an app's, a language server's - so its range is outside bytes. Each end is clamped to the text
        // and moved back to the start of the UTF-8 sequence it falls in; a range that is then empty, or whose end comes
        // before its begin, lights nothing. A run is never handed to the renderer out of its text or out of order.
        bool _code_signature_run(const pyco::text::signature_t &answer, uint32_t *byte_begin, uint32_t *byte_end)
        {
            *byte_begin = 0;
            *byte_end = 0;
            if (!answer.parameter_count || !answer.text.data)
            {
                return false;
            }
            uint32_t active = minimum(answer.active_parameter, minimum(answer.parameter_count, (uint32_t)PYCO_COUNT_OF(answer.parameters)) - 1);
            uint32_t begin = minimum(answer.parameters[active].begin.column, answer.text.length);
            uint32_t end = minimum(answer.parameters[active].end.column, answer.text.length);
            while (begin > 0 && begin < answer.text.length && ((uint8_t)answer.text.data[begin] & 0xC0) == 0x80)
            {
                begin--; // inside a sequence: from its first byte
            }
            while (end > 0 && end < answer.text.length && ((uint8_t)answer.text.data[end] & 0xC0) == 0x80)
            {
                end--;
            }
            if (end <= begin)
            {
                return false;
            }
            *byte_begin = begin;
            *byte_end = end;
            return true;
        }

        // The provider's token layers for this frame, read where they lie: each
        // layer's spans and the bridge of the version they were published for. A version no longer
        // held - older than the window, or about a text replaced since - gives the layer nothing to
        // draw until it publishes again; there is nothing to say about it.
        void _code_tokens_read(_code_frame_t *frame)
        {
            frame->layered = false;
            for (uint32_t layer = 0; layer < (uint32_t)pyco::text::token_layer_t::count; layer++)
            {
                frame->layers[layer] = {};
            }
            _code_document_t *state = frame->document->_state;
            if (!state || !state->analysis.provider || !state->analysis.provider->tokens || frame->disabled)
            {
                return; // a disabled view draws in one dimmed paint: colors would read as enabled
            }
            for (uint32_t layer = 0; layer < (uint32_t)pyco::text::token_layer_t::count; layer++)
            {
                frame->layered = _code_layer_of(*frame->document, (pyco::text::token_layer_t)layer, &frame->layers[layer]) || frame->layered;
            }
        }

        bool _code_layer_of(const code_document_t &document, pyco::text::token_layer_t layer, _code_layer_read_t *out)
        {
            *out = {};
            const _code_document_t *state = document._state;
            if (!state || !state->analysis.provider || !state->analysis.provider->tokens)
            {
                return false;
            }
            const _code_analysis_t &analysis = state->analysis;
            const pyco::text::language_provider_t *provider = analysis.provider;
            const pyco::text::token_span_t *spans = nullptr;
            uint64_t version = 0;
            uint32_t count = provider->tokens(provider->user_data, analysis.identity, layer, &spans, &version);
            if (!count || !spans || !version)
            {
                return false;
            }
            const _code_sent_t *sent = _held(document, version);
            if (!sent)
            {
                return false;
            }
            *out = {spans, count, sent->bridge, version};
            return true;
        }
    } // namespace ui
} // namespace pyco
