// view.cpp - the code editor's view.
//
// One `virtual_item`: the container is the item, so it holds the keyboard, the OS text input
// session and the pointer, and its rows are declared inside the solve from the viewport it is
// handed. That is what makes the view's cost the viewport's rather than the document's - the
// visible lines are laid out, the visible lines are tokenised, the highlighter's frontier moves
// by a budget, and the line map that turns a line into a row is a prefix structure the edit
// journal moves. Nothing here walks the document.
//
// The order of one call is the order the answers become available. The input this frame resolved
// is read *before* the item is declared (`interaction` answers for the box a control is about to
// declare, chords, typed text and pointer included), so the edits it causes are in the map by the
// time the container's content extent is computed - which is the one number the solver takes
// before the callback runs, and the one a caret revealed onto a line that has just been created
// would otherwise be clamped short by.

#include "internal.h"
#include <math.h>   // floor
#include <string.h> // strlen, memcpy: the section door's name into its entry

namespace pyco
{
    namespace ui
    {
        static allocator_t *g_code_scratch; // a case's, or null

        allocator_t *_code_scratch() { return g_code_scratch ? g_code_scratch : allocator_temporary(); }

        void _code_scratch_set(allocator_t *allocator) { g_code_scratch = allocator; }

        constexpr float32_t CODE_TEXT_PADDING = 6.0f; // points between the gutter and the first glyph
        constexpr float32_t CODE_REVEAL_ROWS = 2.0f;  // rows kept between the caret and the edge it was revealed to
        constexpr uint32_t MAXIMUM_CODE_CHORDS = 160; // the multi-line keymap, the editor's own table, and Escape when there are several carets

        // ---- the state ------------------------------------------------------------------------

        static void _release_view(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data);
            _code_view_state_t *view = (_code_view_state_t *)value;
            allocator_t *made = view->lines ? view->lines->allocator : nullptr; // every structure of the view was had from it (_code_view_made)
            if (view->lines)
            {
                allocator_t *cache_allocator = view->lines->allocator; // the one the cache was made with, which it keeps
                pyco::text::line_cache_free(view->lines);
                free(cache_allocator, view->lines, sizeof(*view->lines));
            }
            _line_map_free(&view->map);
            if (view->find_walk)
            {
                allocator_t *walk_allocator = view->find_walk->matches.allocator; // the one the walk was made with, which its list keeps
                list_free(&view->find_walk->matches);
                pyco::text::regex_scratch_free(&view->find_walk->scratch);
                pyco::text::regex_scratch_free(&view->find_walk->side_scratch);
                pyco::text::regex_free(&view->find_walk->regex);
                free(walk_allocator, view->find_walk, sizeof(*view->find_walk));
            }
            if (view->brackets)
            {
                free(view->brackets->allocator, view->brackets, sizeof(*view->brackets));
            }
            if (view->occurrences)
            {
                allocator_t *occurrences_allocator = view->occurrences->matches.allocator; // the one the list was made with, which it keeps
                list_free(&view->occurrences->matches);
                free(occurrences_allocator, view->occurrences, sizeof(*view->occurrences));
            }
            if (view->link.answer)
            {
                free(view->link.answer->allocator, view->link.answer, sizeof(*view->link.answer));
            }
            if (view->row_starts)
            {
                allocator_t *starts_allocator = view->row_starts->known.allocator; // the one the list was made with, which it keeps
                _code_row_starts_free(view->row_starts);
                free(starts_allocator, view->row_starts, sizeof(*view->row_starts));
            }
            if (view->wraps)
            {
                allocator_t *wraps_allocator = view->wraps->allocator; // the one it was made with, which it keeps
                _code_wraps_free(view->wraps);
                free(wraps_allocator, view->wraps, sizeof(*view->wraps));
            }
            list_free(&view->sections);
            if (view->record)
            {
                free(made, view->record, sizeof(*view->record));
            }
            list_free(&view->markers);
            list_free(&view->change_sources);
            list_free(&view->style_sources);
            list_free(&view->remote_carets);
            list_free(&view->lanes);
            list_free(&view->washes);
            list_free(&view->declared_sections);
            list_free(&view->pinned_heads);
            list_free(&view->pinned_quiet);
            list_free(&view->fold_heads);
        }

        // Everything derived, taken back to where a new entry starts - **in place**: the entry this
        // frame writes is a copy, and the one the store still holds until `end` points at the same
        // caches, so they are emptied and kept rather than freed; the release hook is still their
        // one owner. Then the next steps build them as for a view seen for the first time.
        // **A view's state had whole or not at all**: every structure it keeps, each asked before the first is
        // the view's. Refused, what was had is let go, it is said, and the state is as it was - unmade.
        static bool _code_view_made(_code_view_state_t *state, allocator_t *allocator)
        {
            pyco::text::line_cache_t *lines = allocate_struct<pyco::text::line_cache_t>(allocator);
            _code_find_walk_t *find_walk = allocate_struct<_code_find_walk_t>(allocator);
            _code_brackets_t *brackets = allocate_struct<_code_brackets_t>(allocator);
            _code_occurrences_t *occurrences = allocate_struct<_code_occurrences_t>(allocator);
            _code_link_answer_t *answer = allocate_struct<_code_link_answer_t>(allocator);
            _code_row_starts_t *row_starts = allocate_struct<_code_row_starts_t>(allocator);
            _code_wraps_t *wraps = allocate_struct<_code_wraps_t>(allocator);
            _code_frame_t *record = allocate_struct<_code_frame_t>(allocator);
            if (!lines || !find_walk || !brackets || !occurrences || !answer || !row_starts || !wraps || !record)
            {
                free(allocator, lines, sizeof(*lines));
                free(allocator, find_walk, sizeof(*find_walk));
                free(allocator, brackets, sizeof(*brackets));
                free(allocator, occurrences, sizeof(*occurrences));
                free(allocator, answer, sizeof(*answer));
                free(allocator, row_starts, sizeof(*row_starts));
                free(allocator, wraps, sizeof(*wraps));
                free(allocator, record, sizeof(*record));
                set_error("ui: code_editor: the room for a view's state was refused: it is declared empty this frame");
                return false;
            }
            state->record = record;
            state->lines = lines;
            pyco::text::line_cache_init(state->lines, allocator, 0);
            _line_map_init(&state->map, allocator);
            state->find_walk = find_walk;
            list_init(&state->find_walk->matches, allocator, 16);
            state->brackets = brackets;
            state->brackets->allocator = allocator;
            state->occurrences = occurrences;
            list_init(&state->occurrences->matches, allocator, 16);
            state->link.answer = answer;
            state->link.answer->allocator = allocator;
            state->row_starts = row_starts;
            _code_row_starts_init(state->row_starts, allocator);
            state->wraps = wraps;
            _code_wraps_init(state->wraps, allocator);
            list_init(&state->sections, allocator, 4); // what this view has added to the map's totals, a handful at most
            list_init(&state->markers, allocator);
            list_init(&state->change_sources, allocator);
            list_init(&state->style_sources, allocator);
            list_init(&state->remote_carets, allocator);
            list_init(&state->lanes, allocator);
            list_init(&state->washes, allocator);
            list_init(&state->declared_sections, allocator);
            list_init(&state->pinned_heads, allocator);
            list_init(&state->pinned_quiet, allocator);
            list_init(&state->fold_heads, allocator);
            return true;
        }

        static void _code_view_restart(_code_view_state_t *state, uint64_t serial)
        {
            allocator_t *allocator = state->lines->allocator;
            pyco::text::line_cache_free(state->lines);
            pyco::text::line_cache_init(state->lines, allocator, 0);
            _line_map_reset(&state->map, 0);
            _code_find_walk_t *walk = state->find_walk;
            list_clear(&walk->matches);
            walk->built_key = 0;
            walk->watermark = 0;
            walk->scanned = 0;
            walk->complete = false;
            walk->overflowed = false;
            walk->widget = {};   // another view's asks, follow and search are none of this one's
            walk->regex_key = 0; // another view's query: compiled again, the program kept until then is freed there
            walk->searching = false;
            walk->regex_refused = false;
            walk->notice[0] = 0;
            _code_occurrences_t *occurrences = state->occurrences;
            list_clear(&occurrences->matches);
            occurrences->word[0] = 0;
            occurrences->version = 0;
            occurrences->begin = occurrences->end = 0;
            _code_brackets_t *brackets = state->brackets;
            brackets->version = brackets->carets = brackets->serial = 0;
            brackets->frontier = brackets->bound = brackets->open = brackets->close = 0;
            brackets->found = brackets->known = false;
            _code_link_answer_t *answer = state->link.answer;
            answer->begin = answer->end = 0;
            answer->version = answer->acknowledged = answer->serial = 0;
            answer->answered = answer->known = false;
            state->link.drawn_begin = state->link.drawn_end = 0;
            _code_row_starts_clear(state->row_starts);
            _code_wraps_clear(state->wraps);
            list_clear(&state->sections);
            state->section_hash = 0;
            state->buffer_watermark = 0;
            state->fold_version = 0;
            state->widest = 0.0f;
            state->column_known = false; // another view's count, of maybe another document
            state->dragging = false;
            state->drag_kind = 0;
            state->fold_request = 0;
            state->minimap_grab = 0.0f;
            state->completion = {};
            state->hover = {};
            state->signature_open = false;
            state->signature_seen = false;
            state->pushed = {};
            state->serial = serial;
        }

        static state_kind_t _code_kind(context_t owner)
        {
            return register_state(owner, "ui.code_editor", sizeof(_code_view_state_t), alignof(_code_view_state_t), state_lifetime_t::while_declared, _release_view, nullptr);
        }

        // ---- what one call resolves -------------------------------------------------------------

        static uint32_t _digits(uint32_t value)
        {
            uint32_t digits = 1;
            while (value >= 10)
            {
                value /= 10;
                digits++;
            }
            return digits;
        }

        // One of the options' arrays copied for the frame's record. The record the solve reads is
        // by value and these have to be too: the callback runs inside `end`, long after
        // `code_editor` returned, and an app builds its markers, its lanes and its panes inline -
        // which is how every app builds them - so what it handed over is a dead stack frame by
        // then. Every array the options carry goes through here, so a new one cannot be the one
        // that was forgotten (the sections were, once, and the gallery crashed on them).
        // Copied into the view's own lists, reused frame to frame, so at rest nothing is
        // allocated. **Refused, the array is not the frame's**: said, its count 0 and the frame marked refused, so what
        // it would have declared - a lane, a section and the fields in it - is kept by the store, not released.
        template <typename item_t>
        static const item_t *_kept_copy(builder_t builder, list_t<item_t> *kept, const item_t *items, uint32_t *count)
        {
            list_clear(kept);
            if (!items || !*count)
            {
                return nullptr;
            }
            if (!list_reserve(kept, *count))
            {
                set_error("ui: code_editor: the room to keep %u option entries for the frame was refused: they are left out of it", *count);
                mark_refused(builder);
                *count = 0;
                return nullptr;
            }
            for (uint32_t index = 0; index < *count; index++)
            {
                list_push(kept, items[index]); // within the room reserved above
            }
            return kept->data;
        }

        // What a toggle draws as in the view's next frame: the person's, over the caller's option -
        // until the caller changes the option, which `seen` differing from it says, and the option
        // wins. Pure, so the frame and `code_command_checked` give one answer; the frame then
        // brings `seen` up to the option, which a question never does.
        static bool _code_toggled(bool value, bool toggled, bool seen, bool option) { return toggled && seen == option ? value : option; }

        static _code_frame_t _resolve(builder_t builder, code_document_t *document, code_view_t *view, const code_editor_options_t &options, _code_view_state_t *state)
        {
            context_t owner = context(builder);
            _code_frame_t frame = {};
            frame.builder = builder;
            frame.document = document;
            frame.view = view;
            frame.state = state;
            frame.options = options;
            frame.options.markers = _kept_copy(builder, &state->markers, options.markers, &frame.options.marker_count);
            frame.options.change_sources = _kept_copy(builder, &state->change_sources, options.change_sources, &frame.options.change_source_count);
            frame.options.style_sources = _kept_copy(builder, &state->style_sources, options.style_sources, &frame.options.style_source_count);
            frame.options.remote_carets = _kept_copy(builder, &state->remote_carets, options.remote_carets, &frame.options.remote_caret_count);
            frame.options.lanes = _kept_copy(builder, &state->lanes, options.lanes, &frame.options.lane_count);
            frame.options.washes = _kept_copy(builder, &state->washes, options.washes, &frame.options.wash_count);
            frame.options.sections = _kept_copy(builder, &state->declared_sections, options.sections, &frame.options.section_count);
            frame.options.pinned.heads = _kept_copy(builder, &state->pinned_heads, options.pinned.heads, &frame.options.pinned.head_count);
            if (options.pinned.quiet)
            {
                uint32_t quiet_count = options.pinned.head_count;
                frame.options.pinned.quiet = _kept_copy(builder, &state->pinned_quiet, options.pinned.quiet, &quiet_count);
                frame.options.pinned.quiet = quiet_count == frame.options.pinned.head_count ? frame.options.pinned.quiet : nullptr; // its room refused with the heads': every head pins
            }
            frame.options.fold_heads = _kept_copy(builder, &state->fold_heads, options.fold_heads, &frame.options.fold_head_count);
            frame.tokens = &theme(builder);
            frame.text = text_context(owner);
            frame.scale = scale(builder);
            // Code is monospace unless the scope says otherwise: a column of numbers, an indent
            // and a caret's column all mean something only when every glyph is one advance wide.
            // A scope that names a face wins, which is how an app draws its editor in its own.
            scope_t inherited = scope(builder);
            frame.style.face = handle_is_valid(inherited.face.handle) ? inherited.face : pyco::text::builtin_face(frame.text, pyco::text::font_t::jetbrains_mono);
            frame.style.pixel_size = font_size(builder) * frame.scale;
            frame.style.tab_width = (float32_t)document->indentation.tab_width; // the document's, which the minimap reads from here too
            pyco::text::face_metrics_t metrics = pyco::text::metrics(frame.text, frame.style.face, frame.style.pixel_size);
            // On the face's cells: a CJK character or an emoji two columns, so what follows it stays on
            // the columns the guides, Alt's carets and the arrows count in. A face the scope names that is not monospace
            // has no cells, and its text is laid out as it is anywhere else.
            frame.style.grid = metrics.monospace;
            frame.row_pixels = metrics.ascent + metrics.descent + metrics.line_gap;
            frame.row_points = frame.scale > 0.0f ? frame.row_pixels / frame.scale : frame.row_pixels;
            frame.digit_pixels = pyco::text::measure(frame.text, frame.style, string("0")).x;
            frame.line_count = pyco::text::buffer_line_count(document->editor.buffer);
            frame.read_only = options.read_only;
            frame.folding = options.folding;
            // The toggles are the person's and they win over the caller's options - until the
            // caller changes one. An option a form may flip while the view is open has to be
            // obeyed the moment it moves (the rule every field applies to `read_only` and its
            // cap), or one Alt+Z makes the app's own "Wrap lines" setting dead for that view
            // forever, silently, and only for the views somebody happened to press it in.
            frame.wrap = _code_toggled(view->wrap, view->wrap_toggled, view->seen_wrap, options.wrap);
            frame.whitespace = _code_toggled(view->whitespace, view->whitespace_toggled, view->seen_whitespace, options.whitespace);
            if (view->seen_wrap != options.wrap)
            {
                view->seen_wrap = options.wrap;
                view->wrap_toggled = false;
            }
            if (view->seen_whitespace != options.whitespace)
            {
                view->seen_whitespace = options.whitespace;
                view->whitespace_toggled = false;
            }
            frame.now = time(builder);
            return frame;
        }

        // One visual row's height, resolved the way `_resolve` resolves it. A host that has to be
        // as tall as n rows asks this rather than measuring a view it has not declared yet - the
        // two must agree exactly, or a field shows three and a half rows.
        float32_t code_row_height(builder_t builder) { return _code_row_height(builder); }

        float32_t _code_row_height(builder_t builder)
        {
            pyco::text::context_t text = text_context(context(builder));
            pyco::text::text_style_t style = {};
            scope_t inherited = scope(builder);
            style.face = handle_is_valid(inherited.face.handle) ? inherited.face : pyco::text::builtin_face(text, pyco::text::font_t::jetbrains_mono);
            float32_t scale_now = scale(builder);
            style.pixel_size = font_size(builder) * scale_now;
            pyco::text::face_metrics_t metrics = pyco::text::metrics(text, style.face, style.pixel_size);
            float32_t pixels = metrics.ascent + metrics.descent + metrics.line_gap;
            return scale_now > 0.0f ? pixels / scale_now : pixels;
        }

        // The gutter has two zones and they answer different questions. The marker column is the
        // *app's*: a breakpoint of its own, and the provider's worst mark on the line, which sit in
        // the same place - so a document with diagnostics has the column whether or not the app
        // declared any markers. `marker_column` is the third way it comes about, and it is the one
        // an editor that toggles a breakpoint from the gutter needs: everything right of the column
        // is the line numbers, and a press there selects the line, so an app with no marker yet
        // would otherwise have nowhere to press for its first one.
        float32_t _code_marker_column(const _code_frame_t &frame)
        {
            if (frame.options.no_gutter)
            {
                return 0.0f;
            }
            return (frame.options.marker_count || frame.options.marker_column || frame.diagnostics) ? frame.row_points : 0.0f;
        }

        // An app lane's width, points: `characters` digits of the view's face and its text's inset either side, as the
        // view's own numbers are sized from the face and never from a number of points; else `width`; else a row's height,
        // which a square mark wants.
        static float32_t _code_lane_width(const _code_frame_t &frame, const code_gutter_lane_t &lane)
        {
            if (lane.characters > 0)
            {
                uint32_t characters = minimum(lane.characters, CODE_LANE_MAXIMUM_CHARACTERS);
                return (float32_t)characters * frame.digit_pixels / frame.scale + CODE_LANE_TEXT_PADDING * 2.0f;
            }
            return lane.width > 0.0f ? lane.width : frame.row_points;
        }

        // Every column of the gutter, placed once. Arithmetic from the face and the line count,
        // never measured back from the solve: a gutter whose width was last frame's would step
        // sideways the moment a file passed a power of ten. The order is fixed and the app's
        // lanes sit inside it, so a blame column is beside the numbers and a change bar is
        // against the text without either of them having to say where.
        void _gutter_layout(const _code_frame_t &frame, const code_editor_options_t &options, _gutter_layout_t *layout)
        {
            *layout = {};
            if (options.no_gutter)
            {
                return;
            }
            float32_t x = CODE_GUTTER_PADDING;
            struct _add_t
            {
                static void lane(_gutter_layout_t *into, float32_t *pen, _gutter_lane_kind_t kind, float32_t width, uint32_t index)
                {
                    if (!(width > 0.0f) || into->count >= MAXIMUM_GUTTER_LANES)
                    {
                        return;
                    }
                    into->lanes[into->count++] = {kind, *pen, width, index};
                    *pen += width;
                }
            };
            _add_t::lane(layout, &x, _gutter_lane_kind_t::markers, _code_marker_column(frame), 0);
            for (uint32_t index = 0; index < options.lane_count; index++)
            {
                if (options.lanes[index].side == code_lane_side_t::leading)
                {
                    _add_t::lane(layout, &x, _gutter_lane_kind_t::app, _code_lane_width(frame, options.lanes[index]), index);
                }
            }
            _add_t::lane(layout, &x, _gutter_lane_kind_t::numbers,
                         options.no_line_numbers ? 0.0f : (float32_t)_digits(frame.line_count) * frame.digit_pixels / frame.scale, 0);
            // The fold chevron is the view's **own** control over the line it names, so it stays
            // beside the number that names it - anything the app adds goes outside the pair, not
            // between them.
            // ... and the app's fold heads take the same column, there with `folding` off as well.
            _add_t::lane(layout, &x, _gutter_lane_kind_t::folds, options.folding || options.fold_head_count ? frame.row_points : 0.0f, 0);
            for (uint32_t index = 0; index < options.lane_count; index++)
            {
                if (options.lanes[index].side == code_lane_side_t::trailing)
                {
                    _add_t::lane(layout, &x, _gutter_lane_kind_t::app, _code_lane_width(frame, options.lanes[index]), index);
                }
            }
            // The change bar is last and so **against the text**, which is where every editor
            // puts it and what makes it read as belonging to the line rather than to the gutter.
            // It costs nothing where nothing listed could draw a color - the theme leaving its three
            // unset and no source painting its own: a column of color for an app with no source of
            // changes would be noise. Asked of the sources, never of their ranges, so the width does
            // not move as a diff comes and goes.
            bool changes = _code_changes_lane(*frame.document, options.change_sources, options.change_source_count, *frame.tokens);
            _add_t::lane(layout, &x, _gutter_lane_kind_t::change, changes ? CODE_CHANGE_BAR_WIDTH : 0.0f, 0);
            // ... unless the app asked for a lane outside it: a column that is meant to read as a
            // margin of the code has to touch the code, and the bar goes one column further out.
            // The gutter's trailing padding goes with it - that padding is what holds the
            // *gutter's* content off the text, so a lane on the far side of it would be neither
            // against the code nor part of the gutter, and with a ground of the editor's own
            // color the strip between the two reads as a rule nobody drew.
            x += CODE_GUTTER_PADDING;
            for (uint32_t index = 0; index < options.lane_count; index++)
            {
                if (options.lanes[index].side == code_lane_side_t::text)
                {
                    _add_t::lane(layout, &x, _gutter_lane_kind_t::app, _code_lane_width(frame, options.lanes[index]), index);
                }
            }
            layout->width = x;
        }

        const _gutter_lane_t *_gutter_lane_at(const _gutter_layout_t &layout, float32_t x)
        {
            for (uint32_t index = 0; index < layout.count; index++)
            {
                const _gutter_lane_t &lane = layout.lanes[index];
                if (x >= lane.x && x < lane.x + lane.width)
                {
                    return &lane;
                }
            }
            return nullptr;
        }

        const _gutter_lane_t *_gutter_lane_of(const _gutter_layout_t &layout, _gutter_lane_kind_t kind)
        {
            for (uint32_t index = 0; index < layout.count; index++)
            {
                if (layout.lanes[index].kind == kind)
                {
                    return &layout.lanes[index];
                }
            }
            return nullptr;
        }

        static float32_t _gutter_width(const _code_frame_t &frame, const code_editor_options_t &options)
        {
            _gutter_layout_t layout = {};
            _gutter_layout(frame, options, &layout);
            return layout.width;
        }

        // ---- the lines ---------------------------------------------------------------------------

        static void _tokens_of(void *user_data, uint32_t line, string_t text, pyco::text::token_t *tokens, uint32_t capacity, uint32_t *count)
        {
            _code_frame_t *frame = (_code_frame_t *)user_data;
            pyco::text::highlighter_tokens(frame->document->highlighter, line, text, tokens, capacity, count);
        }

        const pyco::text::paragraph_t *_code_line(_code_frame_t *frame, uint32_t line, string_t *text)
        {
            if (line >= frame->line_count)
            {
                return nullptr;
            }
            // Wrapped where the view wraps, at a width that is **said to be a bound**: it is
            // what the viewport leaves once the gutter, the bar and the minimap have stood in it,
            // and a view squeezed until that is nothing still wraps - as at a pixel. Keyed on
            // "is it more than 0", the view stopped wrapping at the very width it was narrowest.
            pyco::text::layout_options_t options = {};
            if (frame->wraps)
            {
                options.wrap = pyco::text::wrap_t::word;
                options.width = frame->wrap_pixels;
                options.constrained = true;
            }
            if (line < frame->document->highlighter.frontier)
            {
                pyco::text::span_provider_t spans = {};
                pyco::text::token_provider_t tokens = {_tokens_of, frame, pyco::text::highlighter_bound(frame->document->highlighter)};
                const pyco::text::paragraph_t *cached = pyco::text::cached_line(frame->state->lines, frame->text, frame->document->editor, frame->view->carets, line, frame->style, options, spans, tokens);
                if (text)
                {
                    *text = cached ? pyco::text::cached_paragraph_text(*frame->state->lines, cached) : string_t{};
                }
                return cached;
            }
            // Beyond the frontier the line has no tokens yet, and an entry laid out plain would
            // still be plain once the frontier passed it: the cache is keyed on the buffer's
            // version, and the frontier moving is not an edit. So it is laid out for this frame
            // alone, in the frame's arena, and enters the cache with its colors later.
            uint32_t composition_begin = 0;
            uint32_t composition_end = 0;
            allocator_t *scratch = _code_scratch();
            string_t line_text = pyco::text::editor_line_text(frame->document->editor, frame->view->carets, line, scratch, &composition_begin, &composition_end);
            pyco::text::paragraph_t *paragraph = line_text.data ? allocate_struct<pyco::text::paragraph_t>(scratch) : nullptr;
            if (!paragraph)
            {
                // Refused, and said: no line this frame, as the cache answers a refused entry.
                if (line_text.data)
                {
                    set_error("ui: the room to lay out line %u was refused", line);
                }
                if (text)
                {
                    *text = {};
                }
                return nullptr;
            }
            *paragraph = pyco::text::layout(frame->text, frame->style, line_text, options, scratch);
            if (!paragraph->lines)
            {
                if (text)
                {
                    *text = {};
                }
                return nullptr; // not laid out, and said: no line this frame, as the cache answers a refused entry
            }
            if (text)
            {
                *text = line_text; // the frame's arena, as the paragraph is
            }
            return paragraph;
        }

        // ---- the rows ----------------------------------------------------------------------------

        bool _code_measured(float32_t points) { return points > 0.0f && isfinite(points); }

        uint32_t _code_wrap_columns(const _code_frame_t &frame)
        {
            if (!frame.wraps)
            {
                return 0;
            }
            // The digit is measured: `code_editor` stops before anything is placed in a frame whose face measured none.
            return maximum(1u, (uint32_t)(frame.wrap_pixels / frame.digit_pixels));
        }

        uint32_t _code_line_rows(const _code_frame_t &frame, uint32_t line) { return _code_row_count(frame.document->editor.buffer, line); }

        _code_row_t _code_view_row(const _code_frame_t &frame, uint32_t line, uint32_t row) { return _code_row(frame.document->editor.buffer, line, row, frame.state->row_starts); }

        uint32_t _code_view_row_at(const _code_frame_t &frame, uint32_t line, uint32_t offset) { return _code_row_at(frame.document->editor.buffer, line, offset, frame.state->row_starts); }

        static bool _code_row_whole(const _code_row_t &row) { return !row.row && row.last; }

        // A long line's tree in this view, made when `make`: where it wraps, and for this frame's columns.
        static _code_wrap_tree_t *_code_view_tree(const _code_frame_t &frame, uint32_t line, bool make)
        {
            const _code_geometry_t &shown = frame.state->geometry; // the lines the last solve showed
            return _code_wraps_find(frame.state->wraps, frame.document->editor.buffer, line, _code_wrap_columns(frame), make, shown.first_line, shown.last_line);
        }

        // A byte-row of a long line laid out alone, colored from its line's tokens once the highlighter
        // has reached the line - and entered in the cache either way, since the cache keys a row on
        // whether it was colored (`cached_row`) - and wrapped where the view wraps, **its visual rows
        // then set in the line's tree**, and the map's total for the line with them: what is laid out is
        // exact from then on. A whole line is `_code_line`'s.
        const pyco::text::paragraph_t *_code_row_paragraph(_code_frame_t *frame, const _code_row_t &row, string_t *text)
        {
            if (_code_row_whole(row))
            {
                return _code_line(frame, row.line, text);
            }
            if (row.line >= frame->line_count)
            {
                return nullptr;
            }
            pyco::text::layout_options_t options = {};
            if (frame->wraps)
            {
                options.wrap = pyco::text::wrap_t::word;
                options.width = frame->wrap_pixels;
                options.constrained = true;
            }
            pyco::text::token_provider_t tokens = {};
            if (row.line < frame->document->highlighter.frontier)
            {
                tokens = {_tokens_of, frame, pyco::text::highlighter_bound(frame->document->highlighter)};
            }
            const pyco::text::paragraph_t *paragraph =
                pyco::text::cached_row(frame->state->lines, frame->text, frame->document->editor, frame->view->carets, row.line, row.begin, row.text_end, row.last, frame->style, options, tokens);
            if (text)
            {
                *text = paragraph ? pyco::text::cached_paragraph_text(*frame->state->lines, paragraph) : string_t{};
            }
            _code_wrap_tree_t *tree = paragraph && frame->wraps ? _code_view_tree(*frame, row.line, true) : nullptr;
            if (tree)
            {
                uint32_t before = _code_wrap_total(*tree);
                _code_wrap_set(tree, row.row, maximum(paragraph->line_count, 1u));
                uint32_t after = _code_wrap_total(*tree);
                if (after != before && !frame->state->map.tree_stale && _line_map_rows(frame->state->map, row.line))
                {
                    _line_map_set_rows(&frame->state->map, row.line, after + _code_section_rows(*frame, row.line, nullptr));
                }
            }
            return paragraph;
        }

        uint32_t _code_visual_before(const _code_frame_t &frame, uint32_t line, uint32_t row)
        {
            if (!frame.wraps)
            {
                return row;
            }
            if (!row)
            {
                return 0;
            }
            const _code_wrap_tree_t *tree = _code_view_tree(frame, line, false);
            if (tree)
            {
                return _code_wrap_before(*tree, row);
            }
            // No tree: the estimate of the rows before, each a full row's bytes.
            uint32_t columns = _code_wrap_columns(frame);
            return row * maximum(1u, (CODE_ROW_BYTES + columns - 1) / columns);
        }

        uint32_t _code_visual_rows(const _code_frame_t &frame, uint32_t line, uint32_t row) { return _code_visual_before(frame, line, row + 1) - _code_visual_before(frame, line, row); }

        uint32_t _code_visual_total(const _code_frame_t &frame, uint32_t line)
        {
            const pyco::text::buffer_t &buffer = frame.document->editor.buffer;
            uint32_t rows = _code_row_count(buffer, line);
            if (!frame.wraps)
            {
                return rows;
            }
            const _code_wrap_tree_t *tree = _code_view_tree(frame, line, false);
            if (tree)
            {
                return _code_wrap_total(*tree);
            }
            _code_row_t last = _code_row(buffer, line, rows - 1);
            return _code_wrap_estimate_sum(last.text_end - last.line_begin, _code_wrap_columns(frame));
        }

        uint32_t _code_visual_find(const _code_frame_t &frame, uint32_t line, uint32_t visual, uint32_t *sub)
        {
            uint32_t rows = _code_line_rows(frame, line);
            if (!frame.wraps || rows == 1)
            {
                uint32_t row = frame.wraps ? 0 : minimum(visual, rows - 1);
                *sub = visual - row;
                return row;
            }
            const _code_wrap_tree_t *tree = _code_view_tree(frame, line, false);
            if (tree)
            {
                return _code_wrap_find(*tree, visual, sub);
            }
            uint32_t columns = _code_wrap_columns(frame);
            uint32_t each = maximum(1u, (CODE_ROW_BYTES + columns - 1) / columns);
            uint32_t row = minimum(visual / each, rows - 1);
            *sub = visual - row * each;
            return row;
        }

        string_t _code_brackets_of(const code_document_t &document)
        {
            const pyco::text::language_t *language = document.language ? document.language : pyco::text::language_plain();
            return language->brackets;
        }

        bool _code_line_tokens(_code_frame_t *frame, uint32_t line, const pyco::text::token_t **tokens, uint32_t *count)
        {
            *tokens = nullptr;
            *count = 0;
            if (line >= frame->document->highlighter.frontier || line >= frame->line_count)
            {
                return false; // beyond the chain: the walk gives up rather than driving it itself
            }
            // Read to the token bound and no further, its tokens a byte each at the most.
            string_t text = pyco::text::highlighter_text(frame->document->highlighter, frame->document->editor.buffer, line, _code_scratch());
            pyco::text::token_t *scratch = text.data ? allocate_array<pyco::text::token_t>(_code_scratch(), (size_t)text.length + 1) : nullptr;
            if (!scratch)
            {
                // Refused, and said: drawn plain this frame, as a line beyond the chain is.
                if (text.data)
                {
                    set_error("ui: the room for the tokens of line %u was refused", line);
                }
                return false;
            }
            pyco::text::highlighter_tokens(frame->document->highlighter, line, text, scratch, text.length + 1, count);
            *tokens = scratch;
            return true;
        }

        // Where the preedit sits on one line, in that line's bytes. The line cache lays out
        // `editor_line_text`, which splices it in, so the drawn offsets past it and the buffer's
        // differ by exactly its length - the same two functions the editing element has.
        struct _code_preedit_t
        {
            uint32_t at, length;
        };

        // ... and on one row of it: the row it begins in - at a row's start that row's, at the line's
        // end the last row's - which is where `cached_row` splices it in. A whole row's is its line's.
        static _code_preedit_t _preedit_on_row(const pyco::text::editor_t &editor, pyco::text::caret_set_t carets, const _code_row_t &row)
        {
            pyco::text::composition_t composition = pyco::text::editor_composition(editor, carets);
            if (!composition.active || composition.offset < row.begin)
            {
                return {};
            }
            if (composition.offset >= row.text_end && !(row.last && pyco::text::buffer_line_of(editor.buffer, composition.offset) == row.line))
            {
                return {};
            }
            return {composition.offset - row.begin, composition.text.length};
        }

        // A row's text as it is drawn, the preedit spliced in, into `allocator`: what a question that
        // writes no cache lays out (`code_offset_rectangle`).
        static string_t _code_row_text(const pyco::text::editor_t &editor, pyco::text::caret_set_t carets, const _code_row_t &row, allocator_t *allocator)
        {
            _code_preedit_t preedit = _preedit_on_row(editor, carets, row);
            pyco::text::composition_t composition = pyco::text::editor_composition(editor, carets);
            uint32_t length = row.text_end - row.begin;
            char *bytes = allocate_array<char>(allocator, (size_t)length + preedit.length + 1);
            if (!bytes)
            {
                return {}; // refused: the caller answers it; a row of no bytes still has its terminator's room
            }
            pyco::text::buffer_read(editor.buffer, row.begin, row.begin + preedit.at, bytes, preedit.at);
            if (preedit.length)
            {
                memcpy(bytes + preedit.at, composition.text.data, preedit.length);
            }
            pyco::text::buffer_read(editor.buffer, row.begin + preedit.at, row.text_end, bytes + preedit.at + preedit.length, length - preedit.at);
            bytes[length + preedit.length] = 0;
            return {bytes, length + preedit.length};
        }

        uint32_t _code_to_drawn(const _code_preedit_t &preedit, uint32_t local) { return preedit.length && local > preedit.at ? local + preedit.length : local; }

        static uint32_t _code_to_local(const _code_preedit_t &preedit, uint32_t drawn)
        {
            if (!preedit.length || drawn <= preedit.at)
            {
                return drawn;
            }
            return drawn >= preedit.at + preedit.length ? drawn - preedit.length : preedit.at;
        }

        // ---- the line map ------------------------------------------------------------------------

        // The document's folds applied to the map: the head line keeps its row and everything
        // through the last hidden line gets none. Asked of the document rather than remembered -
        // an edit can drop a fold or move its ends, and the version is what says the answer has
        // changed at all.
        static void _apply_folds(_code_frame_t *frame)
        {
            uint32_t folds = code_fold_count(frame->document, frame->view);
            for (uint32_t index = 0; index < folds; index++)
            {
                uint32_t head = 0;
                uint32_t last = 0;
                if (!code_fold_bounds(frame->document, frame->view, index, &head, &last))
                {
                    continue;
                }
                for (uint32_t line = head + 1; line <= last && line < frame->line_count; line++)
                {
                    _line_map_set_rows(&frame->state->map, line, 0);
                }
            }
        }

        // The map brought up to the buffer and the folds. An edit splices it - the lines the edit
        // wrote go back to one row, which is what a line nothing has laid out is worth - and the
        // folds those lines are inside are re-applied at once, because a fold that survived the
        // edit still hides them. A fold made or dropped is a version change and the map is built
        // again, which costs one pass over the lines and happens on a click, never in a frame that
        // only scrolls.
        static void _synchronise_map(_code_frame_t *frame)
        {
            _code_view_state_t *state = frame->state;
            const pyco::text::buffer_t &buffer = frame->document->editor.buffer;
            uint64_t folds = code_fold_version(frame->document, frame->view);
            const pyco::text::edit_record_t *records = nullptr;
            uint32_t count = 0;
            bool spliced = false;
            // A map built for the other kind of row is built again: a cut line's rows are its bytes'
            // and a wrapped one's its width's, and neither says anything about the other.
            // ... and so is one built for other columns: a long wrapped line is counted
            // at its tree's sum or its estimate for the columns, and a resize is that - seeded again,
            // nothing unseen laid out.
            uint32_t columns = _code_wrap_columns(*frame);
            bool kept_up = true; // every record spliced, its room had
            if (folds == state->fold_version && columns == state->map_columns && pyco::text::buffer_edits_since(buffer, state->buffer_watermark, &records, &count))
            {
                for (uint32_t index = 0; kept_up && index < count; index++)
                {
                    const pyco::text::edit_record_t &record = records[index];
                    if (!_line_map_splice(&state->map, record.line, record.removed_lines, record.inserted_lines))
                    {
                        kept_up = false; // the map as it was before this record: built again below, never spliced on
                        break;
                    }
                    // The applied section table is a shadow of the map's totals: it is spliced in
                    // the same breath, or the next apply takes rows off a line that no longer has
                    // them.
                    _code_sections_splice(state, record.line, record.removed_lines, record.inserted_lines);
                }
                // **Once, after all of them.** One edit is one record per caret, and a splice that
                // changes the line count invalidates the whole tree - so rebuilding inside the
                // loop costs a pass over the document per caret: sixty-four carets pressing Enter
                // in a million-line file took 236 ms. Nothing above reads the map, and the loop
                // below needs it, so here is where the two meet.
                kept_up = kept_up && _line_map_rebuild(&state->map); // refused, the map is empty: built again below
                for (uint32_t index = 0; kept_up && index < count; index++)
                {
                    // The splice put the lines the edit wrote back to one row each - a hidden
                    // line's nothing included - so every one of them is asked again. The fold may
                    // have grown to hold a line that has just been typed into it, and the answer
                    // is the document's rather than anything this kept. A line the view cuts is
                    // its byte-rows from its length, the moment it is written.
                    const pyco::text::edit_record_t &record = records[index];
                    for (uint32_t line = record.line; line <= record.line + record.inserted_lines && line < frame->line_count; line++)
                    {
                        // A long line its byte-rows, or its wrapped rows - the tree's, carried through this
                        // same journal, else the estimate; a short wrapped line its one row until seen.
                        bool long_line = _code_row_count(buffer, line) > 1;
                        uint32_t rows = !columns || long_line ? _code_visual_total(*frame, line) : _line_map_rows(state->map, line);
                        _line_map_set_rows(&state->map, line, code_line_hidden(frame->document, frame->view, line) ? 0 : rows);
                    }
                }
                spliced = kept_up && _line_map_lines(state->map) == frame->line_count; // it kept up with the buffer, so it is still the buffer's map
            }
            if (!spliced && !_line_map_reset(&state->map, frame->line_count))
            {
                // **Its room refused**: the map is empty - no rows, every lookup line 0 - so the view
                // draws no text this frame, the frame refused so nothing under it is released, said. Its lines
                // still differ from the buffer's, so the next frame builds it again.
                set_error("ui: code_editor: the room for a view's line map of %u lines was refused: no text is drawn this frame", frame->line_count);
                mark_refused(frame->builder);
                _code_sections_forget(state);
            }
            else if (!spliced)
            {
                // Built again from nothing: every line is one row and the folds are re-applied, so
                // what this view had added for its sections is gone and the table that remembers
                // it goes too - `_code_sections_apply` puts them back against the new totals.
                {
                    // **Every long line its rows before anything is drawn**: its byte-rows, exactly,
                    // where the view does not wrap; where it does, its tree's sum or the estimate from
                    // its length - the lines longer than a row found from the buffer's own line-feed
                    // tables in one pass. So the scroll's extent and the strip are the document's from
                    // the first frame, and a wrapped long line's an estimate that only its own rows,
                    // as they are laid out, correct.
                    list_t<uint32_t> long_lines = {};
                    list_init(&long_lines, _code_scratch(), 16);
                    uint32_t pushed = 0;
                    pyco::text::buffer_long_lines(buffer, CODE_ROW_BYTES, &long_lines, &pushed); // refused, and said: the lines it did find are set, the rest estimated as any line is
                    for (uint32_t index = 0; index < long_lines.length; index++)
                    {
                        _line_map_set_rows(&state->map, long_lines.data[index], _code_visual_total(*frame, long_lines.data[index]));
                    }
                    list_free(&long_lines);
                }
                _apply_folds(frame);
                _code_sections_forget(state);
            }
            state->buffer_watermark = buffer.version;
            state->fold_version = folds;
            state->map_columns = columns;
            // ... and the app's sections on top of it, in the same call, so the two can never
            // drift: the map's totals are the text's rows until these are added, and every walk
            // that turns a line into a row reads the split they make.
            _code_sections_resolve(frame, _code_scratch());
            _code_sections_apply(frame);
        }

        // ---- the pointer -------------------------------------------------------------------------

        // Where a point in the content (points) falls, before anything is asked of the glyphs: the
        // row through the map, whether it is text, the line's own paragraph and the point in that
        // paragraph's pixels. The front half both hit tests share - the nearest one goes on to a
        // caret position, the exact one to the glyph under the point.
        struct _code_locus_t
        {
            uint32_t line;                            // the line the row is on: for a section's row, or one past the last, the nearest text line
            uint32_t within;                          // the text row inside that line: its byte-row where the view cuts it, its paragraph line where it wraps
            _code_row_t row;                          // the row the point is on
            bool section;                             // the row is a section's, not text
            bool outside;                             // the point is above the first row or below the last
            uint32_t begin;                           // the row's first byte: the line's but on a cut line's later rows
            const pyco::text::paragraph_t *paragraph; // the row's: null for one with nothing laid out
            string_t text;                            // what it was laid out from, for its hit tests
            _code_preedit_t preedit;
            vector2_t point; // in the paragraph's pixels
        };

        static _code_locus_t _code_locate(_code_frame_t *frame, vector2_t content)
        {
            _code_locus_t locus = {};
            uint32_t row = frame->row_points > 0.0f ? (uint32_t)maximum(0.0f, floorf(content.y / frame->row_points)) : 0;
            // The map answers a row past its last with the last line, which is what a drag below
            // the view needs to keep selecting - so whether the point is past it is asked first.
            locus.outside = content.y < 0.0f || row >= frame->state->map.total_rows;
            uint32_t within = 0;
            locus.line = _line_map_line_at(frame->state->map, row, &within);
            // A row of a section is not text: the locus is the nearest row of the line that is -
            // which is what makes a drag across a pane go on selecting the lines either side of
            // it - and says so, so a *press* can place nothing at all.
            uint32_t text_within = within;
            locus.section = !_code_row_is_text(*frame, locus.line, within, &text_within);
            locus.within = text_within;
            uint32_t sub = 0; // the visual row inside the byte-row
            locus.row = _code_view_row(*frame, locus.line, _code_visual_find(*frame, locus.line, text_within, &sub));
            locus.begin = locus.row.begin;
            locus.paragraph = _code_row_paragraph(frame, locus.row, &locus.text);
            locus.preedit = _preedit_on_row(frame->document->editor, frame->view->carets, locus.row);
            locus.point = {(content.x - frame->text_left) * frame->scale, ((float32_t)sub + 0.5f) * frame->row_pixels};
            return locus;
        }

        // A point in the content to the **nearest** caret position in the buffer: what a press
        // places and a drag extends to, so a point past a line's end is that end and a point on a
        // section's row is on the text row beside it.
        static uint32_t _offset_at(_code_frame_t *frame, vector2_t content, uint32_t *line_out, bool *on_section)
        {
            _code_locus_t locus = _code_locate(frame, content);
            if (line_out)
            {
                *line_out = locus.line;
            }
            if (on_section)
            {
                *on_section = locus.section;
            }
            if (!locus.paragraph)
            {
                return locus.begin;
            }
            uint32_t drawn = pyco::text::offset_at(*locus.paragraph, locus.text, locus.point);
            return locus.begin + _code_to_local(locus.preedit, drawn);
        }

        // A point in the content to the buffer's bytes **under** it, or nothing: what a hover, a
        // Command-held underline and the press that follows one ask, which must be over the text
        // and not merely near it. Nothing under the gutter, which holds still over the content's
        // left edge at every scroll; nothing on a section's rows or past the last; nothing in the
        // space after a line's end; and nothing over the preedit, whose glyphs are the IME's and
        // not yet the buffer's.
        static bool _code_byte_at(_code_frame_t *frame, vector2_t content, _code_byte_t *out)
        {
            *out = {};
            scroll_offset_t at = _code_scroll(frame);
            if (content.x - (float32_t)at.x < frame->gutter_points)
            {
                return false;
            }
            _code_locus_t locus = _code_locate(frame, content);
            if (locus.section || locus.outside || !locus.paragraph)
            {
                return false;
            }
            uint32_t from = 0;
            uint32_t to = 0;
            if (!pyco::text::cluster_at(*locus.paragraph, locus.text, locus.point, &from, &to))
            {
                return false;
            }
            if (locus.preedit.length && from >= locus.preedit.at && from < locus.preedit.at + locus.preedit.length)
            {
                return false;
            }
            out->line = locus.line;
            out->begin = locus.begin + _code_to_local(locus.preedit, from);
            out->end = locus.begin + _code_to_local(locus.preedit, to);
            out->row = locus.within;
            out->found = true;
            return true;
        }

        // The word or the line a byte is in, as a range: what a double or a triple click selects
        // and what the drag after it extends by.
        static void _widen(const pyco::text::editor_t &editor, uint32_t kind, uint32_t offset, uint32_t *from, uint32_t *to)
        {
            *from = offset;
            *to = offset;
            uint32_t line = pyco::text::buffer_line_of(editor.buffer, offset);
            uint32_t begin = pyco::text::buffer_line_offset(editor.buffer, line);
            if (kind == 2)
            {
                *from = begin;
                *to = line + 1 < pyco::text::buffer_line_count(editor.buffer) ? pyco::text::buffer_line_offset(editor.buffer, line + 1) : pyco::text::buffer_length(editor.buffer);
                return;
            }
            // The text module's rule, the one `select_word` uses: the word the byte is in, never
            // the one before it across the whitespace - read in place, never a copy of the line.
            pyco::text::buffer_word_at(editor.buffer, offset, from, to);
        }

        // A column of carets, one per row the drag crossed, at the two x positions it spans: what
        // Alt+drag means in every editor. The rows are the view's, so a wrapped line contributes
        // one caret per visual row exactly as it shows.
        // A caret **toggled** where a press landed, the others left alone: added where there is
        // none, and taken away where there is one. The second half is what makes the first
        // usable - a caret put somewhere by mistake is undone by the same gesture that made it,
        // rather than by starting the whole set again with a plain click.
        //
        // A caret is matched by its **head**, which is where the caret is; removing one that has a
        // selection takes the selection with it, which is what removing a caret means. The last
        // caret is never removed: an editor with none is not a state, and the gesture there is the
        // no-op it looks like rather than a refusal to explain.
        static void _toggle_caret(pyco::text::editor_t *editor, pyco::text::caret_set_t set, uint32_t offset)
        {
            pyco::text::caret_t carets[pyco::text::MAXIMUM_CARETS];
            uint32_t count = minimum(pyco::text::editor_caret_count(*editor, set), (uint32_t)pyco::text::MAXIMUM_CARETS);
            int32_t found = -1;
            for (uint32_t index = 0; index < count; index++)
            {
                carets[index] = pyco::text::editor_caret(*editor, set, index);
                found = carets[index].head == offset ? (int32_t)index : found;
            }
            if (found >= 0)
            {
                if (count < 2)
                {
                    return; // the only one: a plain click is how a person goes back to one caret
                }
                for (uint32_t index = (uint32_t)found; index + 1 < count; index++)
                {
                    carets[index] = carets[index + 1];
                }
                count--;
            }
            else if (count < pyco::text::MAXIMUM_CARETS)
            {
                carets[count++] = {offset, offset, 0.0f}; // the editing core merges two that meet, so nothing here has to
            }
            else
            {
                return;
            }
            pyco::text::editor_set_carets(editor, set, carets, count);
        }

        static void _column_carets(_code_frame_t *frame, vector2_t from, vector2_t to)
        {
            pyco::text::caret_t carets[pyco::text::MAXIMUM_CARETS];
            uint32_t count = 0;
            float32_t top = minimum(from.y, to.y);
            float32_t bottom = maximum(from.y, to.y);
            uint32_t first = (uint32_t)maximum(0.0f, floorf(top / frame->row_points));
            uint32_t last = (uint32_t)maximum(0.0f, floorf(bottom / frame->row_points));
            for (uint32_t row = first; row <= last && count < pyco::text::MAXIMUM_CARETS; row++)
            {
                float32_t y = ((float32_t)row + 0.5f) * frame->row_points;
                uint32_t anchor = _offset_at(frame, {from.x, y}, nullptr, nullptr);
                uint32_t head = _offset_at(frame, {to.x, y}, nullptr, nullptr);
                carets[count++] = {anchor, head, 0.0f};
            }
            if (count)
            {
                pyco::text::editor_set_carets(&frame->document->editor, frame->view->carets, carets, count);
            }
        }

        // **A text drag held over the view, and one let go on it**: a paste at
        // that point, as it is for every element that takes typing - the byte under the pointer by
        // the function a press goes through, one caret put there, and the command a paste runs,
        // so the indentation, the pair rule and the undo step are a paste's. While the drag is
        // held, that byte is where the one caret is drawn. A section's rows are not lines of the
        // buffer: nothing lands on one, as a press there places nothing, and no caret says it would.
        //
        // **On the focus the text goes in at the carets the view has** (
        // `drop_t::on_focus`): a payload carried by the keyboard or a pad and put down on the
        // focused view is on the view and at no point of it - `item_t::pointer` is its middle and
        // names nothing - so the carets are left where they are, which is where a paste goes
        // (with several, a paste's own rule: a line a caret where the counts agree), and no
        // second mark is drawn while it is held there: the carets the view shows are the mark.
        static void _text_drag(_code_frame_t *frame, const item_t &item)
        {
            if (!item.drag_over && !item.dropped)
            {
                return;
            }
            pyco::text::editor_t *editor = &frame->document->editor;
            pyco::text::caret_set_t carets = frame->view->carets;
            if (item.drop.on_focus)
            {
                if (item.dropped)
                {
                    pyco::text::commit_composition(editor, carets);
                    _code_completion_close(frame->state);
                    frame->state->dragging = false;
                    pyco::text::edit_arguments_t arguments = {};
                    arguments.text = {(const char *)item.drop.data, (uint32_t)item.drop.size};
                    arguments.time = frame->now;
                    apply(editor, carets, pyco::text::edit_command_t::paste_text, arguments);
                }
                return;
            }
            scroll_offset_t at = _code_scroll(frame);
            vector2_t content = {item.pointer.x / item.scale + (float32_t)at.x, item.pointer.y / item.scale + (float32_t)at.y}; // last frame's pixels, by the scale they were solved at
            bool on_section = false;
            uint32_t offset = _offset_at(frame, content, nullptr, &on_section);
            if (on_section)
            {
                return;
            }
            if (item.drag_over)
            {
                frame->drop_shown = true;
                frame->drop_offset = offset;
                return;
            }
            pyco::text::commit_composition(editor, carets); // a drop ends whatever the IME was building, as a press does
            _code_completion_close(frame->state);           // ... and is a press away from the word a list was about
            frame->state->dragging = false;
            frame->pointer_caret = true; // where the pointer is, so the reveal keeps no margin round it
            pyco::text::editor_set_selection(editor, carets, offset, offset);
            pyco::text::edit_arguments_t arguments = {};
            arguments.text = {(const char *)item.drop.data, (uint32_t)item.drop.size};
            arguments.time = frame->now;
            apply(editor, carets, pyco::text::edit_command_t::paste_text, arguments);
            if (!frame->focused)
            {
                focus(frame->builder, frame->id, focus_reason_t::pointer); // a drop is the pointer's
            }
        }

        static void _code_go_to_definition_at(_code_frame_t *frame, uint32_t offset); // below: a press with the modifier held is the same jump the chord is
        static float64_t _code_head_top(const _code_frame_t &frame, uint32_t line);   // below: a line's own text row's top, where its number stands

        static void _pointer(_code_frame_t *frame, const item_t &item)
        {
            _code_view_state_t *state = frame->state;
            pyco::text::editor_t *editor = &frame->document->editor;
            pyco::text::caret_set_t carets = frame->view->carets;
            scroll_offset_t at = _code_scroll(frame);
            vector2_t content = {item.pointer.x / item.scale + (float32_t)at.x, item.pointer.y / item.scale + (float32_t)at.y}; // last frame's pixels, by the scale they were solved at
            bool in_gutter = content.x - (float32_t)at.x < frame->gutter_points;
            state->pointer_points = {item.pointer.x / item.scale, item.pointer.y / item.scale};
            if (item.pressed)
            {
                state->number_press = 0; // a press is a number's again only where it lands on one, below
                state->number_dragged = false;
                _code_completion_close(state); // a press anywhere in the view is a press away from the word the list was about
                // ... and from the hover's, which is a popup a press outside closes (B8): the view is its anchor, which
                // the core leaves to the view. It stays shut until the pointer leaves the word.
                state->hover.dismissed = state->hover.open || state->hover.dismissed;
                state->hover.dwelling = false; // what the pointer rests on after the press is a new dwell
                state->hover.from_caret = false;
            }
            if (item.pressed && item.pointer.x / item.scale < state->pinned_drawn.x && item.pointer.y / item.scale < state->pinned_drawn.y)
            {
                // A press on a pinned band's bare ground (`code_pinned_t`) - what the app declared there is an item on top
                // and took it before this: the view takes the keyboard, as on a section's rows, and places **nothing**. The
                // text under the band is not where the pointer is, so the band is the app's.
                state->dragging = false;
                return;
            }
            if (item.pressed && in_gutter)
            {
                // Of the gutter's lanes, only the **line numbers** belong to this path: a press
                // on one selects that line and goes on selecting by lines - `drag_kind` 2, the
                // same one a triple click takes, so the gutter's drag and the text's are one
                // path. Every other lane is the app's, and an interactive one is an item of its
                // own that took the press before this ever saw it. The trailing padding counts
                // as the numbers' when no lane stands between: it is the space beside the last
                // digit, and pressing there means the line.
                uint32_t line = 0;
                uint32_t offset = _offset_at(frame, {frame->text_left, content.y}, &line, nullptr);
                _gutter_layout_t columns = {};
                _gutter_layout(*frame, frame->options, &columns);
                const _gutter_lane_t *numbers = _gutter_lane_of(columns, _gutter_lane_kind_t::numbers);
                float32_t in_gutter_x = content.x - (float32_t)at.x;
                const _gutter_lane_t *lane = _gutter_lane_at(columns, in_gutter_x);
                if (!numbers || in_gutter_x < numbers->x || (lane && lane->kind != _gutter_lane_kind_t::numbers))
                {
                    return;
                }
                // **A number an app acts on** (`numbers_interactive`), pressed with no modifier on its line's first row,
                // where the number and its zone are: nothing is selected yet. The press travelling the drag threshold
                // selects by lines from here, below; let go before, it is a click on this line.
                uint32_t held_modifiers = modifiers(frame->builder);
                bool plain = !(held_modifiers & (application::MODIFIER_SHIFT | application::MODIFIER_ALT | application::MODIFIER_SUPER | application::MODIFIER_CONTROL));
                float64_t number_top = _code_head_top(*frame, line);
                if (frame->options.numbers_interactive && plain && (float64_t)content.y >= number_top && (float64_t)content.y < number_top + (float64_t)frame->row_points)
                {
                    state->press_offset = offset;
                    state->press_content = content;
                    state->dragging = true;
                    state->drag_kind = 2;
                    state->number_press = line + 1;
                    return;
                }
                pyco::text::commit_composition(editor, carets);
                state->press_offset = offset;
                state->press_content = content;
                state->dragging = true;
                state->drag_kind = 2;
                frame->pointer_caret = true;
                uint32_t from = 0;
                uint32_t to = 0;
                _widen(*editor, state->drag_kind, offset, &from, &to);
                pyco::text::editor_set_selection(editor, carets, from, to);
                return;
            }
            if (item.pressed && item.click_count >= 2 && frame->folding)
            {
                // The mark a folded block leaves behind, opened again by a double click on it: the
                // block is shut and that plate is the whole of what stands for it, so it is what a
                // person aims at. The plate's geometry is the row's own (`_code_fold_mark`, one
                // definition for the drawing and for this), and the request is recorded and applied
                // at the start of the next frame exactly as the gutter's chevron does it - the tree
                // it changes is the one being solved around it.
                // The plate stands after the line's text, on its last row.
                _code_locus_t locus = _code_locate(frame, content);
                uint32_t line = locus.line;
                const pyco::text::paragraph_t *paragraph = code_folded(frame->document, frame->view, line) && locus.row.last ? locus.paragraph : nullptr;
                if (paragraph)
                {
                    rectangle_t mark = _code_fold_mark(frame, *paragraph, frame->row_points);
                    float32_t local = content.x - frame->text_left;
                    if (local >= mark.x && local < mark.x + mark.width)
                    {
                        state->fold_request = line + 1;
                        state->fold_request_folded = false;
                        state->dragging = false;
                        return;
                    }
                }
            }
            if (item.pressed)
            {
                uint32_t modifiers_now = modifiers(frame->builder);
                // Command+click is the jump only when the press itself lands **on** the word last
                // frame underlined - not near it, and not on it merely because it was underlined
                // when the pointer was somewhere else a frame ago. Asked before the composition is
                // committed, because the underline is in the text as it stood then, and its start
                // is carried through the commit to where the word is after it.
                _code_byte_t pressed = {};
                bool on_link = (modifiers_now & (application::MODIFIER_SUPER | application::MODIFIER_CONTROL)) && state->link.drawn_end > state->link.drawn_begin &&
                               _code_byte_at(frame, content, &pressed) && pressed.begin >= state->link.drawn_begin && pressed.begin < state->link.drawn_end;
                uint64_t before_commit = editor->buffer.version;
                pyco::text::commit_composition(editor, carets);
                uint32_t link_at = state->link.drawn_begin;
                const pyco::text::edit_record_t *committed = nullptr;
                uint32_t committed_count = 0;
                if (on_link && pyco::text::buffer_edits_since(editor->buffer, before_commit, &committed, &committed_count))
                {
                    link_at = pyco::text::map_offset(committed, committed_count, link_at, pyco::text::map_side_t::after); // text committed right in front of the word moves it
                }
                bool on_section = false;
                uint32_t offset = _offset_at(frame, content, nullptr, &on_section);
                if (on_section)
                {
                    // A press on a section's own rows - on the part of it the app declared
                    // nothing into, since anything it did declare is an item on top and took the
                    // press before this. The view takes the keyboard, as a press on its bottom
                    // padding does, and places **nothing**: putting the caret on the line the
                    // section hangs off would be putting it where the pointer is not.
                    _code_completion_close(state);
                    state->dragging = false;
                    return;
                }
                state->press_offset = offset;
                state->press_content = content;
                state->dragging = true;
                frame->pointer_caret = true;
                // What the drag that follows extends by is what the press itself took: the second
                // press of a double click takes a word, the third a line - the count is the
                // core's, and it arrives on the press it belongs to.
                state->drag_kind = item.click_count >= 3 ? 2 : (item.click_count == 2 ? 1 : 0);
                if (modifiers_now & application::MODIFIER_ALT)
                {
                    // Alt **toggles** a caret where it lands, keeping the others - added where
                    // there is none and taken away where there is one, which is what makes the
                    // first half usable: a caret put somewhere by mistake is undone by the press
                    // that made it. A drag from it makes a column instead, one caret per row it
                    // crosses, which is what `drag_kind` 3 answers on the frames the button is
                    // still down: a click is then simply a column of one, toggled rather than
                    // replacing.
                    state->drag_kind = 3;
                    _toggle_caret(editor, carets, offset);
                }
                else if (on_link)
                {
                    // The word under the pointer is underlined, which means the provider has
                    // somewhere to go: Command+click is the jump. Only where the underline is -
                    // a word with no definition, or a press beside it, keeps the modifier's other
                    // meaning, which is to toggle a caret, so the gesture never silently does
                    // nothing. The question is about the underlined word, wherever in it the
                    // caret lands.
                    pyco::text::editor_set_selection(editor, carets, offset, offset);
                    _code_go_to_definition_at(frame, link_at);
                    state->dragging = false;
                    return;
                }
                else if ((modifiers_now & application::MODIFIER_SUPER) || (modifiers_now & application::MODIFIER_CONTROL))
                {
                    // A caret toggled where the press landed, the rest left alone - and **the
                    // gesture ends here**. Left draggable it would run the ordinary selection drag
                    // on the very next frame the button is still down, and that replaces every
                    // caret with one: a Command+click added a caret and then threw it away before
                    // anything could see it. A synthetic click hides it perfectly, being one
                    // frame, which is why the case that covers this presses and releases apart.
                    _toggle_caret(editor, carets, offset);
                    state->drag_kind = 0;
                    state->dragging = false;
                }
                else if (state->drag_kind)
                {
                    uint32_t from = 0;
                    uint32_t to = 0;
                    _widen(*editor, state->drag_kind, offset, &from, &to);
                    pyco::text::editor_set_selection(editor, carets, from, to);
                }
                else
                {
                    pyco::text::editor_set_selection(editor, carets, offset, offset);
                }
                return;
            }
            if (state->dragging && item.held && state->number_press && !state->number_dragged)
            {
                if (!item.dragging)
                {
                    return; // a number's press that has not travelled the threshold: still a click, nothing selected
                }
                state->number_dragged = true; // past it: the selection by lines begins, from the pressed line
                pyco::text::commit_composition(editor, carets);
            }
            if (state->dragging && item.held)
            {
                uint32_t offset = _offset_at(frame, content, nullptr, nullptr);
                frame->pointer_caret = true;
                if (state->drag_kind == 3)
                {
                    // A column begins when the **drag** does, not when the button goes down: the
                    // column replaces every caret with the run between the two points, so a press
                    // that has not moved would take back the caret it just added. `dragging` is
                    // the core's own threshold, which is exactly the question being asked.
                    if (item.dragging)
                    {
                        _column_carets(frame, state->press_content, content);
                    }
                }
                else if (state->drag_kind == 0)
                {
                    pyco::text::editor_set_selection(editor, carets, state->press_offset, offset);
                }
                else
                {
                    // By words or by lines: the anchor keeps the whole of what the press took and
                    // the head takes the whole of what it is over, so the selection never cuts a
                    // word or a line in half whichever way the drag went.
                    uint32_t anchor_from = 0;
                    uint32_t anchor_to = 0;
                    uint32_t head_from = 0;
                    uint32_t head_to = 0;
                    _widen(*editor, state->drag_kind, state->press_offset, &anchor_from, &anchor_to);
                    _widen(*editor, state->drag_kind, offset, &head_from, &head_to);
                    bool forward = offset >= state->press_offset;
                    pyco::text::editor_set_selection(editor, carets, forward ? anchor_from : anchor_to, forward ? head_to : head_from);
                }
            }
            if (item.released)
            {
                if (state->number_press && !state->number_dragged)
                {
                    state->number_clicked = state->number_press; // the pressed line's, wherever it was let go
                }
                state->number_press = 0;
                state->number_dragged = false;
                state->dragging = false;
            }
        }

        // ---- the keyboard ---------------------------------------------------------------------

        // What the editor is told about the text every frame, not at creation: `read_only` and the
        // language's indent, comment and pairs are the caller's and may change while the view has
        // the keyboard.
        static pyco::text::editor_options_t _editor_options(const code_document_t &document, const code_editor_options_t &options)
        {
            pyco::text::editor_options_t live = document.editor.options;
            live.single_line = false;
            live.read_only = options.read_only;
            return live;
        }

        // Which text commands are the editor's at all. A command whose option leaves it nothing to
        // do is not declared, so its chord routes on: that is how Tab leaves a read-only view and
        // how a language with no comment token lets Command+/ through.
        static bool _edits(pyco::text::edit_command_t command)
        {
            using pyco::text::edit_command_t;
            switch (command)
            {
            case edit_command_t::insert_text:
            case edit_command_t::insert_newline:
            case edit_command_t::delete_backward:
            case edit_command_t::delete_forward:
            case edit_command_t::delete_word_backward:
            case edit_command_t::delete_word_forward:
            case edit_command_t::delete_line:
            case edit_command_t::undo:
            case edit_command_t::redo:
            case edit_command_t::cut:
            case edit_command_t::paste:
            case edit_command_t::paste_text:
            case edit_command_t::transpose:
            case edit_command_t::indent:
            case edit_command_t::outdent:
            case edit_command_t::toggle_comment:
            case edit_command_t::move_lines_up:
            case edit_command_t::move_lines_down:
            case edit_command_t::duplicate:
            case edit_command_t::delete_to_line_begin:
            case edit_command_t::delete_to_line_end:
            case edit_command_t::join_lines:
                return true;
            default:
                return false;
            }
        }

        static bool _text_acts(pyco::text::edit_command_t command, const pyco::text::editor_options_t &options, bool tab_indents)
        {
            if (options.read_only && _edits(command))
            {
                return false;
            }
            if (command == pyco::text::edit_command_t::indent || command == pyco::text::edit_command_t::outdent)
            {
                // A command with nothing to do is not declared and its chord routes on, which is
                // the whole mechanism: it is how Tab leaves a read-only view, and it is how Tab
                // leaves a code *field* - one stop in a form's tab order - without either of them
                // needing a rule of its own. `indent` itself is left alone, so what a newline
                // keeps and what a bracket adds are unchanged.
                return tab_indents && (options.indentation.tabs || options.indentation.width != 0);
            }
            if (command == pyco::text::edit_command_t::toggle_comment)
            {
                return options.comment.length != 0;
            }
            return true;
        }

        static bool _code_acts(code_command_t command, const code_editor_options_t &options, const code_document_t &document, bool diagnostics)
        {
            switch (command)
            {
            case code_command_t::format_document:
            case code_command_t::format_selection:
            case code_command_t::rename_symbol:
            case code_command_t::code_actions:
                return !options.read_only && _code_question_offered(document, command); // the provider's: offered where it answers
            case code_command_t::fold:
            case code_command_t::unfold:
            case code_command_t::fold_all:
            case code_command_t::unfold_all:
                return options.folding;
            case code_command_t::find:
            case code_command_t::find_next:
            case code_command_t::find_previous:
            case code_command_t::go_to_line:
            case code_command_t::toggle_find_in_selection:
            case code_command_t::toggle_find_regex:
                return !options.no_find;
            case code_command_t::replace:
                return !options.no_find && !options.read_only;
            case code_command_t::go_to_bracket:
            case code_command_t::select_to_bracket:
                return _code_brackets_of(document).length != 0; // a language with no pairs has nothing to jump between
            case code_command_t::next_diagnostic:
            case code_command_t::previous_diagnostic:
                return diagnostics; // nothing to walk without a provider that reported some
            case code_command_t::trigger_completion:
                return !options.no_completion && !options.read_only;
            case code_command_t::trigger_signature:
            case code_command_t::show_hover:
                return !options.no_hover;
            case code_command_t::go_to_definition:
                return true; // the provider is asked when it is run; a view with none simply does nothing
            case code_command_t::navigate_back:
            case code_command_t::navigate_forward:
            case code_command_t::toggle_wrap:
            case code_command_t::toggle_whitespace:
                return true;
            case code_command_t::app:
                return true; // the app's: declared in a read-only view and a disabled one's options alike, as its row asks
            case code_command_t::none:
                return false;
            }
            return false; // a value no command is: run_code_command takes what it is given, and nothing runs it
        }

        static void _fold_all(code_document_t *document, code_view_t *view, bool folded)
        {
            if (!folded)
            {
                unfold_all_code(document, view);
                return;
            }
            uint32_t lines = pyco::text::buffer_line_count(document->editor.buffer);
            for (uint32_t line = 0; line < lines; line++)
            {
                bool refused = false;
                if (!code_line_hidden(document, view, line))
                {
                    _code_fold_line(document, view, line, true, &refused); // the outermost first, so what it hides is never asked about
                }
                if (refused)
                {
                    return; // said once: the folds made so far stay, the rest of the lines are not asked
                }
            }
        }

        // The Command-held word, underlined in `link` **only where the provider has somewhere to
        // go**. Without that condition the underline is a promise the click cannot keep, which is
        // the one thing worse than no underline at all - so a provider with a null `definition`
        // shows none, and a word it has no answer for shows none either.
        //
        // The answer is a provider call and the pointer moves every frame, so it is kept: the
        // word, the buffer's version, the version the analysis was acknowledged at and the
        // analysis's generation are what say it is still the same question.
        static void _code_link_under(_code_frame_t *frame, const item_t &item, bool over_word, uint32_t begin, uint32_t end)
        {
            _code_link_t *link = &frame->state->link;
            _code_link_answer_t *answer = link->answer;
            frame->link_begin = 0;
            frame->link_end = 0;
            link->drawn_begin = 0;
            link->drawn_end = 0;
            const pyco::text::language_provider_t *provider = code_provider(*frame->document);
            bool held = (modifiers(frame->builder) & (application::MODIFIER_SUPER | application::MODIFIER_CONTROL)) != 0;
            if (!over_word || !held || frame->options.no_hover || frame->disabled || !provider || !provider->definition)
            {
                answer->known = false;
                return;
            }
            // **The analysis's generation is in the key**. Two providers acknowledge the
            // same version - the buffer's - so a version alone cannot tell the one that came in from
            // the one it replaced; it was only right while a swap left a frame with nothing
            // acknowledged, which a first look sent at once no longer does. The generation moves at
            // every provider set and every publish taken, whatever the frames between.
            if (!answer->known || answer->begin != begin || answer->end != end || answer->version != frame->document->editor.buffer.version ||
                answer->acknowledged != _code_acknowledged(*frame->document) || answer->serial != _code_analysis_serial(*frame->document))
            {
                answer->begin = begin;
                answer->end = end;
                answer->version = frame->document->editor.buffer.version;
                answer->answered = _code_definition_at(*frame->document, begin, _code_scratch()).found;
                answer->acknowledged = _code_acknowledged(*frame->document); // after the call, which reads what the provider published first
                answer->serial = _code_analysis_serial(*frame->document);
                answer->known = true;
            }
            if (answer->answered)
            {
                frame->link_begin = begin;
                frame->link_end = end;
            }
            link->drawn_begin = frame->link_begin;
            link->drawn_end = frame->link_end;
            PYCO_UNUSED(item);
        }

        // The keyboard's hover: about the word the caret is in, and kept until something moves.
        // The pointer's dwell is the same layer with a different anchor and a delay in front of it.
        static void _code_show_caret_hover(_code_frame_t *frame)
        {
            const pyco::text::editor_t &editor = frame->document->editor;
            pyco::text::caret_set_t carets = frame->view->carets;
            uint32_t caret = pyco::text::editor_caret(editor, carets, 0).head;
            uint32_t from = 0;
            uint32_t to = 0;
            if (!pyco::text::buffer_word_within(editor.buffer, caret, CODE_POINTED_WORD_BYTES, &from, &to)) // the same word the pointer's hover is about, bounded alike
            {
                from = to = caret;
            }
            frame->state->hover.from_caret = to > from;
            frame->state->hover.dwelling = false;
            frame->state->hover.dismissed = false; // asked for by name: a popup dismissed on this word opens again
            frame->state->hover.from_version = editor.buffer.version;
            frame->state->hover.word_begin = from;
            frame->state->hover.word_end = to;
        }

        // Go to definition. A place in this document is a jump like any other - the stack is
        // pushed with where it left, the caret moves, and the view *centres* on it rather than
        // scrolling it just into view, because arriving at a definition with it on the last row
        // tells you nothing about what surrounds it. A place in another file is reported and
        // nothing moves: a document is the app's, and so is whatever holds them.
        // The definition of the word at `offset` (buffer bytes), from wherever the caret is: the
        // chord asks about the caret's word, a Command+click about the word it was underlining.
        static void _code_go_to_definition_at(_code_frame_t *frame, uint32_t offset)
        {
            code_document_t *document = frame->document;
            uint32_t head = pyco::text::editor_caret(document->editor, frame->view->carets, 0).head;
            _code_definition_t answer = _code_definition_at(*document, offset, _code_scratch());
            if (!answer.found)
            {
                return;
            }
            if (!answer.local)
            {
                // Copied into the frame's arena: the provider wrote it into the scratch it was
                // handed, and the caller reads it after `code_editor` returns - this frame, which
                // is exactly as long as the arena lives.
                pyco::text::location_t location = {};
                location.path = format(frame->builder, "%s", answer.path);
                location.position = answer.position;
                _code_jumped(frame, head, head, location);
                return;
            }
            push_code_navigation(document, frame->view, head);
            pyco::text::editor_set_selection(&document->editor, frame->view->carets, answer.offset, answer.offset);
            _code_jumped(frame, head, answer.offset);
            frame->center_caret = true;
        }

        static void _run_code_command(_code_frame_t *frame, code_command_t command)
        {
            code_document_t *document = frame->document;
            uint32_t line = frame->caret_line;
            switch (command)
            {
            case code_command_t::fold:
                fold_code(document, frame->view, line, true);
                break;
            case code_command_t::unfold:
                if (!fold_code(document, frame->view, line, false))
                {
                    // Nothing folded on this line: the fold the caret is *inside* is what the
                    // person means, which is the innermost one holding it.
                    uint32_t folds = code_fold_count(document, frame->view);
                    uint32_t best = 0;
                    bool found = false;
                    for (uint32_t index = 0; index < folds; index++)
                    {
                        uint32_t head = 0;
                        uint32_t last = 0;
                        if (code_fold_bounds(document, frame->view, index, &head, &last) && line > head && line <= last && (!found || head > best))
                        {
                            best = head;
                            found = true;
                        }
                    }
                    if (found)
                    {
                        fold_code(document, frame->view, best, false);
                    }
                }
                break;
            case code_command_t::fold_all:
                _fold_all(document, frame->view, true);
                break;
            case code_command_t::unfold_all:
                _fold_all(document, frame->view, false);
                break;
            case code_command_t::find:
            case code_command_t::replace:
                // Opening seeds the query from the selection, or from the word under the caret,
                // and hands the field the keyboard - which is what every editor does and what
                // makes Command+F on a selected word one keystroke rather than three.
                frame->view->find.open = true;
                frame->view->find.replace_mode = command == code_command_t::replace;
                frame->view->find._focus_query = true;
                {
                    // **Over a selection of more than one line it is find in selection**:
                    // several lines selected and Find pressed means "in here". Scoped to it - a scope there was is
                    // taken again - and seeded with nothing, which a query across a line break would not find. Within
                    // a line it seeds as ever and leaves the scope as it is.
                    const pyco::text::editor_t &editor = frame->document->editor;
                    pyco::text::caret_t caret = pyco::text::editor_caret(editor, frame->view->carets, 0);
                    if (pyco::text::buffer_line_of(editor.buffer, caret.anchor) != pyco::text::buffer_line_of(editor.buffer, caret.head))
                    {
                        _code_find_scope_again(frame);
                        break;
                    }
                }
                _code_find_seed(frame);
                break;
            case code_command_t::toggle_find_regex:
                // The query read as a pattern, or as the letters it is: the walk asks the question again at the next
                // frame, the strip open or shut - F3's search with it shut reads the same toggle.
                frame->view->find.regex = !frame->view->find.regex;
                break;
            case code_command_t::toggle_find_in_selection:
                // Open, it turns the scope on or off - on, taken from the selection again. Shut, it opens find over the
                // selection, scoped to it whatever it spans, the query kept: "find in here".
                if (frame->view->find.open && frame->view->find.in_selection)
                {
                    frame->view->find.in_selection = false;
                    break;
                }
                frame->view->find.open = true;
                frame->view->find._focus_query = true;
                _code_find_scope_again(frame);
                break;
            case code_command_t::find_next:
            case code_command_t::find_previous:
                if (!frame->view->find.query[0])
                {
                    _code_find_seed(frame); // F3 with no strip searches what the caret is on, as every editor's does
                }
                if (!frame->view->find.open)
                {
                    // **The strip shut, the file is searched**: the walk's list covers what is drawn, and walked
                    // past it, F3 wrapped to the first match on screen instead of going on down the file.
                    _code_find_seek(frame, command == code_command_t::find_next);
                    break;
                }
                _code_find_synchronise(frame, true); // the matches this frame, not next: the caret moves now
                _code_find_move(frame, command == code_command_t::find_next);
                break;
            case code_command_t::go_to_line:
                frame->view->find.go_to_open = true;
                break;
            case code_command_t::navigate_back:
            case code_command_t::navigate_forward:
            {
                // A step through the view's stack is a jump like the rest; one with nothing left
                // there is the app's to carry on with, into the file it was in before.
                bool back = command == code_command_t::navigate_back;
                uint32_t from = pyco::text::editor_caret(document->editor, frame->view->carets, 0).head;
                if (back ? code_navigate_back(document, frame->view) : code_navigate_forward(document, frame->view))
                {
                    _code_jumped(frame, from, pyco::text::editor_caret(document->editor, frame->view->carets, 0).head);
                }
                else
                {
                    frame->navigate_past = back ? code_navigate_past_t::back : code_navigate_past_t::forward;
                }
                break;
            }
            case code_command_t::go_to_bracket:
            case code_command_t::select_to_bracket:
            {
                uint32_t open_offset = 0;
                uint32_t close_offset = 0;
                if (!_code_brackets(frame, &open_offset, &close_offset))
                {
                    break;
                }
                uint32_t head = pyco::text::editor_caret(document->editor, frame->view->carets, 0).head;
                bool at_open = head == open_offset || head == open_offset + 1;
                uint32_t target = at_open ? close_offset : open_offset;
                if (command == code_command_t::select_to_bracket)
                {
                    // The whole of what the pair holds, the brackets included: what a person
                    // means by "select to the bracket" is the block, not the gap inside it.
                    pyco::text::editor_set_selection(&document->editor, frame->view->carets, open_offset, close_offset + 1);
                    break;
                }
                push_code_navigation(document, frame->view, head);
                pyco::text::editor_set_selection(&document->editor, frame->view->carets, target, target);
                _code_jumped(frame, head, target);
                break;
            }
            case code_command_t::next_diagnostic:
            case code_command_t::previous_diagnostic:
            {
                // From the caret, in the direction asked, wrapping around: the same walk the find
                // strip does over its matches, over a list that is already in file order.
                const pyco::text::diagnostic_t *list = nullptr;
                uint32_t count = code_document_diagnostics(*document, &list);
                if (!count)
                {
                    break;
                }
                uint32_t head = pyco::text::editor_caret(document->editor, frame->view->carets, 0).head;
                uint32_t caret_line = pyco::text::buffer_line_of(document->editor.buffer, head);
                uint32_t chosen = command == code_command_t::next_diagnostic ? 0 : count - 1;
                bool found = false;
                for (uint32_t step = 0; step < count && !found; step++)
                {
                    uint32_t index = command == code_command_t::next_diagnostic ? step : count - 1 - step;
                    uint32_t at = pyco::text::buffer_line_of(document->editor.buffer, list[index].begin);
                    found = command == code_command_t::next_diagnostic ? at > caret_line : at < caret_line;
                    chosen = found ? index : chosen;
                }
                uint32_t target = list[chosen].begin; // bytes of the text as it is now
                push_code_navigation(document, frame->view, head);
                pyco::text::editor_set_selection(&document->editor, frame->view->carets, target, target);
                _code_jumped(frame, head, target);
                break;
            }
            case code_command_t::trigger_completion:
                frame->state->completion.open = true;
                frame->state->completion.highlight = -1;
                frame->state->completion.typed_run = 0;
                break;
            case code_command_t::trigger_signature:
                frame->state->signature_open = true;
                break;
            case code_command_t::show_hover:
                _code_show_caret_hover(frame);
                break;
            case code_command_t::go_to_definition:
                _code_go_to_definition_at(frame, pyco::text::editor_caret(frame->document->editor, frame->view->carets, 0).head);
                break;
            case code_command_t::toggle_wrap:
                frame->view->wrap = !frame->wrap;
                frame->view->wrap_toggled = true;
                break;
            case code_command_t::toggle_whitespace:
                frame->view->whitespace = !frame->whitespace;
                frame->view->whitespace_toggled = true;
                break;
            case code_command_t::format_document:
            case code_command_t::format_selection:
            case code_command_t::rename_symbol:
            case code_command_t::code_actions:
                _code_question_command(frame, command);
                break;
            case code_command_t::app: // a binding's alone, taken in `_keys`: no number reaches here
            case code_command_t::none:
                break;
            }
        }

        // What an app asked for through `run_code_command`, in the order it asked, ahead of this
        // frame's chords and through their path: the same gate and the same command, so a door and
        // a chord can never do two different things.
        static void _queued_commands(_code_frame_t *frame)
        {
            for (uint32_t index = 0; index < frame->view->_command_count; index++)
            {
                code_command_t command = frame->view->_commands[index];
                if (_code_acts(command, frame->options, *frame->document, frame->diagnostics))
                {
                    _run_code_command(frame, command);
                }
            }
        }

        // The chords, in the order they are looked up: a chord that edits is an edit, so the text
        // keymap goes first and the view's own table only ever sees what is left.
        static void _keys(_code_frame_t *frame, const item_t &item, const pyco::text::keymap_t &keymap, const code_keymap_t &code, const pyco::text::edit_arguments_t &motion)
        {
            pyco::text::editor_t *editor = &frame->document->editor;
            pyco::text::caret_set_t carets = frame->view->carets;
            for (uint32_t index = 0; index < item.key_count; index++)
            {
                const key_event_t &event = item.keys[index];
                // The completion popup's chords, first and unconditionally. This is what
                // `_editing_options_t::reserved` is for a control inside a field, said for a view
                // whose keys are two whole keymaps: Down must walk the list rather than move the
                // caret, and Escape must close the list rather than drop the secondary carets.
                if (_code_completion_key(frame, event, frame->completion_count))
                {
                    frame->completion_accept = event.key == application::key_t::enter || event.key == application::key_t::tab;
                    continue;
                }
                // **An app's key first** (`code_command_t::app`): the first row with the chord being the app's, it is
                // reported and nothing else - before the editing core, so Enter, Tab and a letter bound so never edit.
                const code_binding_t *row = _code_binding(code, event.key, event.modifiers);
                if (row && row->command == code_command_t::app)
                {
                    frame->app_command = row->app_command;
                    continue;
                }
                pyco::text::edit_command_t command = pyco::text::lookup(keymap, event.key, event.modifiers);
                if (command != pyco::text::edit_command_t::none && _text_acts(command, editor->options, !frame->options.no_tab_indent))
                {
                    pyco::text::edit_arguments_t arguments = motion;
                    arguments.time = frame->now;
                    if (apply(editor, carets, command, arguments))
                    {
                        continue;
                    }
                }
                if (event.key == application::key_t::escape && event.modifiers == 0)
                {
                    // Nothing binds Escape, and it is declared only while there is more than one
                    // caret: a view with one lets it through to whatever is outside - a dialog,
                    // a panel - exactly as an unedited field does.
                    apply(editor, carets, pyco::text::edit_command_t::remove_secondary_carets);
                    continue;
                }
                code_command_t own = _code_lookup(code, event.key, event.modifiers);
                if (own != code_command_t::none && _code_acts(own, frame->options, *frame->document, frame->diagnostics))
                {
                    _run_code_command(frame, own);
                }
            }
        }

        static uint32_t _preedit_caret(string_t preedit, int32_t characters)
        {
            if (characters < 0)
            {
                return preedit.length;
            }
            uint32_t offset = 0;
            for (int32_t index = 0; index < characters && offset < preedit.length; index++)
            {
                uint32_t codepoint = 0;
                offset = pyco::text::decode(preedit, offset, &codepoint);
            }
            return offset;
        }

        static void _typed_text(_code_frame_t *frame, const char *typed)
        {
            pyco::text::editor_t *editor = &frame->document->editor;
            pyco::text::caret_set_t carets = frame->view->carets;
            _code_completion_typed(frame, typed);          // a trigger character, or the second identifier character of a run
            pyco::text::clear_composition(editor, carets); // the typed text *is* what the IME committed
            pyco::text::edit_arguments_t arguments = {};
            arguments.text = string(typed);
            arguments.time = frame->now;
            apply(editor, carets, pyco::text::edit_command_t::insert_text, arguments);
        }

        static void _typing(_code_frame_t *frame, const item_t &item)
        {
            pyco::text::editor_t *editor = &frame->document->editor;
            pyco::text::caret_set_t carets = frame->view->carets;
            if (item.typed && item.typed[0] && !frame->read_only)
            {
                if (!item.editing && _code_completion_commits(*frame, item.typed))
                {
                    // A commit character of the chosen row (B7): the row is accepted first, by the popup, and the text
                    // is typed after it - "(" after `printf` is `printf(`.
                    frame->completion_typed = item.typed;
                    frame->completion_commit = item.typed[0];
                }
                else
                {
                    _typed_text(frame, item.typed);
                }
            }
            if (item.editing && !frame->read_only)
            {
                string_t preedit = string(item.editing);
                if (preedit.length)
                {
                    pyco::text::set_composition(editor, carets, preedit, _preedit_caret(preedit, item.editing_start));
                }
                else
                {
                    pyco::text::clear_composition(editor, carets);
                }
            }
        }

        // ---- the visible rows ---------------------------------------------------------------------

        // **An offset's place in the content**, in points: the line's first text row - the map's,
        // with the sections over the line's text - plus the row `within` its paragraph, and the x
        // the paragraph draws the drawn offset at; one point wide and a row tall. The one place
        // the view turns an offset into a place: the caret, the word under the pointer and
        // `code_offset_rectangle` all ask it, so the three can never disagree.
        static rectangle_t _code_place(float32_t text_left, float32_t row_points, float32_t scale, uint32_t text_row, const pyco::text::paragraph_t *paragraph, uint32_t drawn, uint32_t within)
        {
            rectangle_t place = {text_left, (float32_t)(text_row + within) * row_points, CARET_WIDTH, row_points};
            if (paragraph)
            {
                place.x = text_left + pyco::text::caret_rectangle(*paragraph, drawn).x / scale;
            }
            return place;
        }

        // Where the primary caret is in the content, in points: inside the preedit when there is
        // one, where the IME's own caret is.
        static rectangle_t _caret_rectangle(_code_frame_t *frame)
        {
            const pyco::text::editor_t &editor = frame->document->editor;
            pyco::text::caret_set_t carets = frame->view->carets;
            uint32_t offset = pyco::text::editor_caret(editor, carets, 0).head;
            uint32_t line = minimum(pyco::text::buffer_line_of(editor.buffer, offset), frame->line_count ? frame->line_count - 1 : 0);
            // The row the preedit is in while there is one - the caret is inside it - else the caret's.
            pyco::text::composition_t composition = pyco::text::editor_composition(editor, carets);
            bool composing = composition.active && composition.text.length && pyco::text::buffer_line_of(editor.buffer, composition.offset) == line;
            _code_row_t row = _code_view_row(*frame, line, _code_view_row_at(*frame, line, composing ? composition.offset : offset));
            _code_preedit_t preedit = _preedit_on_row(editor, carets, row);
            uint32_t drawn = preedit.length ? preedit.at + minimum(composition.caret, preedit.length) : _code_to_drawn(preedit, offset - row.begin);
            const pyco::text::paragraph_t *paragraph = _code_row_paragraph(frame, row);
            uint32_t within = _code_visual_before(*frame, line, row.row) + (paragraph ? pyco::text::line_of(*paragraph, drawn) : 0);
            return _code_place(frame->text_left, frame->row_points, frame->scale, _code_text_row(*frame, line), paragraph, drawn, within);
        }

        // The word under the pointer, as a byte range and as the place the hover hangs from, in
        // the view's own points from its top-left (the hover layer stands beside the view at it):
        // what a hover is about and what a Command-held underline is drawn
        // on. The word is the one the byte **under** the pointer is in (`pointer_byte`), never the
        // one nearest it - past a line's end, below the last line or on a section's rows there is
        // none. `word_at` from the cluster's first byte is the run that byte is in, so this and a
        // double click on it always name the same word.
        static bool _code_pointer_word(_code_frame_t *frame, uint32_t *begin, uint32_t *end, rectangle_t *box)
        {
            const _code_byte_t &byte = frame->pointer_byte;
            if (!byte.found)
            {
                return false;
            }
            const pyco::text::editor_t &editor = frame->document->editor;
            pyco::text::caret_set_t carets = frame->view->carets;
            uint32_t from = 0;
            uint32_t to = 0;
            // In place and bounded: the word, never the line, and no word longer than one a hover is
            // about - asked every frame the pointer rests on the text.
            if (!pyco::text::buffer_word_within(editor.buffer, byte.begin, CODE_POINTED_WORD_BYTES, &from, &to))
            {
                return false;
            }
            // Whitespace is a run like any other to `word_at`, and a tooltip over the gap between
            // two words is a tooltip about nothing.
            if (to <= from || pyco::text::buffer_at(editor.buffer, from) == ' ' || pyco::text::buffer_at(editor.buffer, from) == '\t')
            {
                return false;
            }
            *begin = from;
            *end = to;
            // The box is what the layer hangs from and nothing more: where the word starts **on
            // the row the pointer is on** - a word a wrap broke in two is two pieces, and the
            // tooltip hangs below the one being pointed at - that row's top and its height. It has
            // no width, because nothing reads one. The start is in the paragraph's own offsets,
            // which have the preedit spliced in.
            // A cut line's row is the byte-row the pointer is on and its paragraph has one line; a
            // wrapped line's is the whole line, the pointer on one of its paragraph's lines.
            uint32_t paragraph_line = 0;
            _code_row_t row = _code_view_row(*frame, byte.line, _code_visual_find(*frame, byte.line, byte.row, &paragraph_line));
            const pyco::text::paragraph_t *paragraph = _code_row_paragraph(frame, row);
            bool on_row = paragraph && paragraph_line < paragraph->line_count;
            uint32_t drawn_from = 0;
            if (on_row)
            {
                _code_preedit_t preedit = _preedit_on_row(editor, carets, row);
                drawn_from = maximum(_code_to_drawn(preedit, from > row.begin ? from - row.begin : 0), paragraph->lines[paragraph_line].byte_begin); // the paragraph's offsets are the row's
            }
            rectangle_t place = _code_place(frame->text_left, frame->row_points, frame->scale, _code_text_row(*frame, byte.line), on_row ? paragraph : nullptr, drawn_from, byte.row);
            scroll_offset_t at = _code_scroll(frame);
            *box = {place.x - (float32_t)at.x, place.y - (float32_t)at.y, 0.0f, place.height}; // the view's own points from its corner, which a layer beside the view is placed by
            return true;
        }

        // The caret in **the view's own points from its top-left**, which is what a layer beside
        // the view is placed by (floating_options_t::anchor_point with `anchor_id` and `at_point`):
        // the content rectangle less the scroll offset. All of it this frame's,
        // and the solve places it from where the view is drawn in this frame - so the layer rides
        // the view through a zoom, a scroll and a placement, the move's first frame included.
        static rectangle_t _code_offset_place(_code_frame_t *frame, uint32_t offset); // below, with the range reveal

        rectangle_t _code_offset_local(_code_frame_t *frame, uint32_t offset)
        {
            rectangle_t place = _code_offset_place(frame, offset);
            scroll_offset_t at = _code_scroll(frame);
            return {place.x - (float32_t)at.x, place.y - (float32_t)at.y, place.width, place.height};
        }

        rectangle_t _code_caret_local(_code_frame_t *frame)
        {
            rectangle_t local = _caret_rectangle(frame);
            scroll_offset_t at = _code_scroll(frame);
            return {local.x - (float32_t)at.x, local.y - (float32_t)at.y, local.width, local.height};
        }

        // A rectangle of the content back into view, with `margin` points kept between it and the
        // edge it was brought to. The margin is the caller's to say, because it is about what the
        // rectangle *is*: a caret the arrows walk to the edge is kept CODE_REVEAL_ROWS clear of it
        // so the next line can be read before it is reached, and a caret the pointer placed is
        // where the pointer is and needs none - a press on the last visible row that scrolled the
        // view would move the text under a button still held, and the frames after it would read
        // that as a drag over the lines that slid under it (past the edge, a drag scrolls by
        // exactly what it went past, which is auto-scroll). A pane is not a caret walking
        // anywhere and needs none either.
        // ---- the view the app owns ---------------------------------------------------

        // One counter for the whole process, so a serial names one view whatever window it is drawn in.
        static atomic_int64_t g_code_view_serials;

        static void _code_view_top_place(code_document_t *document, code_view_t *view);

        bool attach_code_view(code_document_t *document, code_view_t *view)
        {
            if (!document || !view)
            {
                return false;
            }
            if (!_code_ensure(document, nullptr)) // the editor its carets attach to
            {
                return false; // said, the document as it was
            }
            if (!view->_serial)
            {
                view->_serial = (uint64_t)atomic_add(&g_code_view_serials, 1) + 1;
            }
            if (!view->carets.generation)
            {
                view->carets = pyco::text::attach_carets(&document->editor);
                if (!view->carets.generation)
                {
                    return false;
                }
                _code_view_top_place(document, view); // a scroll written before the attach is placed now
                return true;
            }
            if (!pyco::text::carets_attached(document->editor, view->carets))
            {
                set_error("ui: code_editor: the view is another document's - a view is drawn over the document it was first given, and freed with free_code_view");
                return false;
            }
            return true;
        }

        void _code_jumped(_code_frame_t *frame, uint32_t from, uint32_t to, const pyco::text::location_t &location)
        {
            frame->jumped = true;
            frame->jump.from = from;
            frame->jump.to = to;
            frame->jump.location = location;
        }

        // Where the view's line and place in it are, in the container's points: the rows above the
        // line in this frame's map - folds, wraps and sections included - and the place inside it.
        //
        // A wrapped line longer than a row is held by **the byte its top row begins at**:
        // the row it is now is its byte-row's - laid out, being at the top - and the rows of
        // the byte-rows before it, which the tree knows exactly or as an estimate. So a correction
        // above the top moves the container with the text, and never the text under it.
        static bool _code_scroll_by_offset(const _code_frame_t &frame, uint32_t line, const code_scroll_t &scroll)
        {
            if (!frame.wraps || _code_line_rows(frame, line) < 2)
            {
                return false;
            }
            uint32_t above = _code_text_row(frame, line) - _line_map_row_of(frame.state->map, line);
            return scroll.offset || scroll.row == above;
        }

        static scroll_offset_t _code_scroll_points(_code_frame_t *frame_pointer)
        {
            const _code_frame_t &frame = *frame_pointer;
            const code_scroll_t &scroll = frame.view->_scroll;
            uint32_t line = minimum(scroll.line, frame.line_count ? frame.line_count - 1 : 0);
            float64_t within = (float64_t)scroll.row;
            if (_code_scroll_by_offset(frame, line, scroll))
            {
                const pyco::text::editor_t &editor = frame.document->editor;
                uint32_t begin = pyco::text::buffer_line_offset(editor.buffer, line);
                _code_row_t last = _code_view_row(frame, line, _code_line_rows(frame, line) - 1);
                uint32_t at = begin + minimum(scroll.offset, last.text_end - begin);
                _code_row_t piece = _code_view_row(frame, line, _code_view_row_at(frame, line, at));
                const pyco::text::paragraph_t *paragraph = _code_row_paragraph(frame_pointer, piece);
                uint32_t drawn = _code_to_drawn(_preedit_on_row(editor, frame.view->carets, piece), at - piece.begin);
                uint32_t above = _code_text_row(frame, line) - _line_map_row_of(frame.state->map, line);
                within = (float64_t)(above + _code_visual_before(frame, line, piece.row) + (paragraph ? pyco::text::line_of(*paragraph, drawn) : 0));
            }
            float64_t row = (float64_t)_line_map_row_of(frame.state->map, line) + within + (float64_t)clamp(scroll.fraction, 0.0f, 1.0f);
            float64_t digit = (float64_t)(frame.scale > 0.0f ? frame.digit_pixels / frame.scale : frame.digit_pixels);
            float64_t y = row * (float64_t)frame.row_points;
            // At line 1's top, as far into find's room as the container was last read; a record placed anywhere else
            // is below the room, which it then says nothing of.
            float32_t shown = minimum(frame.state->find_walk->widget.room_shown, _code_find_room(frame));
            return {(float64_t)maximum(scroll.columns, 0.0f) * digit, y > 0.0 ? y : -(float64_t)shown};
        }

        // The top line's mark, placed again at the start of the scroll's line: watching nothing, so
        // no edit removes it - a deleted top line leaves it where the deletion began, which is the
        // line that is at the top now - and owned by the view's carets, so it goes with the view.
        static void _code_view_top_place(code_document_t *document, code_view_t *view)
        {
            pyco::text::editor_t *editor = &document->editor;
            uint32_t lines = pyco::text::buffer_line_count(editor->buffer);
            uint32_t line = minimum(view->_scroll.line, lines ? lines - 1 : 0);
            pyco::text::remove_mark(editor, view->_top);
            pyco::text::mark_description_t description = {};
            description.kind = pyco::text::mark_kind_t::anchor;
            // At the top row's first byte, which every edit before it moves - its own line's included.
            uint32_t begin = pyco::text::buffer_line_offset(editor->buffer, line);
            uint32_t end = line + 1 < lines ? pyco::text::buffer_line_offset(editor->buffer, line + 1) : pyco::text::buffer_length(editor->buffer);
            if (end > begin && pyco::text::buffer_at(editor->buffer, end - 1) == '\n')
            {
                end--;
            }
            if (end > begin && pyco::text::buffer_at(editor->buffer, end - 1) == '\r')
            {
                end--;
            }
            description.offset = begin + minimum(view->_scroll.offset, end - begin); // inside the line's text: its ending is the next line's start
            description.begin = description.offset;
            description.end = description.offset;
            description.owner = view->carets;
            view->_top = pyco::text::add_mark(editor, description);
        }

        code_scroll_t code_view_scroll(const code_document_t &document, const code_view_t &view)
        {
            code_scroll_t scroll = view._scroll;
            uint32_t top = 0;
            if (pyco::text::mark_where(document.editor, view._top, &top))
            {
                scroll.line = pyco::text::buffer_line_of(document.editor.buffer, top);
                scroll.offset = top - pyco::text::buffer_line_offset(document.editor.buffer, scroll.line);
            }
            return scroll;
        }

        void scroll_code_view(code_document_t *document, code_view_t *view, const code_scroll_t &scroll)
        {
            if (!document || !view)
            {
                return;
            }
            bool attached = view->carets.generation && document->editor.allocator && pyco::text::carets_attached(document->editor, view->carets);
            if (view->carets.generation && !attached)
            {
                set_error("ui: scroll_code_view: the view is another document's - a view is scrolled over the document it is drawn with");
                return;
            }
            view->_scroll = scroll;
            if (attached)
            {
                _code_view_top_place(document, view);
                view->_scrolled_placed = pyco::text::carets_placed_version(document->editor, view->carets); // written after them: they are seen, and the scroll stands
            }
        }

        float32_t _code_find_room(const _code_frame_t &frame) { return frame.state->find_walk->widget.room; }

        // **What a pinned band covers, drawn or not** (`code_pinned_t`): its height whenever it has one - so a reveal, the
        // caret kept in view and a page never depend on whether this frame's top has a head above it - and never more than
        // the view less a row, or nothing could be revealed under it.
        float32_t _code_pinned_cover(const _code_frame_t &frame, float32_t viewport_height)
        {
            float32_t height = frame.options.pinned.height;
            if (!(height > 0.0f))
            {
                return 0.0f; // none, or not a number
            }
            return minimum(height, maximum(0.0f, viewport_height - frame.row_points));
        }

        scroll_offset_t _code_scroll(const _code_frame_t *frame)
        {
            scroll_offset_t at = scroll_offset(frame->builder, frame->id);
            return {at.x, at.y - (float64_t)_code_find_room(*frame)};
        }

        void _code_set_scroll(_code_frame_t *frame, scroll_offset_t at)
        {
            set_scroll_offset(frame->builder, frame->id, {at.x, at.y + (float64_t)_code_find_room(*frame)});
        }

        float64_t _code_content_height(const _code_frame_t &frame, float32_t viewport_height)
        {
            float32_t page = frame.options.no_scroll_past_end ? 0.0f : maximum(0.0f, viewport_height - frame.row_points);
            float64_t room = (float64_t)_code_find_room(frame);
            float64_t content = (float64_t)frame.state->map.total_rows * (float64_t)frame.row_points + (float64_t)page + room;
            // **Never too short to stand the text where it stood**: a file shorter than the view with no page past its
            // end would clamp an offset moved by the room, and the text would drop by it at the opening.
            return room > 0.0 ? maximum(content, room + (float64_t)viewport_height) : content;
        }

        // The other way: a container's place, as the line at its top and the place in it - what
        // the view takes when something that is not the view moved the container.
        static void _code_scroll_from_points(_code_frame_t *frame, scroll_offset_t at)
        {
            code_view_t *view = frame->view;
            // Scrolled into find's room: the record says line 1's top, and how far above it is kept beside it.
            frame->state->find_walk->widget.room_shown = (float32_t)clamp(-at.y, 0.0, (float64_t)_code_find_room(*frame));
            float64_t rows = frame->row_points > 0.0f ? maximum(at.y, 0.0) / (float64_t)frame->row_points : 0.0;
            // A place within CODE_SCROLL_SAME of a row's top is that row's top: a line and a fraction
            // say a point to within floating error, and 14 rows read back as 13.9999998 is row 14,
            // not row 13 and all of it.
            uint32_t row = frame->row_points > 0.0f ? (uint32_t)floor(rows + CODE_SCROLL_SAME / (float64_t)frame->row_points) : 0;
            uint32_t within = 0;
            uint32_t line = _line_map_line_at(frame->state->map, row, &within);
            view->_scroll.line = line;
            view->_scroll.row = within;
            view->_scroll.offset = 0;
            // A text row of a long wrapped line: held by the byte it begins at.
            uint32_t text_within = 0;
            if (frame->wraps && _code_line_rows(*frame, line) > 1 && _code_row_is_text(*frame, line, within, &text_within))
            {
                uint32_t sub = 0;
                _code_row_t piece = _code_view_row(*frame, line, _code_visual_find(*frame, line, text_within, &sub));
                const pyco::text::paragraph_t *paragraph = _code_row_paragraph(frame, piece);
                uint32_t drawn = paragraph && paragraph->line_count ? paragraph->lines[minimum(sub, paragraph->line_count - 1)].byte_begin : 0;
                _code_preedit_t preedit = _preedit_on_row(frame->document->editor, view->carets, piece);
                view->_scroll.offset = piece.begin + _code_to_local(preedit, drawn) - pyco::text::buffer_line_offset(frame->document->editor.buffer, line);
            }
            view->_scroll.fraction = (float32_t)maximum(rows - (float64_t)row, 0.0);
            float64_t digit = (float64_t)(frame->scale > 0.0f ? frame->digit_pixels / frame->scale : frame->digit_pixels);
            view->_scroll.columns = digit > 0.0 ? (float32_t)(maximum(at.x, 0.0) / digit) : 0.0f;
            _code_view_top_place(frame->document, view);
        }

        // **The scroll is the view's**, kept as a line and a place in it, and the container is put
        // where that says at every frame - after the map has taken this frame's edits, so a line
        // inserted above it, a fold, a wrap toggled or a zoom leaves the same text at the top. The
        // line is read back from its mark, which every edit moved as it was made - another view's
        // ten thousand of them included - and which `scroll_code_view` placed when the app wrote. A container
        // somewhere other than where the view left it was moved by something else - the wheel, a
        // thumb, an eased leg - and the view takes its place from it; never in the frame the view
        // is new to this window, or before the element has been laid out, when the container is
        // where nothing put it.
        static void _code_scroll_take(_code_frame_t *frame, bool fresh)
        {
            code_view_t *view = frame->view;
            uint32_t top = 0;
            if (pyco::text::mark_where(frame->document->editor, view->_top, &top))
            {
                view->_scroll.line = pyco::text::buffer_line_of(frame->document->editor.buffer, top);
                view->_scroll.offset = top - pyco::text::buffer_line_offset(frame->document->editor.buffer, view->_scroll.line); // moved with the text before it on its line
            }
            else
            {
                _code_view_top_place(frame->document, view); // the text was replaced, and the mark with it
            }
            scroll_offset_t at = _code_scroll(frame);
            bool laid_out = element_result(frame->builder, frame->id).present;
            if (!fresh && laid_out && (at.x != frame->state->pushed.x || at.y != frame->state->pushed.y))
            {
                // Moved by something else: the container is right this frame, and the view's place
                // is read from it - and the container left alone, an eased leg still running.
                _code_scroll_from_points(frame, at);
                frame->state->pushed = at;
                return;
            }
            // Where the view's place is now. A line and a fraction of a row say a point to within
            // floating error and no closer, so a difference below CODE_SCROLL_SAME is the place
            // read back, not a move - pushing it would nudge a container nothing moved.
            scroll_offset_t wanted = _code_scroll_points(frame);
            if (fresh || fabs(wanted.x - at.x) > CODE_SCROLL_SAME || fabs(wanted.y - at.y) > CODE_SCROLL_SAME)
            {
                _code_set_scroll(frame, wanted);
                frame->state->pushed = wanted;
                return;
            }
            frame->state->pushed = at;
        }

        // The end of the frame: a reveal this frame moved the container, and the view follows it.
        static void _code_scroll_keep(_code_frame_t *frame)
        {
            scroll_offset_t at = _code_scroll(frame);
            if (at.x != frame->state->pushed.x || at.y != frame->state->pushed.y)
            {
                _code_scroll_from_points(frame, at);
                frame->state->pushed = at;
            }
        }

        // Where the container goes to bring a rectangle of the content into view by the least
        // scroll, `margin` points clear of the edge it comes to - where it already is, when it is in
        // view.
        static scroll_offset_t _revealed_offset(_code_frame_t *frame, const rectangle_t &target, vector2_t viewport, float32_t margin)
        {
            scroll_offset_t at = _code_scroll(frame);
            float64_t x = at.x;
            float64_t y = at.y;
            x = minimum(x, (float64_t)maximum(0.0f, target.x - frame->gutter_points - CODE_TEXT_PADDING));
            x = maximum(x, (float64_t)(target.x + target.width - viewport.x));
            float64_t top = -(float64_t)_code_find_room(*frame);                 // find's room above line 1, while the widget is open
            float64_t cover = (float64_t)_code_pinned_cover(*frame, viewport.y); // ... and a pinned band's top points, which the target stands below
            y = minimum(y, maximum(top, (float64_t)(target.y - margin) - cover));
            y = maximum(y, (float64_t)(target.y + target.height + margin - viewport.y));
            return {maximum(x, 0.0), maximum(y, top)};
        }

        static void _reveal(_code_frame_t *frame, const rectangle_t &target, vector2_t viewport, float32_t margin)
        {
            if (!(viewport.x > 0.0f) || !(viewport.y > 0.0f))
            {
                return; // never laid out: there is no window to reveal into
            }
            _code_set_scroll(frame, _revealed_offset(frame, target, viewport, margin));
        }

        // **A match find walked to is never left under its widget**: where the selected match's row, as the reveal
        // left the view, meets the widget's rectangle - as last solved, in the view's own points - the view is scrolled
        // so the row stands just below it: into the room above line 1 where the match is near the top.
        static rectangle_t _code_offset_place(_code_frame_t *frame, uint32_t offset); // below, with the range reveal
        static void _code_find_reveal_clear(_code_frame_t *frame)
        {
            const _code_find_widget_state_t &widget = frame->state->find_walk->widget;
            if (!frame->find_reveal || !frame->view->find.open || !widget.widget_id)
            {
                return;
            }
            element_result_t box = element_result(frame->builder, widget.widget_id);
            element_result_t view = element_result(frame->builder, frame->id);
            if (!box.present || !view.present || !(box.scale > 0.0f) || !(view.scale > 0.0f))
            {
                return; // not solved yet: the frame it opens in has no rectangle to keep clear of
            }
            float32_t left = box.rectangle.x / box.scale - view.rectangle.x / view.scale;
            float32_t right = left + box.rectangle.width / box.scale;
            float32_t top = box.rectangle.y / box.scale - view.rectangle.y / view.scale;
            float32_t bottom = top + box.rectangle.height / box.scale;
            float32_t cover = _code_pinned_cover(*frame, view.rectangle.height / view.scale); // the widget stands over a pinned band: the row clears the lower of the two
            pyco::text::caret_t caret = pyco::text::editor_caret(frame->document->editor, frame->view->carets, 0);
            rectangle_t head = _caret_rectangle(frame);
            rectangle_t start = _code_offset_place(frame, minimum(caret.anchor, caret.head));
            float32_t low = start.y == head.y ? minimum(start.x, head.x) : frame->text_left; // a match is on one row; one wrapped across two is kept clear from the row's start
            float32_t high = maximum(start.x, head.x) + head.width;
            scroll_offset_t at = _code_scroll(frame);
            float32_t row_top = (float32_t)((float64_t)head.y - at.y);
            bool across = high - (float32_t)at.x > left && low - (float32_t)at.x < right;
            if (!across || row_top >= bottom || row_top + head.height <= top)
            {
                return;
            }
            _code_set_scroll(frame, {at.x, maximum((float64_t)head.y - (float64_t)maximum(bottom, cover), -(float64_t)_code_find_room(*frame))});
        }

        // The caret back into view, in the frame it moved in - and only then: the wheel and the
        // thumb are the person's, and a view that scrolled itself back every frame could not be
        // read past its caret.
        static void _reveal_caret(_code_frame_t *frame, vector2_t viewport)
        {
            rectangle_t caret = _caret_rectangle(frame);
            if (!(viewport.x > 0.0f) || !(viewport.y > 0.0f))
            {
                return;
            }
            if (frame->center_caret)
            {
                // A jump lands in the middle. Scrolling it *just* into view is right for a caret
                // that walked there and wrong for one that arrived: a definition on the last row
                // says nothing about what surrounds it.
                scroll_offset_t at = _code_scroll(frame);
                float64_t cover = (float64_t)_code_pinned_cover(*frame, viewport.y); // the middle of what a pinned band leaves
                float64_t middle = (float64_t)caret.y - cover - ((float64_t)viewport.y - cover - (float64_t)caret.height) * 0.5;
                _code_set_scroll(frame, {at.x, maximum(middle, 0.0)});
                return;
            }
            _reveal(frame, caret, viewport, frame->pointer_caret ? 0.0f : CODE_REVEAL_ROWS * frame->row_points);
            _code_find_reveal_clear(frame);
        }

        // An offset's place in the content, as `code_offset_rectangle` gives it and the reveal needs
        // it - except that an offset a fold hides is placed at the start of the line the fold's
        // head is: the line drawn last before it, which the map finds in one lookup, a hidden line
        // having no rows of its own.
        static rectangle_t _code_offset_place(_code_frame_t *frame, uint32_t offset)
        {
            const pyco::text::editor_t &editor = frame->document->editor;
            uint32_t line = minimum(pyco::text::buffer_line_of(editor.buffer, offset), frame->line_count ? frame->line_count - 1 : 0);
            if (!_line_map_rows(frame->state->map, line))
            {
                uint32_t within = 0;
                uint32_t head_row = _line_map_row_of(frame->state->map, line);
                line = _line_map_line_at(frame->state->map, head_row ? head_row - 1 : 0, &within);
                offset = pyco::text::buffer_line_offset(editor.buffer, line);
            }
            _code_row_t row = _code_view_row(*frame, line, _code_view_row_at(*frame, line, offset));
            _code_preedit_t preedit = _preedit_on_row(editor, frame->view->carets, row);
            uint32_t drawn = _code_to_drawn(preedit, offset - row.begin);
            const pyco::text::paragraph_t *paragraph = _code_row_paragraph(frame, row);
            uint32_t within = _code_visual_before(*frame, line, row.row) + (paragraph ? pyco::text::line_of(*paragraph, drawn) : 0);
            return _code_place(frame->text_left, frame->row_points, frame->scale, _code_text_row(*frame, line), paragraph, drawn, within);
        }

        float32_t _code_text_right(const _code_frame_t &frame, float32_t viewport_width)
        {
            return viewport_width - frame.scrollbar_points - frame.minimap_reserved;
        }

        // **Others' names**: a tag each, at its primary caret's top right, declared
        // after the rows and the sections and before the gutter, so nothing the view declares later
        // paints over one - a tag over a section's pane is the caret it names, which is in the text the
        // pane hangs beside. **A tag never covers its own caret's row**, which is the text being edited:
        // it stands on the row's top edge, half a label above it; on the first visible row, where that
        // half would be cut by the view's edge, it mirrors to the row's bottom edge, half a label below;
        // and where neither fits - a view one row tall - it takes the side with more room in the view.
        // Slid left to end where the text area ends - less the scrollbar's track and the minimap the
        // text gives way to - and never past the gutter. A caret a fold hides is named on the fold's
        // head row. The later declared over the earlier.
        static void _code_remote_tags(_code_frame_t *frame, builder_t builder, const viewport_t &viewport)
        {
            const theme_t &tokens = *frame->tokens;
            const pyco::text::editor_t &editor = frame->document->editor;
            pyco::text::text_style_t style = frame->style;
            style.pixel_size *= CODE_REMOTE_TAG_TEXT;
            pyco::text::face_metrics_t metrics = pyco::text::metrics(frame->text, style.face, style.pixel_size);
            float32_t text_height = (metrics.ascent + metrics.descent) / frame->scale;
            float32_t height = text_height + 2.0f; // a point above and below the text
            float32_t right = _code_text_right(*frame, (float32_t)viewport.size.x);
            for (uint32_t index = 0; index < frame->options.remote_caret_count; index++)
            {
                const code_remote_caret_t &other = frame->options.remote_carets[index];
                if (!other.show || !other.name || !other.name[0] || !_code_remote_drawn(*frame, other))
                {
                    continue;
                }
                uint32_t head = pyco::text::editor_caret(editor, other.set, 0).head;
                uint32_t line = pyco::text::buffer_line_of(editor.buffer, head);
                if (line >= frame->line_count)
                {
                    continue;
                }
                // A tag says where the person is, at the nearest place on screen: past the right edge,
                // slid in; inside a fold, on the fold's head row - where `_code_offset_place` puts an
                // offset a fold hides, the start of the head line. No caret bar is drawn there: the row
                // of the caret itself is hidden, and only the tag stands for it.
                rectangle_t caret = _code_offset_place(frame, head);
                float32_t row_top = (float32_t)((float64_t)caret.y - viewport.offset_y);
                if (row_top + caret.height <= 0.0f || row_top >= (float32_t)viewport.size.y)
                {
                    continue; // its row is not on screen
                }
                pyco::text::layout_options_t layout = {};
                pyco::text::paragraph_t name = pyco::text::layout(frame->text, style, string(other.name), layout, _code_scratch());
                if (!name.lines)
                {
                    continue; // not laid out, and said: no tag this frame
                }
                float32_t width = name.size.x / frame->scale + 2.0f * CODE_REMOTE_TAG_PADDING;
                float32_t row_bottom = row_top + caret.height;
                float32_t above = row_top - height * 0.5f;
                float32_t below = row_bottom - height * 0.5f;
                float32_t y = above;
                if (above < 0.0f)
                {
                    // Cut by the view's top edge: the mirror below the row - or, where that is cut by
                    // the bottom edge as well, whichever side has more of the view to stand in.
                    bool fits_below = below + height <= (float32_t)viewport.size.y;
                    y = fits_below || (float32_t)viewport.size.y - row_bottom >= row_top ? below : above;
                }
                float32_t x = minimum((float32_t)((float64_t)caret.x - viewport.offset_x), right - width);
                x = maximum(x, frame->text_left); // a tag wider than the text area starts at its left and runs on past the right, cut by the view's own edge - never over the gutter
                box_t tag = {};
                tag.id = "remote";
                tag.key = (uint64_t)index + 1;
                tag.position = position_t::absolute;
                tag.offset = {x, y};
                tag.width = fixed(width);
                tag.height = fixed(height);
                tag.style.fill = other.paint;
                tag.style.corner_radius = corners(2.0f);
                element_t element = ui::box(builder, tag);
                add_text(element_render(builder, element), name, {CODE_REMOTE_TAG_PADDING, 1.0f}, solid(tokens.background));
            }
        }

        // What `reveal_code_range` asked for, brought into view once, by its mode, and the mark let
        // go. Its first byte and its last are placed as a caret at them would be, so a range inside
        // a long wrapped line is the rows it is on. Kept for the next frame while the view has no
        // viewport yet - its first frame in a window - since a request is not answered by a view
        // that cannot show anything.
        static void _code_reveal_range(_code_frame_t *frame, vector2_t viewport)
        {
            code_view_t *view = frame->view;
            if (!view->_reveal_range.generation || !(viewport.x > 0.0f) || !(viewport.y > 0.0f))
            {
                return;
            }
            pyco::text::editor_t *editor = &frame->document->editor;
            uint32_t begin = 0;
            uint32_t end = 0;
            bool live = pyco::text::mark_where(*editor, view->_reveal_range, nullptr, &begin, &end);
            pyco::text::remove_mark(editor, view->_reveal_range);
            view->_reveal_range = {};
            if (!live)
            {
                return; // every byte it named was deleted: there is nothing to show
            }
            rectangle_t first = _code_offset_place(frame, begin);
            rectangle_t last = _code_offset_place(frame, end > begin ? end - 1 : end);
            float32_t left = minimum(first.x, last.x);
            float32_t top = minimum(first.y, last.y);
            rectangle_t target = {left, top, maximum(first.x + first.width, last.x + last.width) - left, maximum(first.y + first.height, last.y + last.height) - top};
            scroll_offset_t at = _code_scroll(frame);
            scroll_offset_t nearest = _revealed_offset(frame, target, viewport, 0.0f);
            bool inside = nearest.x == at.x && nearest.y == at.y;
            if (view->_reveal_mode == code_reveal_t::nearest || (view->_reveal_mode == code_reveal_t::centre_if_outside && inside))
            {
                _code_set_scroll(frame, nearest);
                return;
            }
            // Centred down the view, and across it by the least scroll: a range taller than the view
            // shows its top.
            float64_t cover = (float64_t)_code_pinned_cover(*frame, viewport.y); // down what a pinned band leaves
            float64_t room = (float64_t)viewport.y - cover;
            float64_t middle = (float64_t)target.height < room ? (float64_t)target.y + (float64_t)target.height * 0.5 - cover - room * 0.5 : (float64_t)target.y - cover;
            _code_set_scroll(frame, {nearest.x, maximum(middle, 0.0)});
        }

        // The first visible line after a hidden one, through the map rather than line by line: a
        // hidden line adds no row, so the line the current row is on is the one after the whole
        // run - and a fold hiding half a file costs one lookup per frame, not half a file. Past
        // the last visible line the map answers with a line at or before this one, which is the
        // end.
        static uint32_t _next_visible(const _line_map_t &map, uint32_t hidden, uint32_t line_count)
        {
            uint32_t row = _line_map_row_of(map, hidden);
            uint32_t next = _line_map_line_at(map, row, nullptr);
            return next > hidden ? next : line_count;
        }

        // The id of one line's marker zone: `code_gutter_id`'s answer and the solve's own, in one
        // place, or an app anchoring a popup and the view declaring the item would be naming the
        // same element by two rules that could drift.
        static uint64_t _gutter_line_id(uint64_t view, const char *lane, uint32_t line)
        {
            return child_id(view, lane ? lane : "marker", (uint64_t)line + 1);
        }

        // The app's fold head on `line`, by halving the frame's copy (`fold_heads`, ascending): out of order, the halving
        // still ends on an index in range, and a head it passes over does not show.
        static const code_fold_head_t *_code_fold_head(const _code_frame_t &frame, uint32_t line)
        {
            const code_fold_head_t *heads = frame.options.fold_heads;
            uint32_t low = 0;
            uint32_t high = heads ? frame.options.fold_head_count : 0;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (heads[middle].line < line)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return heads && low < frame.options.fold_head_count && heads[low].line == line ? &heads[low] : nullptr;
        }

        // Whether a lane takes presses at all, which is the app's to say and nothing the view can
        // know: a marker column that is there for a provider's diagnostics is a display, and a
        // hand over it would promise an action nobody wrote.
        static const char *_lane_zone(const _code_frame_t &frame, const _gutter_lane_t &lane, uint32_t line)
        {
            if (lane.kind == _gutter_lane_kind_t::markers)
            {
                return frame.options.marker_column ? "marker" : nullptr;
            }
            if (lane.kind == _gutter_lane_kind_t::change)
            {
                // The change bar's, where the app asked and only on a line a mark is drawn on: a hand over a line
                // with no change would promise an action nobody can take there.
                _code_change_place_t place = {};
                bool changed = frame.options.changes_interactive && _code_change_on(*frame.document, frame.options.change_sources, frame.options.change_source_count, line, &place);
                return changed ? CODE_CHANGES_LANE : nullptr;
            }
            if (lane.kind == _gutter_lane_kind_t::folds)
            {
                // An app's fold head, a zone like a lane's; a document's fold head is the toggle's, declared with the row.
                return _code_fold_head(frame, line) ? CODE_FOLDS_LANE : nullptr;
            }
            if (lane.kind == _gutter_lane_kind_t::numbers)
            {
                // A number an app acts on: its hover, its hand, its right button and its id. Its left press is the view's,
                // which tells a click from a drag that selects lines.
                return frame.options.numbers_interactive ? CODE_NUMBERS_LANE : nullptr;
            }
            if (lane.kind == _gutter_lane_kind_t::app && frame.options.lanes[lane.index].interactive)
            {
                // Its id names the zone - the item's path, what the event reports, what an app
                // anchors a popup to - so a lane without one has no zone rather than one that
                // would answer to the marker column's name.
                const char *name = frame.options.lanes[lane.index].id;
                return name && name[0] ? name : nullptr;
            }
            return nullptr;
        }

        // What the gutter's marker zone did this frame. The items are declared inside the solve -
        // they have to be, since only the solve knows which lines are on screen and where - but
        // their *results* come from the resolve that ran at `begin`, which `interaction` reaches
        // for an id whose element does not exist yet. So the answer is this frame's, not the next
        // one's: a gutter press an app turns into a popup opens it now, and an action mark drawn
        // on the hovered line follows the pointer rather than trailing it. Only the hot item can
        // report anything, so the walk stops at the first that does.
        static void _gutter_report(_code_frame_t *frame, code_editor_event_t *event, float32_t viewport_height)
        {
            _code_view_state_t *state = frame->state;
            state->gutter_hover_lane = 0;
            state->gutter_hover_line = 0;
            uint32_t number_clicked = state->number_clicked; // a number's click, let go in this frame's `_pointer`
            state->number_clicked = 0;
            if (!(frame->row_points > 0.0f) || !frame->gutter_points || !frame->line_count)
            {
                return;
            }
            _gutter_layout_t layout = {};
            _gutter_layout(*frame, frame->options, &layout);
            scroll_offset_t at = _code_scroll(frame);
            uint32_t first_row = (uint32_t)maximum(0.0, floor(at.y / (float64_t)frame->row_points));
            uint32_t shown = (uint32_t)(viewport_height / frame->row_points) + 2;
            uint32_t within = 0;
            uint32_t line = _line_map_line_at(state->map, first_row, &within);
            bool reported = false;
            for (uint32_t rows = 0; line < frame->line_count && rows < shown && !reported; line++)
            {
                uint32_t height = _line_map_rows(state->map, line);
                if (!height)
                {
                    line = _next_visible(state->map, line, frame->line_count) - 1; // hidden by a fold: over the run in one lookup
                    continue;
                }
                rows += height;
                for (uint32_t index = 0; index < layout.count; index++)
                {
                    const char *name = _lane_zone(*frame, layout.lanes[index], line);
                    if (!name)
                    {
                        continue;
                    }
                    item_t zone = interaction(frame->builder, _gutter_line_id(frame->id, name, line));
                    if (!zone.hovered && !zone.clicked && !zone.right_clicked && !zone.pressed)
                    {
                        continue;
                    }
                    if (zone.hovered)
                    {
                        state->gutter_hover_lane = index + 1; // what underlines its words, this frame's solve
                        state->gutter_hover_line = line + 1;
                    }
                    event->gutter_lane = layout.lanes[index].kind == _gutter_lane_kind_t::markers ? nullptr : name;
                    event->gutter_hovered = zone.hovered ? line + 1 : 0;
                    event->gutter_clicked = zone.clicked ? line + 1 : 0;
                    event->gutter_right_clicked = zone.right_clicked ? line + 1 : 0;
                    // **A zone is a part of the view**, `no_blur` so that its press takes the keyboard
                    // from nothing - and so it hands it to the view at the end of its gesture, as a
                    // row hands it to its tree: a click on the gutter of a view that does not hold
                    // the keyboard gives the view the keyboard. A menu the app opens
                    // on the right click lands after this request and gives the keyboard back to the
                    // view when it closes.
                    if ((zone.clicked || zone.right_clicked) && !frame->focused)
                    {
                        focus(frame->builder, frame->id, focus_reason_t::pointer);
                    }
                    if (zone.pressed)
                    {
                        _code_completion_close(state); // a press anywhere in the view is a press away from the word the list was about
                    }
                    reported = true;
                    break;
                }
            }
            if (number_clicked)
            {
                // A number's click is the view's own press, let go: the pressed line's, whatever zone the pointer is over
                // now - which is the one item that could be reporting, so the fields are the number's.
                bool on_number = event->gutter_lane && strcmp(event->gutter_lane, CODE_NUMBERS_LANE) == 0;
                event->gutter_hovered = on_number ? event->gutter_hovered : 0;
                event->gutter_right_clicked = 0;
                event->gutter_clicked = number_clicked;
                event->gutter_lane = CODE_NUMBERS_LANE;
            }
        }

        // A head line's own text row's top, the text's points, in this solve's map: a line past the end is the last line,
        // and the rows an app hangs above it are above its text.
        static float64_t _code_head_top(const _code_frame_t &frame, uint32_t line)
        {
            line = minimum(line, frame.line_count - 1);
            uint32_t above = 0;
            _code_section_rows(frame, line, &above);
            return ((float64_t)_line_map_row_of(frame.state->map, line) + (float64_t)above) * (float64_t)frame.row_points;
        }

        // **The pinned band** (`code_pinned_t`), declared after the rows, the sections and the gutter and before the strip,
        // so it stands over the text and the gutter and the strip stays clear of it. Its head is the last whose own row's
        // top is above the view's top - found by halving over this solve's map, so it is this frame's scroll the band
        // names - and the next head's row nearer the top than the band is tall pushes the content up. **The band ends at
        // that row**, its ground and its clip with it, as a list's sticky header is pushed by the next: the next head line
        // shows below the pushed content, never under a band's bare ground.
        static void _code_pinned_declare(_code_frame_t *frame, builder_t builder, const viewport_t &viewport)
        {
            _code_view_state_t *state = frame->state;
            state->pinned_drawn = {};
            const code_pinned_t &pinned = frame->options.pinned;
            float32_t height = _code_pinned_cover(*frame, (float32_t)viewport.size.y);
            if (!(height > 0.0f) || !pinned.heads || !pinned.head_count || !pinned.declare || !frame->line_count)
            {
                return;
            }
            float64_t top = viewport.offset_y; // the text's points: find's room is out of it already
            // The first head whose row is not above the top - within CODE_SCROLL_SAME a head standing exactly at the top
            // shows itself, and needs no band. Out of order, the halving still ends on an index in range.
            uint32_t low = 0;
            uint32_t high = pinned.head_count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (_code_head_top(*frame, pinned.heads[middle]) < top - CODE_SCROLL_SAME)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            if (low == 0)
            {
                return; // no head has begun to leave the top: the text shows to the top
            }
            uint32_t head = low - 1;
            if (pinned.quiet && pinned.quiet[head])
            {
                return; // a head that pins nothing: no band while it is above the top, and nothing asked of the app
            }
            float32_t push = 0.0f;
            if (low < pinned.head_count)
            {
                float64_t next = _code_head_top(*frame, pinned.heads[low]) - top;
                if (next < (float64_t)height)
                {
                    push = (float32_t)maximum(next - (float64_t)height, -(float64_t)height); // the next head's row pushing the band's content up
                }
            }
            float32_t shown = height + push; // the band down to the next head's row
            if (!((float64_t)shown > CODE_SCROLL_SAME))
            {
                return; // the next head is at the top: it shows itself
            }
            float32_t width = maximum(_code_text_right(*frame, (float32_t)viewport.size.x), 1.0f);
            const theme_t &tokens = *frame->tokens;
            box_t band = {};
            band.id = "pinned";
            band.width = fixed(width);
            band.height = fixed(shown);
            band.position = position_t::absolute;
            band.offset = {0.0f, 0.0f};
            band.overflow = overflow_t::clip; // the pushed content is cut at the band's foot, never drawn over the text below it
            band.style.fill = solid(tokens.editor.background.a > 0.0f ? tokens.editor.background : tokens.background);
            begin_box(builder, band);
            box_t content = {};
            content.id = "pinned content";
            content.width = fixed(width);
            content.height = fixed(height);
            content.position = position_t::absolute;
            content.offset = {0.0f, push};
            begin_box(builder, content);
            // Where the folds column stands, for a chevron in the band where the lines' own stand: the gutter's
            // arithmetic, in the band's points - both begin at the view's left edge.
            _gutter_layout_t columns = {};
            _gutter_layout(*frame, frame->options, &columns);
            const _gutter_lane_t *folds = frame->gutter_points > 0.0f ? _gutter_lane_of(columns, _gutter_lane_kind_t::folds) : nullptr;
            frame->options.pinned._fold_x = folds ? folds->x : 0.0f;
            frame->options.pinned._fold_width = folds ? folds->width : 0.0f;
            pinned.declare(pinned.user_data, builder, pinned, head, {0.0f, 0.0f, width, height});
            end_box(builder);
            end_box(builder);
            state->pinned_drawn = {width, shown};
        }

        // **A lane's words standing over their run** (`code_gutter_lane_t::run`): the line `run` answered for the top line -
        // an earlier line of its run, or itself where the run begins - whose words stand, and how far the next run pushes
        // them up, or `first` UINT32_MAX for none. Only "answers itself" and the answered line's words are read, so an app
        // answering the line above is as good as one answering the run's true first. `top` is the text's points where the lanes' view begins - the
        // scroll, past the pinned band's cover. The line there is the top line; its run stands when it began above it, or
        // when it is the run's first and its own row has begun to leave the top (a wrapped line's rest in view). The push
        // is from the lines whose row begins less than a row below the top, so `run` is asked a few times here and never
        // along a run: past one row the scan stops, and a fold is passed in one lookup.
        struct _lane_sticky_t
        {
            uint32_t first;
            float32_t push; // 0, or the overlap the next run's row makes, down to -row
        };
        static _lane_sticky_t _code_lane_sticky(const _code_frame_t &frame, const code_gutter_lane_t &lane, float64_t top)
        {
            _lane_sticky_t none = {UINT32_MAX, 0.0f};
            if (!lane.run || !lane.text || !frame.line_count)
            {
                return none;
            }
            const _line_map_t &map = frame.state->map;
            float64_t row = (float64_t)frame.row_points;
            uint32_t line = _line_map_line_at(map, (uint32_t)maximum(0.0, floor((top + CODE_SCROLL_SAME) / row)), nullptr);
            if (line >= frame.line_count)
            {
                return none;
            }
            uint32_t first = _code_lane_run(lane, line);
            if (first == line && _code_head_top(frame, line) >= top - CODE_SCROLL_SAME)
            {
                return none; // the run begins in view: its first line's row shows its words
            }
            float32_t push = 0.0f;
            for (uint32_t next = line + 1; next < frame.line_count; next++)
            {
                if (!_line_map_rows(map, next))
                {
                    next = _next_visible(map, next, frame.line_count) - 1; // hidden by a fold: over it in one lookup
                    continue;
                }
                float64_t below = _code_head_top(frame, next) - top;
                if (below >= row)
                {
                    break; // a row or more below the top: it pushes nothing, and nothing past it can
                }
                if (_code_lane_run(lane, next) == next)
                {
                    push = (float32_t)maximum(below - row, -row);
                    break;
                }
            }
            if (!((float64_t)frame.row_points + (float64_t)push > CODE_SCROLL_SAME))
            {
                return none; // pushed out whole: the next run's row is at the top
            }
            return {first, push};
        }

        // The standing words of each lane that has them, over the gutter's cells and under the pinned band: a clip one row
        // tall at the top, less the push, so pushed words are cut where the next run's row begins and never drawn over it.
        static void _code_lanes_sticky_declare(_code_frame_t *frame, builder_t builder, const _gutter_layout_t &columns, const _lane_sticky_t *sticky, float32_t cover)
        {
            float32_t row = frame->row_points;
            for (uint32_t index = 0; index < columns.count; index++)
            {
                if (sticky[index].first == UINT32_MAX)
                {
                    continue;
                }
                const _gutter_lane_t &column = columns.lanes[index];
                const code_gutter_lane_t &lane = frame->options.lanes[column.index];
                const char *words = lane.text(lane.user_data, sticky[index].first);
                if (!words || !words[0])
                {
                    continue; // a run with no words stands nothing
                }
                box_t band = {};
                band.id = "sticky";
                band.key = (uint64_t)index + 1;
                band.width = fixed(column.width);
                band.height = fixed(row + sticky[index].push);
                band.position = position_t::absolute;
                band.offset = {column.x, cover};
                band.overflow = overflow_t::clip;
                begin_box(builder, band);
                box_t content = {};
                content.id = "words";
                content.width = fixed(column.width);
                content.height = fixed(row);
                content.position = position_t::absolute;
                content.offset = {0.0f, sticky[index].push};
                element_t element = ui::box(builder, content);
                // Underlined where the pointer is over the standing words themselves: the zone under them is the top
                // line's, so the lane's hover says which lane, and the band's rectangle says these words.
                vector2_t pointer = frame->state->pointer_points;
                bool hovered = lane.interactive && frame->state->gutter_hover_lane == index + 1 && pointer.y >= cover && pointer.y < cover + row + sticky[index].push;
                _code_draw_lane_text(frame, element_render(builder, element), lane, words, {0.0f, 0.0f, column.width, row}, hovered);
                end_box(builder);
            }
        }

        // **A line's washes across its gutter cell** (`code_line_wash_t::gutter`), on the gutter's own element: over its
        // ground and each lane's fill, drawn before the line's cell - every lane's `draw`, the number, the chevron, the marks -
        // which is declared after it. From the view's left edge to `right`: through the room between the gutter and the first
        // glyph while the row has not scrolled into it, and never over a row - so no glyph is tinted and nothing is washed
        // twice. In declaration order, as the text's washes compose. `height` the line's text rows.
        static void _code_gutter_washes(_code_frame_t *frame, render_buffer_t buffer, uint32_t line, float32_t y, float32_t height, float32_t right)
        {
            if (!(height > 0.0f) || !(right > 0.0f))
            {
                return;
            }
            for (uint32_t index = 0; index < frame->options.wash_count; index++)
            {
                const code_line_wash_t &wash = frame->options.washes[index];
                uint32_t first = 0;
                if (!wash.gutter || wash.paint.kind == paint_kind_t::unset || !_code_placed_line(*frame->document, wash.line, wash.anchor, &first) || line < first ||
                    line >= first + maximum(wash.lines, 1u))
                {
                    continue;
                }
                add_rect(buffer, {0.0f, y, right, height}, {.fill = wash.paint});
            }
        }

        // The rows of the viewport, declared inside the solve. Everything is placed from the line
        // map, so a viewport a million rows down costs the same as the first: one lookup for the
        // line the first row is on, then a walk of what is visible.
        static void _declare_rows(void *user_data, builder_t builder, const viewport_t &solved)
        {
            _code_frame_t *frame = (_code_frame_t *)user_data;
            // The container's viewport in the text's points: less find's room above line 1, so every row, the
            // gutter, the sections, the tags and the minimap place from line 1's top as they always did.
            viewport_t viewport = solved;
            viewport.offset_y -= (float64_t)_code_find_room(*frame);
            _code_view_state_t *state = frame->state;
            code_document_t *document = frame->document;
            float32_t row = frame->row_points;
            if (!(row > 0.0f) || !frame->line_count)
            {
                return;
            }
            // A top within CODE_SCROLL_SAME of a row's top is that row's top, as the scroll reads it back:
            // a revealed line's place came back as 99.999997 rows, and the line above it was the
            // first drawn - a sliver of a ten-thousandth of a point - and the first visible.
            uint32_t first_row = (uint32_t)maximum(0.0, floor((viewport.offset_y + CODE_SCROLL_SAME) / (float64_t)row));
            uint32_t within = 0;
            uint32_t line = _line_map_line_at(state->map, first_row, &within);
            float64_t bottom = viewport.offset_y + (float64_t)viewport.size.y;
            float64_t y = (float64_t)_line_map_row_of(state->map, line) * (float64_t)row;

            // What the questions answer from until the next solve: this solve's
            // geometry, and the lines at its top and bottom rows - the map's, so a fold's hidden
            // lines are never either.
            _code_geometry_t *geometry = &state->geometry;
            geometry->solved = true;
            geometry->version = document->editor.buffer.version;
            geometry->scale = frame->scale;
            geometry->row_points = row;
            geometry->text_left = frame->text_left;
            geometry->wraps = frame->wraps;
            geometry->wrap_columns = _code_wrap_columns(*frame);
            geometry->wrap_pixels = frame->wrap_pixels;
            geometry->style = frame->style;
            geometry->text = frame->text;
            geometry->offset = {viewport.offset_x, viewport.offset_y};
            geometry->viewport_height = viewport.size.y;
            geometry->first_line = line;
            uint32_t bottom_row = (uint32_t)maximum(0.0, ceil((bottom - CODE_SCROLL_SAME) / (float64_t)row) - 1.0); // a bottom within CODE_SCROLL_SAME of a row's top ends the row above it
            uint32_t bottom_within = 0;
            geometry->last_line = state->map.total_rows ? _line_map_line_at(state->map, minimum(bottom_row, state->map.total_rows - 1), &bottom_within) : line;

            // The frontier towards the last line this viewport shows, budgeted: what is beyond it
            // is drawn plain and asked for again next frame, so a jump to the end of a million
            // lines costs a bounded amount per frame rather than a stall.
            uint32_t rows_shown = (uint32_t)(viewport.size.y / row) + 2;
            uint32_t last_line = minimum(line + rows_shown, frame->line_count - 1);
            // The minimap's window, and with it the line the chain is asked to reach. **One**
            // ensure, not two: the window contains the viewport by construction - it starts at or
            // above the view's first row and ends at or below its last - so asking for the
            // window's last line asks for the view's on the way, and the frontier advancing from
            // the top means the code is always colored before the strip is.
            _minimap_place_t minimap = _minimap_place(*frame, viewport);
            last_line = minimum(maximum(last_line, minimap.present ? minimap.last : 0u), frame->line_count - 1);
            // **And towards the folds a restore holds for it**: a fold read with the
            // view whose lines the frontier had not reached is made once they are, and a view
            // restored at the top would otherwise show it open until the person scrolled past its
            // block's end. So the frontier is driven to the farthest line their walks need, on the
            // same budget - its own target, since `last_line` is also what find and the provider's
            // tokens read for the viewport. A hidden view drives nothing, and its folds are judged
            // when it is drawn.
            uint32_t held = 0;
            bool holding = _code_view_folds_reach(document, frame->view, &held);
            uint32_t frontier_target = holding ? minimum(maximum(last_line, held), frame->line_count - 1) : last_line;
            // **Short of it, the next frame is asked for**: the frontier is the
            // caller's document's and no compared byte of the view's, so nothing else brings the
            // lines drawn plain their color. Asked only for the lines this view and its strip
            // draw, and the lines its held folds need: a frontier short of the end of the file,
            // past them, asks nothing. A fold still held asks one more, in which it is judged -
            // and once none is held the requests stop.
            if (!pyco::text::highlighter_ensure(&document->highlighter, document->editor.buffer, frontier_target, frame->options.highlight_budget) || holding)
            {
                request_frame(builder, 0.0f, frame->options.source);
            }
            _code_find_ask(frame, builder, last_line);
            _code_tokens_read(frame); // once a frame: each row places the spans that reach it

            float32_t content_width = maximum(state->widest + frame->text_left, (float32_t)viewport.size.x);
            _gutter_layout_t columns = {};
            _gutter_layout(*frame, frame->options, &columns);
            uint32_t first_visible = line;
            for (; line < frame->line_count && y < bottom; line++)
            {
                if (!_line_map_rows(state->map, line))
                {
                    line = _next_visible(state->map, line, frame->line_count) - 1; // hidden by a fold: over the run in one lookup, never a line at a time
                    continue;
                }
                // A line longer than CODE_ROW_BYTES is its byte-rows, and only the
                // ones the viewport reaches are laid out and declared - an element each, wrapped on
                // its own where the view wraps - so a line of any length costs what is seen
                // of it. A line no longer is one, the whole line, as it always was.
                uint32_t cut_rows = _code_line_rows(*frame, line);
                const pyco::text::paragraph_t *whole = cut_rows == 1 ? _code_line(frame, line) : nullptr;
                if (cut_rows == 1 && !whole)
                {
                    continue;
                }
                // The line's own rows, and the rows its sections take: the map's total is the
                // two together, so what is written back here is the text's plus the sections'.
                uint32_t above = 0;
                uint32_t sections = _code_section_rows(*frame, line, &above);
                if (frame->wraps && whole)
                {
                    // The map keeps 1 for a line nothing has laid out; the paragraph is what says
                    // otherwise, and correcting it here moves the rows below it in this same solve.
                    _line_map_set_rows(&state->map, line, maximum(whole->line_count, 1u) + sections);
                }
                else if (frame->wraps)
                {
                    // A long wrapped line: its tree's sum, which each byte-row laid out below corrects,
                    // and the map with it (`_code_row_paragraph`) - the rows before the first one the
                    // viewport reaches never touched, so what is at the top stays.
                    _line_map_set_rows(&state->map, line, _code_visual_total(*frame, line) + sections);
                }
                else
                {
                    // Its byte-rows - one for any line no longer than a row - said every time: a
                    // line this map last saw wrapped keeps its rows until something says otherwise,
                    // and wrapping switched off is that something.
                    _line_map_set_rows(&state->map, line, cut_rows + sections);
                }
                float64_t text_y = y + (float64_t)above * (float64_t)row; // the text sits under whatever the app hung over it
                // Without wrapping a long line scrolls sideways under whatever covers the far
                // edge - a thumb's twelve points, which the library has always let it, and now a
                // strip's hundred, which it must not. A row clips **its own** render buffer to the
                // room it may paint in, which is the only exact clip available where the drawing is
                // recorded, and only while there is a strip to clip against: a view without one
                // records no clip at all and is what it was.
                float32_t row_width = maximum(content_width - frame->text_left, 1.0f);
                overflow_t overflow = overflow_t::visible;
                if (frame->minimap_reserved > 0.0f)
                {
                    float32_t edge = _code_text_right(*frame, (float32_t)viewport.size.x);
                    row_width = minimum(row_width, maximum(1.0f, edge - frame->text_left + (float32_t)viewport.offset_x));
                    overflow = overflow_t::clip;
                }
                // The first of a cut line's byte-rows the viewport reaches, read off the scroll as the
                // first line is - through its tree where it wraps: the rows above it are never touched.
                uint32_t first_cut = 0;
                if (cut_rows > 1 && viewport.offset_y + CODE_SCROLL_SAME > text_y)
                {
                    uint32_t sub = 0;
                    first_cut = _code_visual_find(*frame, line, (uint32_t)floor((viewport.offset_y + CODE_SCROLL_SAME - text_y) / (float64_t)row), &sub);
                }
                float64_t row_y = text_y + (float64_t)_code_visual_before(*frame, line, first_cut) * (float64_t)row;
                for (uint32_t cut = first_cut; cut < cut_rows; cut++)
                {
                    if (cut > first_cut && row_y >= bottom)
                    {
                        break;
                    }
                    _code_row_t piece = _code_view_row(*frame, line, cut);
                    const pyco::text::paragraph_t *paragraph = whole ? whole : _code_row_paragraph(frame, piece); // sets the tree's count for it, where it wraps
                    if (!paragraph)
                    {
                        continue;
                    }
                    float32_t piece_rows = whole ? (float32_t)_code_text_rows(*frame, line) : (frame->wraps ? (float32_t)maximum(paragraph->line_count, 1u) : 1.0f);
                    if (!frame->wrap)
                    {
                        state->widest = maximum(state->widest, paragraph->size.x / frame->scale); // a cut line's widest is its widest row's
                    }
                    box_t box = {};
                    box.id = "row";                                       // named like the gutter's cell beside it: a row has to be findable by the line it draws, for a test and for the inspector
                    box.key = (uint64_t)line + 1 + ((uint64_t)cut << 32); // a cut line's later rows above the line's key: each its own element
                    box.overflow = overflow;
                    box.width = fixed(row_width);
                    box.height = fixed(piece_rows * row);
                    box.position = position_t::absolute;
                    box.offset = {frame->text_left - (float32_t)viewport.offset_x, (float32_t)(row_y - viewport.offset_y)};
                    element_t element = ui::box(builder, box);
                    _code_draw_row(frame, builder, element_render(builder, element), piece, *paragraph, content_width - frame->text_left);
                    row_y += (float64_t)piece_rows * (float64_t)row;
                }
                y += (float64_t)(_line_map_rows(state->map, line)) * (float64_t)row; // its rows as they are now: what this solve corrected included
            }
            // The app's own rows, over the lines that were just placed: declared after them so a
            // pane draws over the text it hangs beside, and before the gutter, which draws over
            // everything and which a section never reaches into.
            _code_sections_declare(frame, builder, viewport, first_visible, line ? line - 1 : 0);
            _code_remote_tags(frame, builder, viewport);
            if (frame->gutter_points <= 0.0f)
            {
                _code_pinned_declare(frame, builder, viewport);           // over the rows: there is no gutter to be over
                _code_scrollbar_ground_declare(frame, builder, viewport); // over everything the view drew, under the thumb
                return;
            }

            // The gutter last, so it draws over the rows it holds still in front of: its cells are
            // absolute at the viewport's own left edge, which is what makes a horizontal scroll
            // move the text under them and never them.
            box_t back = {};
            back.id = "gutter";
            back.width = fixed(frame->gutter_points);
            float32_t gutter_height = maximum(viewport.size.y, row);
            back.height = fixed(gutter_height);
            back.position = position_t::absolute;
            back.offset = {0.0f, 0.0f};
            back.style.fill = solid(frame->tokens->editor.gutter.a > 0.0f ? frame->tokens->editor.gutter : frame->tokens->background_recessed);
            element_t gutter = ui::box(builder, back);

            // A lane's ground is the **column's** and not the rows', so it is painted here, on the
            // gutter's own element, and runs its whole height: a ground drawn per line stops at the
            // last one, and an annotation column that ends halfway down an empty view is a band
            // rather than a column. What is drawn *in* a lane is still per line, since that is what
            // a line has to say for itself.
            for (uint32_t index = 0; index < columns.count; index++)
            {
                const _gutter_lane_t &column = columns.lanes[index];
                if (column.kind != _gutter_lane_kind_t::app || column.width <= 0.0f)
                {
                    continue;
                }
                const code_gutter_lane_t &lane = frame->options.lanes[column.index];
                if (lane.fill.kind == paint_kind_t::unset)
                {
                    continue;
                }
                add_rect(element_render(builder, gutter), {column.x, 0.0f, column.width, gutter_height}, {.fill = lane.fill});
            }

            // The lanes' standing words, decided before the cells: a run's first line whose words stand at the top draws
            // none in its own row.
            float32_t cover = _code_pinned_cover(*frame, (float32_t)viewport.size.y);
            _lane_sticky_t sticky[MAXIMUM_GUTTER_LANES];
            uint32_t sticky_first[MAXIMUM_GUTTER_LANES];
            for (uint32_t index = 0; index < columns.count; index++)
            {
                const _gutter_lane_t &column = columns.lanes[index];
                sticky[index] = column.kind == _gutter_lane_kind_t::app ? _code_lane_sticky(*frame, frame->options.lanes[column.index], viewport.offset_y + (float64_t)cover)
                                                                        : _lane_sticky_t{UINT32_MAX, 0.0f};
                sticky_first[index] = sticky[index].first;
            }

            line = _line_map_line_at(state->map, first_row, &within);
            y = (float64_t)_line_map_row_of(state->map, line) * (float64_t)row;
            for (; line < frame->line_count && y < bottom; line++)
            {
                uint32_t rows = _line_map_rows(state->map, line);
                if (!rows)
                {
                    line = _next_visible(state->map, line, frame->line_count) - 1;
                    continue;
                }
                float32_t height = (float32_t)rows * row;
                bool folded = frame->folding && code_folded(document, frame->view, line);
                bool marker = frame->folding && (folded || code_fold_starts_at(document, line));
                // An app's head on the line wins the column: its chevron and its state, and its press is its zone's below,
                // so the document's toggle is not declared here.
                const code_fold_head_t *app_head = _code_fold_head(*frame, line);
                if (app_head)
                {
                    folded = app_head->folded;
                    marker = true;
                }
                uint32_t gutter_above = 0;
                _code_section_rows(*frame, line, &gutter_above);
                _code_gutter_washes(frame, element_render(builder, gutter), line, (float32_t)(y + (float64_t)gutter_above * (float64_t)row - viewport.offset_y),
                                    (float32_t)_code_text_rows(*frame, line) * row, maximum(frame->gutter_points, frame->text_left - (float32_t)viewport.offset_x));
                box_t cell = {};
                cell.id = "line";
                cell.key = (uint64_t)line + 1;
                cell.width = fixed(frame->gutter_points);
                cell.height = fixed(row);
                cell.position = position_t::absolute;
                // The number belongs beside the line's **text**, not at the top of the block a
                // section made taller - a lane is per line, and it is drawn on the line's first
                // text row exactly as a wrapped line's is.
                cell.offset = {0.0f, (float32_t)(y + (float64_t)gutter_above * (float64_t)row - viewport.offset_y)};
                element_t element = ui::box(builder, cell);
                _code_draw_gutter(frame, element_render(builder, element), line, frame->gutter_points, row, marker, folded, sticky_first);
                // A zone item per interactive lane, which is what gives a mark in the gutter
                // everything a control has: the hover it needs to appear on the line under the
                // pointer, a cursor, the left and right buttons apart, and an **id a popup can
                // be anchored to** (`code_gutter_id`) - none of which anything drawn into a
                // row's own buffer can ever have. Declared before the fold marker, so the
                // chevron still takes its own strip.
                //
                // Declared and not read: what they reported was answered at the top of this
                // frame, from the same resolve, by `_gutter_report` - so a press and a hover
                // reach the app in the frame they happened rather than the one after, which an
                // item declared inside a solve would otherwise cost.
                for (uint32_t index = 0; index < columns.count; index++)
                {
                    const char *name = _lane_zone(*frame, columns.lanes[index], line);
                    if (!name)
                    {
                        continue;
                    }
                    // The gutter's first lane takes the padding left of it as well - the marker
                    // column when there is one, else a leading lane of the app's: its mark sits
                    // at the gutter's leading edge and the target has to start where the gutter
                    // does, not a padding's width inside it.
                    bool leading = index == 0;
                    box_t zone = {};
                    zone.id = name; // _gutter_line_id's path, which code_gutter_id hands to an app
                    zone.key = (uint64_t)line + 1;
                    zone.width = fixed(columns.lanes[index].width + (leading ? columns.lanes[index].x : 0.0f));
                    zone.height = fixed(row);
                    zone.position = position_t::absolute;
                    zone.offset = {leading ? 0.0f : columns.lanes[index].x, (float32_t)(y + (float64_t)gutter_above * (float64_t)row - viewport.offset_y)};
                    item_options_t taking = {};
                    // A number's left press is the view's (`enclosed_buttons`), which tells its click from a drag selecting lines.
                    taking.buttons = columns.lanes[index].kind == _gutter_lane_kind_t::numbers ? POINTER_BUTTON_RIGHT : POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
                    taking.no_blur = true; // it acts on the line beside it: the keyboard stays in the view
                    taking.cursor = application::cursor_t::pointer;
                    taking.role = role_t::button;
                    taking.label = name;
                    item(builder, zone, taking);
                }
                // From the layout, like everything else in the gutter: the chevron drawn at one x
                // and pressed at another is the very bug the single walk exists for. The lane is
                // there whenever folding is on or an app gave fold heads, the only times `marker` can be.
                const _gutter_lane_t *folds = _gutter_lane_of(columns, _gutter_lane_kind_t::folds);
                if (marker && folds && !app_head)
                {
                    // The fold marker is an item so that it takes its own press and shows its own
                    // hover; what it does is recorded and applied at the start of the next frame,
                    // because the tree it would change is the one being solved around it.
                    box_t toggle = {};
                    toggle.id = "fold";
                    toggle.key = (uint64_t)line + 1;
                    toggle.width = fixed(folds->width);
                    toggle.height = fixed(row);
                    toggle.position = position_t::absolute;
                    toggle.offset = {folds->x, (float32_t)(y + (float64_t)gutter_above * (float64_t)row - viewport.offset_y)};
                    item_t pressed = item(builder, toggle, {.cursor = application::cursor_t::pointer, .no_blur = true});
                    if (pressed.clicked)
                    {
                        state->fold_request = line + 1;
                        state->fold_request_folded = !folded;
                        // A part of the view, as the gutter's zones are: its click gives the view the
                        // keyboard. Asked here, inside the solve, because `end` lands requests after it.
                        if (!frame->focused)
                        {
                            focus(builder, frame->id, focus_reason_t::pointer);
                        }
                    }
                }
                // **A cut line's later byte-rows carry the wrap mark** in the cell beside their first
                // visual row - the number is the line's and stands on its first row - for the ones
                // the viewport reaches. An empty row, after a cluster longer than a row, is that mark
                // alone. A row's own soft wraps carry none, as a short line's never have.
                uint32_t byte_rows = _code_line_rows(*frame, line);
                if (byte_rows > 1)
                {
                    float64_t text_y = y + (float64_t)gutter_above * (float64_t)row;
                    uint32_t first_cut = 1;
                    if (viewport.offset_y + CODE_SCROLL_SAME > text_y)
                    {
                        uint32_t sub = 0;
                        first_cut = maximum(first_cut, _code_visual_find(*frame, line, (uint32_t)floor((viewport.offset_y + CODE_SCROLL_SAME - text_y) / (float64_t)row), &sub));
                    }
                    for (uint32_t cut = first_cut; cut < byte_rows; cut++)
                    {
                        float64_t row_y = text_y + (float64_t)_code_visual_before(*frame, line, cut) * (float64_t)row;
                        if (row_y >= bottom)
                        {
                            break;
                        }
                        box_t wrap = {};
                        wrap.id = "wrap";
                        wrap.key = (uint64_t)line + 1 + ((uint64_t)cut << 32);
                        wrap.width = fixed(frame->gutter_points);
                        wrap.height = fixed(row);
                        wrap.position = position_t::absolute;
                        wrap.offset = {0.0f, (float32_t)(row_y - viewport.offset_y)};
                        _code_draw_wrap_mark(frame, element_render(builder, ui::box(builder, wrap)), row);
                    }
                }
                y += (float64_t)height;
            }

            _code_lanes_sticky_declare(frame, builder, columns, sticky, cover);
            _code_pinned_declare(frame, builder, viewport); // over the rows and the gutter, and short of the strip
            // The strip last of all, over the gutter and the rows: like the gutter it is absolute
            // at the viewport's own edge, so a horizontal scroll moves the text under it and never
            // it - and unlike the gutter it is on the far side, inside the room the scrollbar's
            // track was reserved.
            _minimap_declare(frame, builder, minimap);
            _code_scrollbar_ground_declare(frame, builder, viewport); // over everything the view drew, under the marks and the thumb
            _code_track_declare(frame, builder, viewport);            // the strip's marks on the scrollbar's track, strip or no strip
        }

        // ---- the element ----------------------------------------------------------------------

        // How far behind the caret the column's anchor stands: what an edit at the caret - a cluster
        // typed or deleted, a word deleted - has to reach past to make the count start again, and
        // what each frame counts at most besides the distance the caret moved.
        constexpr uint32_t _CODE_COLUMN_ANCHOR_BYTES = 256;

        // The clusters from the line's start to the caret, from the count kept the frame before
        // (`_code_view_state_t::column_*`): moved by the distance the caret went, and carried through
        // the edits since where none touched the line from its start to the anchor, its ends included
        // - an edit at the anchor can change whether it is still a cluster's start. The anchor stands
        // a cluster's start at least _CODE_COLUMN_ANCHOR_BYTES behind the caret, so Backspace and
        // typing never reach it. Counted from the line's start only where the anchor cannot stand:
        // another line, an edit on this one before it, or a journal run out.
        static uint32_t _code_caret_column(const pyco::text::buffer_t &buffer, _code_view_state_t *state, uint32_t line_begin, uint32_t head)
        {
            if (state->column_known && state->column_version != buffer.version)
            {
                const pyco::text::edit_record_t *records = nullptr;
                uint32_t count = 0;
                bool carried = pyco::text::buffer_edits_since(buffer, state->column_version, &records, &count);
                uint32_t begin = state->column_line_begin;
                uint32_t end = state->column_anchor;
                for (uint32_t index = 0; index < count && carried; index++)
                {
                    const pyco::text::edit_record_t &record = records[index];
                    if (record.offset <= end && record.offset + record.removed_length >= begin)
                    {
                        carried = false; // touched, its ends included
                    }
                    else if (record.offset < begin)
                    {
                        begin = begin - record.removed_length + record.inserted_length;
                        end = end - record.removed_length + record.inserted_length;
                    }
                }
                state->column_known = carried;
                state->column_line_begin = begin;
                state->column_anchor = end;
                state->column_version = buffer.version;
            }
            // Counted from the nearer of the anchor and the line's start: Home after End
            // on a line of 50 MB counted the line backwards from an anchor near its end.
            uint32_t before = 0;
            uint32_t from_anchor = state->column_anchor > head ? state->column_anchor - head : head - state->column_anchor;
            if (state->column_known && state->column_line_begin == line_begin && from_anchor < head - line_begin)
            {
                uint32_t anchor = state->column_anchor;
                before = head >= anchor ? state->column_before_anchor + pyco::text::buffer_grapheme_count(buffer, anchor, head)
                                        : state->column_before_anchor - pyco::text::buffer_grapheme_count(buffer, head, anchor);
            }
            else
            {
                before = pyco::text::buffer_grapheme_count(buffer, line_begin, head);
            }
            // The next anchor: a cluster's start at least _CODE_COLUMN_ANCHOR_BYTES behind the caret, or
            // the line's start when that is nearer - so an edit at the caret, a Backspace or a short
            // word deleted, never touches what was counted.
            //
            // **Kept while the caret stays within reach of it** - four anchor lengths -
            // and moved forward from where it stood when the caret went on past that: a cluster's start
            // found backwards inside a run of regional indicators walks back through the run, a megabyte
            // on a line of flags, and that was every frame. Found back from the caret only when the caret
            // went back past it, or onto another line: once a command.
            bool far = head - line_begin > _CODE_COLUMN_ANCHOR_BYTES;
            bool reach = far && state->column_known && state->column_line_begin == line_begin && state->column_anchor + _CODE_COLUMN_ANCHOR_BYTES <= head;
            uint32_t anchor = line_begin;
            if (reach && head - state->column_anchor <= 4 * _CODE_COLUMN_ANCHOR_BYTES)
            {
                anchor = state->column_anchor;
            }
            else if (reach)
            {
                // Found back from the caret through one window where nothing longer is in the way (a
                // jump across a line once walked forward the whole of it), and forward from
                // where it stood only where a run of indicators or a long cluster is.
                if (!pyco::text::buffer_previous_grapheme_within(buffer, head - _CODE_COLUMN_ANCHOR_BYTES, CODE_ROW_START_WINDOW, &anchor))
                {
                    anchor = pyco::text::buffer_next_boundary(buffer, state->column_anchor, head - _CODE_COLUMN_ANCHOR_BYTES);
                }
            }
            else if (far)
            {
                anchor = pyco::text::buffer_previous_grapheme(buffer, head - _CODE_COLUMN_ANCHOR_BYTES);
            }
            state->column_known = true;
            state->column_version = buffer.version;
            state->column_line_begin = line_begin;
            state->column_anchor = anchor;
            state->column_before_anchor = far ? before - pyco::text::buffer_grapheme_count(buffer, anchor, head) : 0;
            return before;
        }

        code_editor_event_t code_editor(builder_t builder, const char *name, code_document_t *document, code_view_t *view, const code_editor_options_t &options, source_t source)
        {
            code_editor_event_t event = {};
            if (!document || !view)
            {
                set_error("ui: code_editor needs a document and a view");
                return event;
            }
            context_t owner = context(builder);
            state_kind_t kind = _code_kind(owner);
            synchronise_code(document);
            // A document used for the first time by its view is made here, on the context's allocator. **Its state's
            // room refused**: said by the door, the frame marked refused - so nothing it did not declare is
            // released - and nothing of the editor declared; the next frame with room makes it and draws it whole. Never
            // attached past the refusal, which would make the state again on the default allocator; the next frame is
            // asked for.
            if (!document->editor.allocator && !set_code_text(document, {}, allocator(owner)))
            {
                mark_refused(builder);
                request_frame(builder); // the next frame asks again
                return event;
            }
            if (!attach_code_view(document, view))
            {
                if (!document->_state)
                {
                    mark_refused(builder); // the state's room refused, said by the door
                    request_frame(builder);
                }
                return event; // or a view of another document: error() says so, and nothing is drawn
            }

            // The shell: the view and, while find is open, its widget floating over the view's top right - declared
            // whether or not it is open so that the view's id, and with it every piece of state under it, does not
            // move when it opens. It clips while the widget is there: a view too narrow for it cuts its leading end.
            source_t declared = options.source.file ? options.source : source;
            box_t shell = {};
            shell.id = name;
            shell.key = options.key;
            shell.width = _extent_unset(options.width) ? grow() : options.width;
            shell.height = _extent_unset(options.height) ? grow() : options.height;
            shell.disabled = options.disabled;
            shell.overflow = !options.no_find && view->find.open ? overflow_t::clip : overflow_t::visible;
            shell.source = declared;
            begin_box(builder, shell, declared);

            box_t body = {};
            body.id = "view";
            body.width = grow();
            body.height = grow();
            body.disabled = options.disabled;
            body.scrollbars = true;
            body.scroll_while_declared = true; // the view keeps where it is scrolled to: the container's offset goes with the element
            body.source = declared;
            body.style.fill = solid(theme(builder).editor.background.a > 0.0f ? theme(builder).editor.background : theme(builder).background);

            item_t before = interaction(builder, body);
            _code_view_state_t *state = (_code_view_state_t *)write_state(builder, before.id, kind);
            bool fresh = !state || !state->lines || state->serial != view->_serial;
            if (state && state->lines && state->serial != view->_serial)
            {
                // Another view's entry under this id - a view freed and a new one declared where it
                // was in the same frame: nothing of it is this view's, and it starts over.
                _code_view_restart(state, view->_serial);
            }
            if (state && !state->lines && _code_view_made(state, allocator(owner)))
            {
                state->serial = view->_serial;
                state->blink_at = time(builder);
                state->caret_version = pyco::text::carets_placed_version(document->editor, view->carets);
            }
            if (!state || !state->lines)
            {
                // Its rooms refused, and said (write_state says its own): the view is declared empty this frame, the
                // frame refused so nothing under it is released, and made when next declared.
                mark_refused(builder);
                begin_box(builder, body, declared);
                end_box(builder);
                end_box(builder); // the shell
                return event;
            }
            pyco::text::line_cache_begin(state->lines);

            // The record the callback reads is the view's, not this stack's: the callback runs inside `end`, long after
            // this function has returned, and everything it needs - the document, the options, the resolved face - has
            // to still be there. A block the view had with its state, nothing is allocated for it.
            _code_frame_t *record = state->record;
            *record = _resolve(builder, document, view, options, state);
            _code_frame_t &frame = *record;
            // **A face that measures nothing is no measurement this frame**: a row or a digit of 0, or not
            // finite - the face's making refused, a scope's size of 0 - and every per-row sum below (the page's lines, the
            // rows shown, a column's carets, the wrap's columns) would divide by it. Nothing of the view is placed: said
            // once a spell, the frame refused so nothing under it is released, and the next frame asked for once with the
            // saying - a refusal that has cleared draws then; a size the caller keeps at 0 waits for whatever next asks a
            // frame, never a frame loop. The frame's keys go with it and the app's queued commands wait, as the
            // state-refused branch above leaves them. The digit's half is the only keeper of `_code_wrap_columns`'
            // division, and no case reaches it: only a face whose "0" has no advance while its row is above 0 would.
            if (!_code_measured(frame.row_points) || !_code_measured(frame.digit_pixels))
            {
                if (!state->unmeasured_said)
                {
                    set_error("ui: code_editor: the face measures a row of %g points and a digit of %g pixels: nothing is drawn until it measures", (double)frame.row_points, (double)frame.digit_pixels);
                    state->unmeasured_said = true;
                    request_frame(builder);
                }
                mark_refused(builder);
                begin_box(builder, body, declared);
                end_box(builder);
                end_box(builder); // the shell
                return event;
            }
            // A new spell is said again. No case reaches a second one today: every size reaches here a
            // size, and a face once made is never unmade - this is the state for a cause not reachable now.
            state->unmeasured_said = false;
            frame.options.source = declared; // where what the view asks for is said to come from: the caller's line
            frame.id = before.id;
            frame.focused = before.focused;
            frame.disabled = before.state == control_state_t::disabled;
            // The provider, before anything is measured: `analyse_code` is what runs the delay
            // and the acknowledgement, and takes whatever was published since the last frame - so
            // the diagnostics this frame draws are mapped to this frame's text.
            analyse_code(document, frame.now, (float64_t)options.analysis_delay);
            // **And asks for the frame its delay ends in**: the debounce is the
            // caller's document's and no compared byte of the view's, and nothing comes when a
            // person stops typing. `analyse_code` has no builder to ask with, so a document
            // analysed with no view in the frame is its app's to pace.
            request_frame_at(builder, _code_analysis_due(document), declared); // `due`, as `analyse_code` judges it
            frame.diagnostics = !options.no_diagnostics && !frame.disabled && code_document_diagnostics(*document, nullptr) != 0;
            frame.gutter_points = _gutter_width(frame, options);
            frame.text_left = frame.gutter_points + (frame.gutter_points > 0.0f ? CODE_TEXT_PADDING : CODE_TEXT_PADDING * 0.5f);
            frame.text_paint = frame.disabled ? solid(frame.tokens->text_disabled) : solid(frame.tokens->text);

            element_result_t solved = element_result(builder, before.id);
            vector2_t viewport = {solved.viewport.x / solved.scale, solved.viewport.y / solved.scale}; // last frame's pixels, by the scale they were solved at
            float32_t bar = scrollbar_width(builder);
            // The minimap's strip, out of the text at the one place width is taken out of it. The
            // scrollbar's width is **reserved whether or not a thumb is showing**, which is the one
            // difference from how the view treats it with no strip: a minimap that moved sideways
            // the moment a file grew past a page would be a control jumping out from under the
            // pointer. And the strip never eats the last of the code - a narrow panel keeps its
            // text and loses the map, which is the way round that leaves something usable.
            frame.scrollbar_points = bar;
            if (options.minimap.enabled)
            {
                // A strip below full opacity **floats**: it takes no width out of the text, which is
                // what leaves anything behind it to show through. At 1 it reserves its width and
                // the code stops at its leading edge - and only then is it clamped to leave the
                // code a usable measure, since only then is there anything to take it from. A
                // floating strip in a narrow panel keeps its full width, which is the point of it.
                //
                // **Wrapping is the exception, and it is the rule said properly.** What covers the
                // content's far edge has to be *got past*, and with no wrapping that is the
                // horizontal scroll: the content is wider by the strip below, so full scroll
                // brings the tail of the longest line clear of it and nothing is ever permanently
                // underneath. Wrapped, there is no axis to move the text on - every line ends at
                // the measure, so every line's tail would sit under the strip for ever, which
                // three quarters of an alpha does not make readable. So a wrapped view reserves
                // the width whatever the opacity, and the transparency then says what it can
                // still say: the editor's own ground showing through the strip.
                frame.minimap_opacity = options.minimap.opacity > 0.0f ? minimum(options.minimap.opacity, 1.0f) : 1.0f;
                float32_t asked = options.minimap.width > 0.0f ? options.minimap.width : CODE_MINIMAP_WIDTH;
                float32_t room = maximum(0.0f, viewport.x - frame.text_left - bar - CODE_MINIMAP_MINIMUM);
                bool reserves = frame.minimap_opacity >= 1.0f || frame.wrap;
                frame.minimap_points = minimum(asked, reserves ? room : maximum(0.0f, viewport.x - bar));
                frame.minimap_reserved = reserves ? frame.minimap_points : 0.0f;
                // **A whole number of device pixels, at least one**, after the row's clamp:
                // the strip holds at most its pixel rows of lines - an app's 1e-6 points drew every line of the file into
                // the strip's top, every frame - and the window is placed once for the whole strip, snapped to a device
                // pixel, which keeps every row's motion one way only where a line is whole: 3 points at a scale of 1.5
                // is 4.5 pixels, and each step of the window moved every row back by up to half of one.
                float32_t line_scale = maximum(frame.scale, 0.001f);
                float32_t line_asked = minimum(options.minimap.line_height > 0.0f ? options.minimap.line_height : CODE_MINIMAP_LINE, frame.row_points);
                // Floored with a hair of tolerance: a line asked as 6 pixels arrives as 5.9999996 through the points and
                // the scale, and floored bare it would come in as 5 - a whole pixel less than asked, from rounding alone.
                frame.minimap_line = maximum(floorf(line_asked * line_scale + 1.0e-3f), 1.0f) / line_scale;
                frame.minimap_column = options.minimap.column_width > 0.0f ? options.minimap.column_width : CODE_MINIMAP_COLUMN;
            }
            frame.wraps = frame.wrap && solved.present;
            frame.wrap_pixels = frame.wraps ? maximum(0.0f, (viewport.x - frame.text_left - bar - frame.minimap_reserved) * frame.scale) : 0.0f;

            // A fold marker pressed inside the last solve, applied now: the tree it changes is
            // this frame's, and the rows it hides are hidden before anything is placed.
            if (state->fold_request)
            {
                fold_code(document, view, state->fold_request - 1, state->fold_request_folded);
                state->fold_request = 0;
            }

            pyco::text::editor_options_t live = _editor_options(*document, options);
            pyco::text::editor_set_options(&document->editor, live);
            _synchronise_map(&frame);
            _code_scroll_take(&frame, fresh);

            uint64_t before_version = document->editor.buffer.version;
            uint64_t before_carets = pyco::text::carets_version(document->editor, view->carets);
            // **A preedit outlives no keyboard.** The core ends the OS's text input when the keyboard
            // leaves (focus.cpp), and the composition the IME was building would stay in the view's
            // set with nothing left to finish it - in a hidden tab, for as long as it is hidden. The
            // first frame the view is drawn after the keyboard left it - this one, or the one it is
            // shown again in - commits it, as a press or a drop does: what was typed is kept, which is
            // what the platform's own text views do when they lose first responder.
            if (view->_focused && !before.focused && pyco::text::editor_composition(document->editor, view->carets).active)
            {
                pyco::text::commit_composition(&document->editor, view->carets);
            }
            view->_focused = before.focused;
            frame.completion_count = state->completion.count; // last frame's, which is what Enter and Tab ask before this frame's list exists
            // The caret's line before the input as well as after it: a fold chord folds the block
            // the caret is on *now*, and the current-line wash is drawn where it ends up.
            frame.caret_line = pyco::text::buffer_line_of(document->editor.buffer, pyco::text::editor_caret(document->editor, view->carets, 0).head);
            if (!frame.disabled)
            {
                _pointer(&frame, before);
                _text_drag(&frame, before);
                _gutter_report(&frame, &event, viewport.y);
                _minimap_press(&frame, viewport);
                pyco::text::edit_arguments_t motion = {};
                motion.page_lines = maximum(1u, (uint32_t)((viewport.y - _code_pinned_cover(frame, viewport.y)) / frame.row_points)); // what a pinned band leaves
                _queued_commands(&frame);
                _keys(&frame, before, pyco::text::default_keymap(true), options.keymap ? *options.keymap : *code_default_keymap(), motion);
                _typing(&frame, before);
            }
            view->_command_count = 0; // answered whatever the options were: a command they refused is answered too
            // What the find widget asked for last frame, and the go-to popup, before the view: both can move the caret (a
            // match walked to, a line jumped to) and find can edit, and the map, the reveal and the content's extent below
            // all have to be answering for where it ended up. The widget itself is declared after the view, over it.
            if (!options.no_find && !frame.disabled)
            {
                _code_find_top(&frame);
                _code_go_to_popup(&frame);
            }

            // The completion popup, before anything is measured: an accepted item is an edit, and
            // the map, the reveal and the content's extent all have to answer for where it left
            // the text - the same reason the strip above it is declared here.
            _code_completion_popup(&frame, frame.completion_accept);
            if (frame.completion_typed)
            {
                _typed_text(&frame, frame.completion_typed); // a commit character, typed after the row it accepted
            }
            _code_questions(&frame); // B4: a format, a rename, an action answered is an edit too

            frame.caret_line = pyco::text::buffer_line_of(document->editor.buffer, pyco::text::editor_caret(document->editor, view->carets, 0).head);
            frame.line_count = pyco::text::buffer_line_count(document->editor.buffer); // this frame's edits are in it
            _synchronise_map(&frame);                                                  // before the extent the solver takes, which is the one number it reads first
            if (!options.no_find && !frame.disabled)
            {
                _code_find_synchronise(&frame, false); // what the strip's own edits did to the matches: mapped, not walked again
            }
            // After every edit and every caret this frame made: the word it is in now is the one
            // to light, over the lines this view is showing. The range is last frame's viewport,
            // which is what every other per-frame cost here is measured against, and the margin
            // in it is what makes a wheel's row or two need no second frame.
            uint32_t visible_row = (uint32_t)maximum(0.0, floor((float64_t)_code_scroll(&frame).y / (float64_t)frame.row_points));
            uint32_t visible_within = 0;
            uint32_t visible_first = _line_map_line_at(state->map, visible_row, &visible_within);
            uint32_t visible_rows = (uint32_t)(viewport.y / frame.row_points) + 2;
            uint32_t visible_last = _line_map_line_at(state->map, visible_row + visible_rows, &visible_within);
            // ... and within a long line, over the bytes shown: its rows at the top
            // and the bottom of the viewport, which are laid out - the word's search reads them and the
            // margin, never the whole line.
            float64_t top = _code_scroll(&frame).y;
            _code_locus_t shown_top = _code_locate(&frame, {frame.text_left, (float32_t)top});
            _code_locus_t shown_bottom = _code_locate(&frame, {frame.text_left, (float32_t)(top + (float64_t)viewport.y)});
            _code_occurrences_synchronise(&frame, visible_first, visible_last, shown_top.row.begin, shown_bottom.row.end);

            // The two tooltips. The hover's word is the pointer's unless the keyboard asked for
            // one, and the underline under a Command-held word is the same word asked a different
            // question - so both are worked out once, here.
            uint32_t word_begin = 0;
            uint32_t word_end = 0;
            rectangle_t word_box = {};
            frame.pointer_byte = {};
            if (before.hovered && frame.row_points > 0.0f)
            {
                scroll_offset_t at = _code_scroll(&frame);
                vector2_t content = {before.pointer.x / before.scale + (float32_t)at.x, before.pointer.y / before.scale + (float32_t)at.y}; // last frame's pixels, by the scale they were solved at
                _code_byte_at(&frame, content, &frame.pointer_byte);
            }
            bool over_word = !options.no_hover && !frame.disabled && _code_pointer_word(&frame, &word_begin, &word_end, &word_box);
            _code_link_under(&frame, before, over_word, word_begin, word_end);
            _code_hover_layer(&frame, over_word, word_begin, word_end, word_box);
            _code_signature_layer(&frame);

            // The pair around the caret, walked only when something that could change the answer
            // has: the carets or the text (the set's version and the buffer's), the chain's reach, the
            // token bound a long line's brackets are read to, or - where the brackets are the
            // provider's syntax layer's - that layer's publish. A cache, the entry's through its
            // pointer (`_code_brackets_t`).
            frame.bracket_found = false;
            if (!options.no_bracket_match && !frame.disabled)
            {
                _code_brackets_t *brackets = state->brackets;
                uint64_t carets = pyco::text::carets_version(document->editor, view->carets);
                uint64_t layer = _code_brackets_version(*document);
                uint32_t bound = pyco::text::highlighter_bound(document->highlighter);
                // The analysis's generation beside the layer's version: another provider's
                // layer published at the same version is another layer, and a first look sent at once
                // leaves no frame between the two for the version alone to tell them apart.
                uint64_t serial = _code_analysis_serial(*document);
                if (!brackets->known || brackets->version != document->editor.buffer.version || brackets->carets != carets || brackets->frontier != document->highlighter.frontier ||
                    brackets->layer != layer || brackets->serial != serial || brackets->bound != bound)
                {
                    brackets->found = _code_brackets(&frame, &brackets->open, &brackets->close);
                    brackets->version = document->editor.buffer.version;
                    brackets->carets = carets;
                    brackets->frontier = document->highlighter.frontier;
                    brackets->layer = layer;
                    brackets->serial = serial;
                    brackets->bound = bound;
                    brackets->known = true;
                }
                frame.bracket_found = brackets->found;
                frame.bracket_open = brackets->open;
                frame.bracket_close = brackets->close;
            }

            // The chords, declared only while the view has the keyboard and only for what the
            // options leave something to do - which is how Tab leaves a read-only view.
            chord_t chords[MAXIMUM_CODE_CHORDS];
            uint32_t chord_count = 0;
            pyco::text::keymap_t text_keymap = pyco::text::default_keymap(true);
            for (uint32_t index = 0; index < text_keymap.count && chord_count < MAXIMUM_CODE_CHORDS; index++)
            {
                if (_text_acts(text_keymap.bindings[index].command, live, !options.no_tab_indent))
                {
                    chords[chord_count++] = {text_keymap.bindings[index].key, text_keymap.bindings[index].modifiers};
                }
            }
            const code_keymap_t &code = options.keymap ? *options.keymap : *code_default_keymap();
            for (uint32_t index = 0; index < code.count && chord_count < MAXIMUM_CODE_CHORDS; index++)
            {
                if (_code_acts(code.bindings[index].command, options, *document, frame.diagnostics))
                {
                    chords[chord_count++] = {code.bindings[index].key, code.bindings[index].modifiers};
                }
            }
            if ((pyco::text::editor_caret_count(document->editor, view->carets) > 1 || state->completion.open) && chord_count < MAXIMUM_CODE_CHORDS)
            {
                // Only while there is something for it to do: several carets to drop, or a list
                // to close. A view with one caret and no popup lets Escape through to whatever is
                // outside it - a dialog, a panel - exactly as an unedited field does.
                chords[chord_count++] = {application::key_t::escape, 0};
            }

            item_options_t interactive = {};
            interactive.focusable = true;
            interactive.tab_stop = true;
            interactive.no_activation_keys = true; // Enter and Space are text here
            interactive.text_input = !options.read_only;
            // Dropped text: taken as a copy, like a paste, and shown by the caret - the core's
            // highlight over a whole view would say "all of this", which is not where it lands.
            drop_target_t takes_text = {TEXT_DROP_FORMATS, PYCO_COUNT_OF(TEXT_DROP_FORMATS), 0};
            if (!options.read_only)
            {
                interactive.drop_target = &takes_text;
                interactive.no_drop_highlight = true;
            }
            // **The caret is this control's focus indicator**, and the core's ring is not drawn
            // here for two reasons, either of which is enough. A view fills the room it is given,
            // and the ring is drawn one width *outside* the element it belongs to - so three of
            // its four edges fall outside the container's clip and are cut away, leaving a single
            // line above the view that reads as a rule nobody drew rather than as focus. And in
            // the field host the **frame** carries the look while the element inside carries the
            // keyboard, which is the rule every field here follows: a ring around the value
            // alone, inside a frame that is already lit, is not what a field looks like anywhere.
            interactive.no_focus_ring = true;
            interactive.drag = true; // a selection dragged out of the view keeps tracking
            // A left press on a number an app acts on: its zone takes the right button alone, so the press is the view's -
            // a click, or a drag that selects lines - by the core's rule for a press inside an item.
            interactive.enclosed_buttons = options.numbers_interactive ? POINTER_BUTTON_LEFT : 0;
            // The gutter is not text, so the pointer over it is the arrow - a line number is
            // pressed, not typed in. `before.pointer` is what this frame's resolve saw, so the
            // answer is current; the option carrying it is one frame behind like every other item
            // option, which at a pointer's speed is a boundary crossed one frame late.
            bool over_gutter = (before.hovered || before.held) && frame.gutter_points > 0.0f && before.pointer.x / before.scale < frame.gutter_points;
            interactive.cursor = over_gutter ? application::cursor_t::arrow : application::cursor_t::text;
            interactive.role = role_t::text_field;
            interactive.focus_keys = chords; // every frame: the frame the keyboard arrives in is routed by this one's
            interactive.focus_key_count = chord_count;

            virtual_t content = {};
            // **What covers the content's far edge has to be scrollable past.** The core's tracks
            // are drawn *over* a scroll container rather than beside it, and the minimap's strip is
            // drawn over it too - so if the content ends at the viewport's right edge, the tail of
            // the longest line sits under them at full scroll and there is no scrolling left to
            // bring it clear. Clipping it, which is what keeps the strip from having code drawn
            // through it, only hides the symptom: the line is then *cut off* with nowhere further
            // to go. The content is that much wider instead, so full scroll puts the last glyph at
            // the strip's leading edge. It is the same rule a text area already follows for its
            // wrap width, said for the axis that scrolls.
            // The strip's **whole** width, floating or not: a floating strip reserves nothing out
            // of the text and still covers the far edge, so it is exactly the case this rule is
            // about. Reserved, the content already stops at its leading edge and the extra width
            // is what a reserved strip stands in rather than over.
            float32_t occluded = bar + frame.minimap_points;
            content.content_width = frame.wrap ? (float64_t)maximum(viewport.x, frame.text_left) : (float64_t)(frame.text_left + state->widest + CODE_TEXT_PADDING + occluded);
            content.content_height = _code_content_height(frame, viewport.y); // the page past the end and find's room above line 1 included
            content.declare = _declare_rows;
            content.user_data = record;
            item_t taken = virtual_item(builder, body, interactive, content, body.source);
            // **The find widget, over the text**: declared after the view, so it paints over the code and is clipped
            // with the shell; what it asks for runs at the top of the next frame (`_code_find_top`). What its fields
            // typed this frame is mapped and walked now, so the wash and the count answer the new query in this frame.
            if (!options.no_find && !frame.disabled && view->find.open)
            {
                _code_find_widget(&frame, viewport);
                _code_find_synchronise(&frame, false);
            }
            end_box(builder); // the shell

            event.item = taken;
            event.activated = taken.focus_gained;
            event.deactivated = taken.focus_lost;
            event.changed = document->editor.buffer.version != before_version;
            event.caret_moved = pyco::text::carets_version(document->editor, view->carets) != before_carets;
            if (event.caret_moved)
            {
                state->blink_at = frame.now; // typing and motion keep the caret solid
            }
            if (view->_section[0])
            {
                // A section into view, through the same door an app's "Peek" item uses. The rows
                // are settled by now - the map has been brought up to this frame's edits and the
                // sections added to it - so the row it starts at is the row it will be drawn at.
                uint32_t section_row = 0;
                uint32_t section_rows = 0;
                if (_code_section_row_of(frame, view->_section, &section_row, &section_rows))
                {
                    rectangle_t box = {frame.text_left, (float32_t)section_row * frame.row_points, 0.0f, (float32_t)section_rows * frame.row_points};
                    _reveal(&frame, box, viewport, 0.0f);
                }
                view->_section[0] = 0; // answered, found or not: a request made while the view is not drawn waits for the frame it is
            }
            // **Revealed when it was put somewhere** - by this view's own commands or by the app - and
            // never when another view's edit carried it: the set's placed version says which, from
            // the editing core that moved it, so a pane is never scrolled by typing in another.
            // **But a scroll the app wrote after placing the carets stands** (`scroll_code_view`): the carets are taken as seen
            // in every window it is drawn in, and the field is never reset - while it equals the placed version nothing has
            // been placed since, and the first placement after it differs and is revealed below. The last call wins.
            if (view->_scrolled_placed && view->_scrolled_placed == pyco::text::carets_placed_version(document->editor, view->carets))
            {
                state->caret_version = view->_scrolled_placed;
            }
            // **Never because the view gained the keyboard**: a gained keyboard moved no caret, and revealing
            // one nobody moved threw the view - a click on its minimap landed on its line and a frame later jumped to the
            // caret; a gutter zone, a fold marker, Tab, the app's own focus and an app's tab switch did the same to a person
            // who had scrolled away. Whatever puts the caret somewhere - a press in the text, a drop, a jump, find walking
            // to a match, go-to, typing, the app placing it while the view had no keyboard - moves the placed version, and
            // is revealed by it.
            if (pyco::text::carets_placed_version(document->editor, view->carets) != state->caret_version)
            {
                state->caret_version = pyco::text::carets_placed_version(document->editor, view->carets);
                _reveal_caret(&frame, viewport);
            }
            // A range the app asked for, after the caret: asked for in so many words, it is where the
            // view goes, a caret placed in the same frame included.
            _code_reveal_range(&frame, viewport);
            uint32_t head = pyco::text::editor_caret(document->editor, view->carets, 0).head;
            uint32_t line_begin = pyco::text::buffer_line_offset(document->editor.buffer, frame.caret_line);
            uint32_t column = _code_caret_column(document->editor.buffer, state, line_begin, head) + 1;
            _code_scroll_keep(&frame);
            event.text_hovered = frame.pointer_byte.found ? frame.pointer_byte.begin + 1 : 0;
            event.jumped = frame.jumped;
            event.jump = frame.jump;
            event.navigate_past = frame.navigate_past;
            event.app_command = frame.app_command;
            event.find_toggled = frame.find_toggled;
            event.find_place = frame.find_place;
            event.find_place_forward = frame.find_place_forward;
            event.outcome = frame.outcome;
            event.line = frame.caret_line + 1;
            event.column = column;
            event.caret_count = pyco::text::editor_caret_count(document->editor, view->carets);
            return event;
        }

        const _code_view_state_t *_code_view_state(builder_t builder, uint64_t view_id)
        {
            return (const _code_view_state_t *)ui::state(builder, view_id, _code_kind(context(builder)));
        }

        bool run_code_command(code_view_t *view, code_command_t command)
        {
            if (!view)
            {
                return false;
            }
            if (command == code_command_t::none)
            {
                set_error("ui: run_code_command: none is not a command");
                return false;
            }
            if (command == code_command_t::app)
            {
                set_error("ui: run_code_command: app is a binding's, with its number - an app runs its own command itself");
                return false;
            }
            if (view->_command_count >= CODE_COMMAND_QUEUE)
            {
                set_error("ui: run_code_command: %u commands already wait for the view's next frame (ui::CODE_COMMAND_QUEUE) - is it drawn?", CODE_COMMAND_QUEUE);
                return false;
            }
            view->_commands[view->_command_count++] = command;
            return true;
        }

        bool code_command_enabled(const code_document_t &document, const code_view_t &view, const code_editor_options_t &options, code_command_t command)
        {
            if (options.disabled)
            {
                return false;
            }
            if (view.carets.generation && (!document.editor.allocator || !pyco::text::carets_attached(document.editor, view.carets)))
            {
                return false; // another document's view: its frame is refused, so nothing it asks runs
            }
            bool diagnostics = !options.no_diagnostics && code_document_diagnostics(document, nullptr) != 0;
            return _code_acts(command, options, document, diagnostics);
        }

        bool code_command_checked(const code_view_t &view, const code_editor_options_t &options, code_command_t command)
        {
            switch (command)
            {
            case code_command_t::toggle_wrap:
                return _code_toggled(view.wrap, view.wrap_toggled, view.seen_wrap, options.wrap);
            case code_command_t::toggle_whitespace:
                return _code_toggled(view.whitespace, view.whitespace_toggled, view.seen_whitespace, options.whitespace);
            case code_command_t::toggle_find_in_selection:
                return view.find.in_selection; // asked of the view as it is: the scope is taken at its next frame
            case code_command_t::toggle_find_regex:
                return view.find.regex;
            case code_command_t::none:
            case code_command_t::go_to_line:
            case code_command_t::find:
            case code_command_t::find_next:
            case code_command_t::find_previous:
            case code_command_t::replace:
            case code_command_t::fold:
            case code_command_t::unfold:
            case code_command_t::fold_all:
            case code_command_t::unfold_all:
            case code_command_t::go_to_bracket:
            case code_command_t::select_to_bracket:
            case code_command_t::go_to_definition:
            case code_command_t::navigate_back:
            case code_command_t::navigate_forward:
            case code_command_t::trigger_completion:
            case code_command_t::trigger_signature:
            case code_command_t::show_hover:
            case code_command_t::next_diagnostic:
            case code_command_t::previous_diagnostic:
            case code_command_t::app:
            case code_command_t::format_document:
            case code_command_t::format_selection:
            case code_command_t::rename_symbol:
            case code_command_t::code_actions:
                return false; // an action, not a state: listed, so the next toggle is named here
            }
            return false;
        }

        void reveal_code_section(code_view_t *view, const char *section)
        {
            if (!view || !section || !section[0])
            {
                return;
            }
            // Truncated to the view's array: a name longer than that finds nothing, exactly as a
            // name no section carries does.
            size_t length = minimum(strlen(section), sizeof(view->_section) - 1);
            memcpy(view->_section, section, length);
            view->_section[length] = 0;
        }

        uint64_t code_gutter_id(builder_t builder, const char *name, uint32_t line, const char *lane, uint64_t key)
        {
            // The path the solve declares it at: the shell, the view inside it, and the zone
            // keyed by the line. Built here rather than spelled out by an app, which would be a
            // second copy of a rule only this file owns.
            return _gutter_line_id(child_id(ui::id(builder, name, key), "view"), lane, line);
        }

        void reveal_code_range(code_document_t *document, code_view_t *view, uint32_t begin, uint32_t end, code_reveal_t reveal)
        {
            if (!document || !view || !attach_code_view(document, view))
            {
                return;
            }
            pyco::text::editor_t *editor = &document->editor;
            pyco::text::remove_mark(editor, view->_reveal_range); // a second request before the frame replaces the first
            pyco::text::mark_description_t description = {};
            description.kind = pyco::text::mark_kind_t::range;
            description.begin = minimum(begin, end);
            description.end = maximum(begin, end);
            description.owner = view->carets; // it goes with the view
            view->_reveal_range = pyco::text::add_mark(editor, description);
            view->_reveal_mode = reveal;
        }

        // The window's state for this view as its last solve left it, or null: drawn nowhere in
        // this window, drawn under the id for another view, or not solved yet. Read, never made.
        static const _code_view_state_t *_code_solved(builder_t builder, const char *name, const code_view_t &view, uint64_t key)
        {
            if (!name || !view._serial)
            {
                return nullptr;
            }
            const _code_view_state_t *state = _code_view_state(builder, child_id(ui::id(builder, name, key), "view"));
            return state && state->serial == view._serial && state->geometry.solved ? state : nullptr;
        }

        bool code_offset_rectangle(builder_t builder, const char *name, const code_document_t &document, const code_view_t &view, uint32_t offset, rectangle_t *out, uint64_t key)
        {
            const _code_view_state_t *state = _code_solved(builder, name, view, key);
            const pyco::text::editor_t &editor = document.editor;
            if (!state || !out || !pyco::text::carets_attached(editor, view.carets) || state->geometry.version != editor.buffer.version || offset > pyco::text::buffer_length(editor.buffer))
            {
                return false; // the rows it would answer from are about another text
            }
            uint32_t line = pyco::text::buffer_line_of(editor.buffer, offset);
            if (line >= _line_map_lines(state->map) || !_line_map_rows(state->map, line))
            {
                return false; // folded away: it has no row
            }
            // The row laid out as the solve laid it out, into this call's scratch and never the
            // view's cache, which a question does not write: the same face, style and wrap, the same
            // cut of a long line into rows, and the view's preedit spliced in, so the x is the one drawn.
            const _code_geometry_t &geometry = state->geometry;
            pyco::text::layout_options_t layout = {};
            if (geometry.wraps)
            {
                layout.wrap = pyco::text::wrap_t::word;
                layout.width = geometry.wrap_pixels;
                layout.constrained = true;
            }
            allocator_t *scratch = _code_scratch();
            const pyco::text::buffer_t &buffer = editor.buffer;
            _code_row_t row = _code_row(buffer, line, _code_row_at(buffer, line, offset, state->row_starts, false), state->row_starts, false); // the view's starts read, never written
            string_t text = _code_row_text(editor, view.carets, row, scratch);
            if (!text.data)
            {
                // the row's text - its composition the input method's, any length - refused its room:
                // no place to answer this frame, said, as a row not laid out is
                set_error("ui: code_offset_rectangle: the room for a row's text was refused: no place this frame");
                return false;
            }
            pyco::text::paragraph_t paragraph = pyco::text::layout(geometry.text, geometry.style, text, layout, scratch);
            if (!paragraph.lines)
            {
                return false; // not laid out, and said: no place to answer this frame, never the row's first
            }
            _code_preedit_t preedit = _preedit_on_row(editor, view.carets, row);
            uint32_t drawn = _code_to_drawn(preedit, offset - row.begin);
            uint32_t text_row = _code_text_row_in(state->map, state->sections.data, state->sections.length, line);
            // The visual rows before the byte-row: one each unwrapped; wrapped, the line's tree as the next
            // frame will start from it - each kept tree carried to this version as a copy in scratch, by
            // the frame's own carry, the view's trees untouched (`_code_wrap_carried`) - else the estimate.
            uint32_t before = row.row;
            if (geometry.wraps && row.row)
            {
                uint32_t each = maximum(1u, (CODE_ROW_BYTES + geometry.wrap_columns - 1) / maximum(geometry.wrap_columns, 1u));
                before = row.row * each;
                for (uint32_t index = 0; state->wraps && index < state->wraps->trees.length; index++)
                {
                    _code_wrap_tree_t carried = {};
                    if (_code_wrap_carried(state->wraps->trees.data[index], buffer, scratch, &carried) && carried.line == line && carried.columns == geometry.wrap_columns)
                    {
                        before = _code_wrap_before(carried, row.row);
                    }
                }
            }
            rectangle_t place = _code_place(geometry.text_left, geometry.row_points, geometry.scale, text_row, &paragraph, drawn, before + pyco::text::line_of(paragraph, drawn));
            *out = {place.x - (float32_t)geometry.offset.x, place.y - (float32_t)geometry.offset.y, place.width, place.height};
            return true;
        }

        // A wrapped line's tree as the next frame will start from it, carried to this version as a copy in scratch by the
        // frame's own carry, the view's trees untouched (`_code_wrap_carried`); false where the view keeps none for the
        // line, and its rows before a byte-row are then the estimate.
        static bool _code_line_wraps(const _code_view_state_t &state, const pyco::text::buffer_t &buffer, uint32_t line, allocator_t *scratch, _code_wrap_tree_t *out)
        {
            for (uint32_t index = 0; state.wraps && index < state.wraps->trees.length; index++)
            {
                _code_wrap_tree_t carried = {};
                if (_code_wrap_carried(state.wraps->trees.data[index], buffer, scratch, &carried) && carried.line == line && carried.columns == state.geometry.wrap_columns)
                {
                    *out = carried;
                    return true;
                }
            }
            return false;
        }

        uint32_t code_range_rectangles(builder_t builder, const char *name, const code_document_t &document, const code_view_t &view, uint32_t begin, uint32_t end, rectangle_t *out,
                                       uint32_t capacity, code_range_place_t *place, uint64_t key)
        {
            code_range_place_t where = {};
            if (place)
            {
                *place = where;
            }
            const _code_view_state_t *state = _code_solved(builder, name, view, key);
            const pyco::text::editor_t &editor = document.editor;
            const pyco::text::buffer_t &buffer = editor.buffer;
            uint32_t length = pyco::text::buffer_length(buffer);
            if (!state || !pyco::text::carets_attached(editor, view.carets) || state->geometry.version != buffer.version || begin >= end || begin >= length)
            {
                return 0; // not laid out here, about another text, or nothing to place
            }
            end = minimum(end, length);
            const _code_geometry_t &geometry = state->geometry;
            float32_t row_points = geometry.row_points;
            if (row_points <= 0.0f)
            {
                return 0;
            }
            // **The rows on screen** are the whole cost: the lines between the solve's first and last, and of a long line
            // only its byte-rows whose visual rows meet the view's.
            float64_t top = geometry.offset.y;
            uint32_t top_row = (uint32_t)maximum(0.0, floor(top / (float64_t)row_points));
            uint32_t bottom_row = (uint32_t)maximum(0.0, ceil((top + (float64_t)geometry.viewport_height) / (float64_t)row_points));
            uint32_t first = pyco::text::buffer_line_of(buffer, begin);
            uint32_t last = pyco::text::buffer_line_of(buffer, end);
            if (last > first && pyco::text::buffer_line_offset(buffer, last) == end)
            {
                last--; // ending at a line's first byte: that line holds nothing of it
            }
            where.above = first < geometry.first_line;
            where.below = last > geometry.last_line;
            pyco::text::layout_options_t layout = {};
            if (geometry.wraps)
            {
                layout.wrap = pyco::text::wrap_t::word;
                layout.width = geometry.wrap_pixels;
                layout.constrained = true;
            }
            allocator_t *scratch = _code_scratch();
            float32_t row_pixels = row_points * geometry.scale;
            uint32_t count = 0;
            uint32_t line = maximum(first, geometry.first_line);
            uint32_t stop = minimum(last, geometry.last_line);
            while (line <= stop && line < _line_map_lines(state->map))
            {
                if (!_line_map_rows(state->map, line))
                {
                    // A fold's hidden run: said, and stepped over whole to the line at the row it would have had - never a
                    // walk of its lines, which may be a million.
                    where.hidden = true;
                    uint32_t within = 0;
                    uint32_t next = _line_map_line_at(state->map, _line_map_row_of(state->map, line), &within);
                    line = next > line ? next : stop + 1;
                    continue;
                }
                uint32_t text_row = _code_text_row_in(state->map, state->sections.data, state->sections.length, line);
                uint32_t line_begin = pyco::text::buffer_line_offset(buffer, line);
                uint32_t row_count = _code_row_count(buffer, line);
                uint32_t row_first = begin > line_begin ? _code_row_at(buffer, line, begin, state->row_starts, false) : 0;
                uint32_t row_last = _code_row_at(buffer, line, end, state->row_starts, false);
                row_last = line < last ? row_count - 1 : minimum(row_last, row_count - 1);
                _code_wrap_tree_t tree = {};
                bool treed = geometry.wraps && row_count > 1 && _code_line_wraps(*state, buffer, line, scratch, &tree);
                uint32_t each = geometry.wraps ? maximum(1u, (CODE_ROW_BYTES + geometry.wrap_columns - 1) / maximum(geometry.wrap_columns, 1u)) : 1u;
                for (uint32_t byte_row = row_first; byte_row <= row_last; byte_row++)
                {
                    uint32_t before = treed ? _code_wrap_before(tree, byte_row) : byte_row * each; // the visual rows of the byte-rows before it
                    uint32_t at = text_row + before;
                    if (at >= bottom_row)
                    {
                        where.below = true; // the rest of this line, and every line after, is under the view
                        break;
                    }
                    uint32_t spans = treed ? _code_wrap_rows(tree, byte_row) : each;
                    if (at + spans <= top_row)
                    {
                        where.above = true; // a long line's rows above the view: skipped, never laid out
                        continue;
                    }
                    _code_row_t row = _code_row(buffer, line, byte_row, state->row_starts, false); // the view's starts read, never written
                    string_t text = _code_row_text(editor, view.carets, row, scratch);
                    if (!text.data)
                    {
                        set_error("ui: code_range_rectangles: the room for a row's text was refused: no rectangles this frame");
                        return 0;
                    }
                    pyco::text::paragraph_t paragraph = pyco::text::layout(geometry.text, geometry.style, text, layout, scratch);
                    if (!paragraph.lines)
                    {
                        return 0; // not laid out, and said: no place to answer this frame
                    }
                    _code_preedit_t preedit = _preedit_on_row(editor, view.carets, row);
                    uint32_t local_begin = _code_to_drawn(preedit, maximum(begin, row.begin) - row.begin);
                    uint32_t local_end = _code_to_drawn(preedit, minimum(end, row.text_end) - row.begin);
                    uint32_t needed = pyco::text::range_rectangles(paragraph, text, local_begin, local_end, nullptr, 0);
                    rectangle_t *pieces = needed ? allocate_array<rectangle_t>(scratch, needed) : nullptr;
                    if (needed && !pieces)
                    {
                        set_error("ui: code_range_rectangles: the room for a row's pieces was refused: no rectangles this frame");
                        return 0;
                    }
                    pyco::text::range_rectangles(paragraph, text, local_begin, local_end, pieces, needed);
                    // **A line's break alone** (an empty line inside the range, or a range ending past a line's last
                    // character with nothing of it on this row): a piece of no width at the line's end.
                    bool breaks = row.last && end > row.text_end && begin <= row.text_end;
                    rectangle_t bare = {};
                    if (!needed && breaks)
                    {
                        rectangle_t caret = pyco::text::caret_rectangle(paragraph, (uint32_t)text.length);
                        bare = {caret.x, caret.y, 0.0f, caret.height};
                        pieces = &bare;
                        needed = 1;
                    }
                    for (uint32_t piece = 0; piece < needed; piece++)
                    {
                        uint32_t within = (uint32_t)maximum(0.0f, floorf((pieces[piece].y + row_pixels * 0.5f) / row_pixels)); // the paragraph's line it is on
                        uint32_t visual = at + within;
                        if (visual < top_row)
                        {
                            where.above = true;
                            continue;
                        }
                        if (visual >= bottom_row)
                        {
                            where.below = true;
                            continue;
                        }
                        if (out && count < capacity)
                        {
                            out[count] = {geometry.text_left + pieces[piece].x / geometry.scale - (float32_t)geometry.offset.x, (float32_t)visual * row_points - (float32_t)geometry.offset.y,
                                          pieces[piece].width / geometry.scale, row_points};
                        }
                        count++;
                    }
                }
                line++;
            }
            if (place)
            {
                *place = where;
            }
            return count;
        }

        bool code_pinned_fold_column(const code_pinned_t &pinned, float32_t *x, float32_t *width)
        {
            if (!x || !width || !(pinned._fold_width > 0.0f))
            {
                return false;
            }
            *x = pinned._fold_x;
            *width = pinned._fold_width;
            return true;
        }

        bool code_visible_lines(builder_t builder, const char *name, const code_view_t &view, uint32_t *first, uint32_t *last, uint64_t key)
        {
            const _code_view_state_t *state = _code_solved(builder, name, view, key);
            if (!state || !first || !last)
            {
                return false;
            }
            *first = state->geometry.first_line;
            *last = state->geometry.last_line;
            return true;
        }

        void free_code_view(code_document_t *document, code_view_t *view)
        {
            if (!view)
            {
                return;
            }
            // The document's part of the view - its carets and every mark it owns, its folds, its top
            // line and its navigation stack - goes with the set, back to the document, which is gone
            // already when it is null (`free_code` took them).
            if (document && document->editor.allocator && pyco::text::carets_attached(document->editor, view->carets))
            {
                pyco::text::detach_carets(&document->editor, view->carets);
            }
            _code_view_folds_free(view);
            list_free(&view->navigation);
            *view = {};
        }

    } // namespace ui
} // namespace pyco
