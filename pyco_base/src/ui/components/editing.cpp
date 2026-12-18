// pyco_base/src/ui/components/editing.cpp - the editing element every
// text-taking control is built on.
//
// The editing core is headless: a piece table, carets, undo, filters, IME composition
// and a keymap that knows nothing of a frame. This file is the whole of what the ui adds to it -
// an item that takes the keyboard and an OS text input session, one frame's events turned into
// commands, the caller's byte array kept in step with the buffer, and the line drawn with its
// selection, its preedit and its caret at a horizontal offset that keeps the caret inside the
// element. Nothing else in the library places a caret.
//
// Two rules shape it. The editor lives in the state store **only while the element has the
// keyboard**: a form of thirty fields costs thirty text elements and one piece table, and an
// entry that expires with the dialog it was in gives its buffer and its undo pool back through
// the store's release hook. And the element draws itself, focused or not, rather than delegating
// to a text leaf when it is idle - or the glyphs would shift the moment it was focused.

#include "internal.h"
#include <math.h>
#include <stdio.h> // snprintf
#include <string.h>

namespace pyco
{
    namespace ui
    {
        constexpr float32_t SCROLL_MARGIN = 2.0f;      // points kept between the caret and the edge it was scrolled to
        constexpr uint32_t MAXIMUM_EDIT_CHORDS = 80;   // the multi-line keymap plus the field's own
        constexpr uint32_t MINIMUM_VALUE_CAPACITY = 2; // one byte and its terminator
        constexpr const char *BULLET = "\xe2\x80\xa2"; // U+2022, what a password draws instead of its glyphs
        constexpr uint32_t BULLET_BYTES = 3;

        // ---- the state ---------------------------------------------------------------------

        struct _editing_state_t
        {
            pyco::text::editor_t editor;
            pyco::text::caret_set_t carets; // the field's one set: a field is an editor with one view of it
            // The laid-out lines, **behind a pointer the entry owns**: a cache's
            // clock moves every frame (`line_cache_begin`), and the store compares an entry's own
            // bytes - kept here by value, a focused field never let its context rest. What the next
            // frame reads of the text is the editor's version, which is in the bytes.
            pyco::text::line_cache_t *lines;
            float32_t scroll;       // points of the line hidden past the left edge: points and not pixels, so a zoom that moves leaves it on the line where it was
            uint32_t undo_mark;     // where the history stood when the edit began: what Escape reverts to, and what "edited" is measured against
            uint64_t value_hash;    // the caller's array as this element last read or wrote it: a change behind its back reloads
            uint64_t caret_version; // the set's version the caret was last seen at
            float64_t blink_at;     // when it last moved: the blink's phase origin
            uint32_t press_offset;  // the byte a press landed on: a dragged selection's anchor
            bool dragging;          // a press is still down, so motion extends the selection
            bool press_selects_all; // that press brought the keyboard to an element showing a stand-in: the value stays selected whole until the press drags
            bool made;              // the editor and its line cache made: what decides the make is the write copy, never the snapshot
        };

        static void _release_editing(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data);
            _editing_state_t *editing = (_editing_state_t *)value;
            if (editing->lines)
            {
                allocator_t *cache_allocator = editing->lines->allocator; // the one the cache was made with, which it keeps
                pyco::text::line_cache_free(editing->lines);
                free(cache_allocator, editing->lines, sizeof(*editing->lines));
            }
            pyco::text::editor_free(&editing->editor);
        }

        // A kind is its name, so this registers and looks up at once: a control is first used
        // in the middle of a frame and has nowhere of its own to keep a kind between calls.
        static state_kind_t _editing_kind(context_t owner)
        {
            return register_state(owner, "ui.editing", sizeof(_editing_state_t), alignof(_editing_state_t), state_lifetime_t::while_declared, _release_editing, nullptr);
        }

        static bool _edited(const _editing_state_t &editing)
        {
            return pyco::text::editor_undo_mark(editing.editor) != editing.undo_mark;
        }

        // What one call resolves once and every step below reads. The line box is the
        // element's own height in pixels, which is arithmetic from the face rather than the
        // rectangle the solver gave: the drawing must not depend on a size that is one frame
        // old, and only the scroll (which is meaningless until there is a width) may.
        // What a scroll container's own thumbs cover of the content it holds, in pixels.
        struct _bars_t
        {
            float32_t vertical, horizontal; // 0 when that thumb is not there
        };

        struct _editing_frame_t
        {
            pyco::text::context_t text;
            pyco::text::text_style_t style;
            float32_t scale;
            float32_t line_pixels;
            bool wraps;            // the lines wrap this frame, at `wrap_pixels`: asked for (`wrap`) and with an element solved to say how wide - the frame an area first appears in has none, and lays its lines out unwrapped
            float32_t wrap_pixels; // ... which is the room inside the element last frame, less what a thumb covers - and **may be nothing: a width that ran out is a width**, at which the lines wrap as they do at a pixel, never "they do not wrap"
            _bars_t bars;          // what the scroll container's own thumbs cover of the content
            paint_t value;         // the glyphs: the scope's text paint, or the theme's, or the disabled one
            paint_t placeholder;
            const theme_t *tokens;
            bool password;
            bool multi_line;
            bool wrap;
        };

        // What one call resolves from the builder before it declares anything: the face and
        // size a value is drawn in, which a text area's rows are counted in as well.
        static _editing_frame_t _resolve_frame(builder_t builder, const _editing_options_t &options)
        {
            context_t owner = context(builder);
            _editing_frame_t frame = {};
            frame.text = text_context(owner);
            frame.style.face = face(builder);
            frame.scale = scale(builder);
            frame.style.pixel_size = font_size(builder) * frame.scale;
            frame.tokens = &theme(builder);
            frame.password = options.password;
            frame.multi_line = options.multi_line;
            frame.wrap = options.multi_line && options.wrap;
            pyco::text::face_metrics_t metrics = pyco::text::metrics(frame.text, frame.style.face, frame.style.pixel_size);
            frame.line_pixels = metrics.ascent + metrics.descent + metrics.line_gap;
            return frame;
        }

        float32_t _editing_line_height(builder_t builder)
        {
            _editing_frame_t frame = _resolve_frame(builder, {});
            return frame.scale > 0.0f ? frame.line_pixels / frame.scale : frame.line_pixels;
        }

        // The blink is measured from the last time the caret moved, so typing never blinks
        // mid-word; a frame's time is one value, so every caret on screen blinks together.
        // **A blink is a run of boundaries in time**: boundary k is this one
        // expression, in float64, and the caret shows in the even halves between them. The half a
        // frame's time is in is found by comparing it with the boundaries - a division gives the
        // guess and the comparisons correct it - and the next boundary is asked for verbatim: so
        // the frame at a boundary is the first that shows the flip, and none before it does. A
        // phase taken modulo the period and a difference narrowed to seconds were a hair either side.
        static float64_t _blink_boundary(float64_t origin, int64_t boundary) { return origin + (float64_t)boundary * (BLINK_PERIOD * 0.5); }

        // A caret is drawn only where typing lands: the element holds the keyboard - the callers'
        // question - and its window has the focus. In a window without it none is drawn, as on
        // macOS and Windows, and none is asked for: drawn solid it would say "type here" with the
        // typing going elsewhere. From the frame the window has it again the blink begins there,
        // so the caret comes back solid, as AppKit's does. Where it is drawn, its next flip is
        // asked for, whichever half it is in - which is all that keeps a blink blinking in a
        // program that draws only when asked.
        bool _caret_drawn(builder_t builder, float64_t moved_at, source_t source)
        {
            float64_t since = 0.0;
            if (!window_focused(builder, &since))
            {
                return false;
            }
            float64_t origin = maximum(moved_at, since);
            float64_t now = time(builder);
            int64_t half = 0; // the half `now` is in: before the origin, the first
            if (now >= origin)
            {
                half = (int64_t)((now - origin) / (BLINK_PERIOD * 0.5));
                while (half > 0 && _blink_boundary(origin, half) > now)
                {
                    half--;
                }
                while (_blink_boundary(origin, half + 1) <= now)
                {
                    half++;
                }
            }
            request_frame_at(builder, _blink_boundary(origin, half + 1), source);
            return half % 2 == 0;
        }

        color_t _selection_color(builder_t builder, bool holds_keyboard)
        {
            const theme_t &tokens = theme(builder);
            bool typing_lands = holds_keyboard && window_focused(builder);
            return typing_lands || !(tokens.selection_inactive.a > 0.0f) ? tokens.selection : tokens.selection_inactive;
        }

        // What is drawn: the editor's line, or - for a password - one bullet per grapheme of
        // it. A password's offsets are therefore bullets and not the buffer's bytes, and the
        // two are mapped by counting graphemes, which is exact because every bullet is one
        // glyph of the same width. The paragraph is copied by value: it lives in the line
        // cache or, for a password, in the frame's temporary arena, and both outlive the call.
        struct _display_t
        {
            pyco::text::paragraph_t paragraph;
            string_t drawn;  // what the paragraph was laid out from - the buffer's line with its preedit, or a password's bullets - for its hit tests
            string_t source; // the buffer's text, for a password's grapheme walk
            bool password;
            bool valid;
        };

        // ---- the caller's array ------------------------------------------------------------

        // The buffer into the caller's array. The editor's maximum_length is that array's
        // capacity, so the text always fits; the grapheme walk is the guard for a caller that
        // shrank the array under a live editor.
        static bool _write_value(const pyco::text::editor_t &editor, char *text, size_t capacity, uint64_t *hash)
        {
            string_t value = pyco::text::editor_text(editor, allocator_temporary());
            if (!value.data)
            {
                return false; // the copy was refused, and error() said so: the array keeps the value it had
            }
            uint32_t length = value.length;
            while (length > (uint32_t)(capacity - 1))
            {
                length = pyco::text::previous_grapheme(value, length);
            }
            if (strlen(text) == (size_t)length && memcmp(text, value.data, length) == 0)
            {
                return false;
            }
            memcpy(text, value.data, length);
            text[length] = 0;
            *hash = hash_text(text);
            return true;
        }

        // ---- the line ----------------------------------------------------------------------

        // Where a byte of the buffer sits in what is drawn, and back. They differ while an IME
        // is composing - the preedit is drawn and is not in the buffer, so everything after it
        // is that many bytes further along - and for a password, where the drawn text is
        // bullets and the mapping is a count of graphemes.
        static uint32_t _graphemes_before(string_t text, uint32_t offset)
        {
            uint32_t count = 0;
            for (uint32_t at = 0; at < offset && at < text.length; at = pyco::text::next_grapheme(text, at))
            {
                count++;
            }
            return count;
        }

        static uint32_t _display_offset(const _display_t &display, const _editing_state_t &editing, uint32_t offset)
        {
            if (display.password)
            {
                return _graphemes_before(display.source, offset) * BULLET_BYTES;
            }
            pyco::text::composition_t composition = pyco::text::editor_composition(editing.editor, editing.carets);
            if (!composition.active || offset <= composition.offset)
            {
                return offset;
            }
            return offset + composition.text.length;
        }

        static uint32_t _buffer_offset(const _display_t &display, const _editing_state_t &editing, uint32_t offset)
        {
            if (display.password)
            {
                uint32_t graphemes = offset / BULLET_BYTES;
                uint32_t at = 0;
                for (uint32_t index = 0; index < graphemes && at < display.source.length; index++)
                {
                    at = pyco::text::next_grapheme(display.source, at);
                }
                return at;
            }
            pyco::text::composition_t composition = pyco::text::editor_composition(editing.editor, editing.carets);
            if (!composition.active || offset <= composition.offset)
            {
                return offset;
            }
            uint32_t preedit_end = composition.offset + composition.text.length;
            return offset >= preedit_end ? offset - composition.text.length : composition.offset;
        }

        // What is drawn, laid out. The ordinary case is the line cache's entry - the buffer's
        // bytes with the preedit spliced in where it sits, shaped exactly as the solver shapes
        // a text leaf (no kerning, no letter spacing) so a field's value and the label beside
        // it are the same text. A password is laid out here instead: the cache lays out the
        // editor's own text, and a password never draws that (nor its preedit, which is why an
        // IME's composition is not shown in one).
        static _display_t _editor_display(_editing_state_t *editing, const _editing_frame_t &frame)
        {
            _display_t display = {};
            display.password = frame.password;
            if (!frame.password)
            {
                pyco::text::layout_options_t layout = {}; // one line, unconstrained: it scrolls rather than wraps
                pyco::text::span_provider_t spans = {};
                const pyco::text::paragraph_t *cached = pyco::text::cached_line(editing->lines, frame.text, editing->editor, editing->carets, 0, frame.style, layout, spans);
                if (cached)
                {
                    display.paragraph = *cached;
                    display.drawn = pyco::text::cached_paragraph_text(*editing->lines, cached);
                    display.valid = true;
                }
                return display;
            }
            display.source = pyco::text::editor_text(editing->editor, allocator_temporary());
            if (!display.source.data)
            {
                return display; // refused, and said: nothing is drawn this frame, as for a line the cache was refused
            }
            uint32_t graphemes = _graphemes_before(display.source, display.source.length);
            char *bullets = (char *)allocate(allocator_temporary(), (size_t)graphemes * BULLET_BYTES + 1);
            if (!bullets)
            {
                set_error("ui: a password's room for %u bullets was refused", graphemes);
                return display;
            }
            for (uint32_t index = 0; index < graphemes; index++)
            {
                memcpy(bullets + (size_t)index * BULLET_BYTES, BULLET, BULLET_BYTES);
            }
            bullets[graphemes * BULLET_BYTES] = 0;
            pyco::text::layout_options_t layout = {};
            display.drawn = {bullets, graphemes * BULLET_BYTES};
            display.paragraph = pyco::text::layout(frame.text, frame.style, display.drawn, layout, allocator_temporary());
            display.valid = display.paragraph.lines != nullptr; // not laid out, and said: nothing drawn this frame
            return display;
        }

        static float32_t _line_top(const pyco::text::paragraph_t &paragraph, const _editing_frame_t &frame)
        {
            return (frame.line_pixels - paragraph.size.y) * 0.5f; // pixels: the line centred in the element's line box
        }

        // A point in the element's own space (pixels, as item_t::pointer is) to a byte of the
        // buffer. A point left of the text answers with the first byte and one right of it
        // with the last, which is what makes a drag past the edge scroll: the caret lands
        // outside the visible window and the scroll follows it.
        static uint32_t _offset_at(const _display_t &display, const _editing_state_t &editing, const _editing_frame_t &frame, vector2_t local, float32_t scroll)
        {
            vector2_t point = {local.x + scroll, local.y - _line_top(display.paragraph, frame)};
            return _buffer_offset(display, editing, pyco::text::offset_at(display.paragraph, display.drawn, point));
        }

        // The paragraph offset the caret is drawn at: inside the preedit while an IME is
        // composing, at the primary caret otherwise.
        static uint32_t _caret_offset(const _display_t &display, const _editing_state_t &editing)
        {
            pyco::text::composition_t composition = pyco::text::editor_composition(editing.editor, editing.carets);
            if (composition.active && !display.password)
            {
                return composition.offset + minimum(composition.caret, composition.text.length);
            }
            return _display_offset(display, editing, pyco::text::editor_caret(editing.editor, editing.carets, 0).head);
        }

        // The caret has to be inside the element. The visible width is the rectangle the solve
        // gave last frame - the one quantity here that cannot be arithmetic, and the one where
        // a frame of lag costs nothing: a scroll means nothing until the element has a width,
        // and a resize settles in a frame.
        static void _scroll_to_caret(_editing_state_t *editing, const item_t &item, const _display_t &display, const _editing_frame_t &frame)
        {
            // In this frame's pixels, which the line is laid out at: last frame's width by the scale
            // it was solved at, and the scroll the points it is kept in.
            float32_t visible = item.rectangle.width * (frame.scale / item.scale);
            if (!display.valid || !(visible > 0.0f))
            {
                editing->scroll = 0.0f;
                return;
            }
            float32_t was = editing->scroll * frame.scale;
            float32_t scroll = was;
            float32_t margin = SCROLL_MARGIN * frame.scale;
            float32_t caret = pyco::text::caret_rectangle(display.paragraph, _caret_offset(display, *editing)).x;
            if (caret - scroll < margin)
            {
                scroll = caret - margin;
            }
            if (caret - scroll > visible - margin)
            {
                scroll = caret - visible + margin;
            }
            scroll = clamp(scroll, 0.0f, maximum(0.0f, display.paragraph.size.x + CARET_WIDTH * frame.scale - visible));
            if (scroll != was)
            {
                editing->scroll = scroll / frame.scale; // only where it moved: a round trip through the scale is not the identity, and the entry is the settle's
            }
        }

        // ---- the pointer -------------------------------------------------------------------

        // A press places the caret, a press that moves drags a selection out, a double click
        // takes the word. The pointer is read from the item for the whole gesture - the core
        // answers it in the item's own space while the item holds it, so a selection dragged
        // out of the field keeps tracking.
        // A press lands on `offset`: the caret goes there and a drag extends from it - unless it is
        // the press that brought the keyboard to an element showing a stand-in (`idle_text`), which
        // leaves the whole value selected. The person pressed on the em dash and not on the
        // value's characters, so the byte under the pointer names a place in text they have never
        // seen - and a caret put there makes the first keystroke add to the value it was meant to
        // replace, a multi-selection typed over as "7many". It is still a press, so a drag from it
        // selects from where it landed. One rule for a line and for a text area, which is why it
        // is here and not in either.
        static void _press_at(_editing_state_t *editing, uint32_t offset)
        {
            pyco::text::commit_composition(&editing->editor, editing->carets); // a press ends whatever the IME was building
            editing->press_offset = offset;
            editing->dragging = true;
            if (!editing->press_selects_all)
            {
                pyco::text::editor_set_selection(&editing->editor, editing->carets, offset, offset);
            }
        }

        // ...the press held over `offset`: the selection runs from the press to here - once it has
        // left the byte it landed on, for a press that kept the whole value selected.
        static void _press_held(_editing_state_t *editing, uint32_t offset)
        {
            if (editing->press_selects_all && offset == editing->press_offset)
            {
                return;
            }
            editing->press_selects_all = false;
            pyco::text::editor_set_selection(&editing->editor, editing->carets, editing->press_offset, offset);
        }

        static void _press_released(_editing_state_t *editing)
        {
            editing->dragging = false;
            editing->press_selects_all = false;
        }

        static void _pointer(_editing_state_t *editing, const item_t &item, const _display_t &display, const _editing_frame_t &frame)
        {
            if (!display.valid)
            {
                return;
            }
            pyco::text::editor_t *editor = &editing->editor;
            if (item.pressed)
            {
                _press_at(editing, _offset_at(display, *editing, frame, item.pointer, editing->scroll * frame.scale));
            }
            else if (editing->dragging && item.held)
            {
                _press_held(editing, _offset_at(display, *editing, frame, item.pointer, editing->scroll * frame.scale));
            }
            if (item.released)
            {
                _press_released(editing);
            }
            if (item.double_clicked)
            {
                apply(editor, editing->carets, pyco::text::edit_command_t::select_word);
            }
        }

        // ---- dropped text -----------------------------------------------------------------
        //
        // **A text drag let go on the element is a paste at that point**: the
        // element declares that it takes text, shows where the text would go while such a drag
        // is over it, and at the drop puts the caret there and runs the command a paste runs -
        // so the single-line rule, the length cap, the filter and the undo step are a paste's,
        // by being the same function. The point is the release's, which is what the core hands a
        // target on the frame it is dropped on, and it is turned into a byte by the functions a
        // press goes through - a password's bullets and a text area's lines are hit as a press
        // hits them.

        // Where the text of a drag held over the element would go. It is drawn as the caret and
        // **in place of the element's own**, since a field that has the keyboard would otherwise
        // show two and only one of them is where the next thing lands.
        struct _drop_caret_t
        {
            bool shown;
            bool whole;      // over a stand-in: the drop replaces the whole value, so the mark is at its start
            uint32_t offset; // the byte of the buffer, when the element has an editor
        };

        static void _draw_caret(render_buffer_t buffer, float32_t x, float32_t y, float32_t height, const _editing_frame_t &frame)
        {
            style_t bar = {};
            bar.fill = frame.value;
            add_rect(buffer, {x / frame.scale, y / frame.scale, CARET_WIDTH, height / frame.scale}, bar);
        }

        // The drop itself, on an editor that exists: the caret to the release - or the whole
        // value selected, where what the person aimed at was a stand-in and the byte under the
        // pointer names nothing - and the paste. A drop ends whatever the IME was building and
        // whatever press was being held, as a press does.
        //
        // **On the focus the text goes in at the element's own caret** (
        // `drop_t::on_focus`): a payload carried by the keyboard or a pad and put down on the
        // focused element is on the element and at no point of it - `item_t::pointer` is its
        // middle and names nothing - so the selection is left as it stands, which is where a
        // paste goes, and no second mark was drawn for it: the caret the element already shows
        // is where the text will go. Where the element did not have the keyboard - the drag was
        // handed on to it (`drop_onto`) from a focused control beside it - the session the drop
        // opens is the one the keyboard's arrival would have opened, and the text goes where
        // that one's caret is: at the end, or over all of it where the field selects all on
        // focus. A stand-in is replaced whole that way too, the session over one being made
        // with everything selected however it came.
        static void _drop_text(_editing_state_t *editing, const drop_t &drop, bool whole, uint32_t offset, float64_t now)
        {
            pyco::text::editor_t *editor = &editing->editor;
            pyco::text::commit_composition(editor, editing->carets);
            _press_released(editing);
            uint32_t end = pyco::text::buffer_length(editor->buffer);
            offset = minimum(offset, end);
            if (!drop.on_focus)
            {
                pyco::text::editor_set_selection(editor, editing->carets, whole ? 0 : offset, whole ? end : offset);
            }
            pyco::text::edit_arguments_t arguments = {};
            arguments.text = {(const char *)drop.data, (uint32_t)drop.size};
            arguments.time = now;
            apply(editor, editing->carets, pyco::text::edit_command_t::paste_text, arguments);
        }

        // ---- the keyboard ------------------------------------------------------------------

        // What the editor is told about the value, decided once and used twice: to make it
        // when focus arrives, and to keep it in step every frame after. The indent is what
        // makes Tab a tab in a text area that asked for one - and its absence is what lets
        // Tab move focus out of every other one.
        static pyco::text::editor_options_t _editor_options(const _editing_options_t &options, size_t capacity)
        {
            pyco::text::editor_options_t live = {};
            live.single_line = !options.multi_line;
            live.read_only = options.read_only;
            live.maximum_length = options.maximum_length ? options.maximum_length : (uint32_t)(capacity - 1);
            live.filter = options.filter;
            live.indentation = options.multi_line && options.tab_indents ? pyco::text::indentation_t{.tabs = true} : pyco::text::indentation_t{};
            return live;
        }

        // A command the editor's options leave nothing to do is not declared, so its chord is
        // never consumed and routes onward: that is how Tab leaves a text area that does not
        // indent, exactly as it leaves a field whose keymap never binds it. Nothing here knows
        // which keys those are - the table does, and the options say what it can act on.
        static bool _acts(pyco::text::edit_command_t command, const pyco::text::editor_options_t &options)
        {
            if (command == pyco::text::edit_command_t::indent || command == pyco::text::edit_command_t::outdent)
            {
                return options.indentation.tabs || options.indentation.width != 0;
            }
            if (command == pyco::text::edit_command_t::toggle_comment)
            {
                return options.comment.length != 0;
            }
            return true;
        }

        // The chords routed here, in order. What the editing core refuses is not the editor's:
        // Enter on a single line is refused by insert_newline and is the field's commit, and
        // anything else that did nothing goes back to the caller - Backspace at the start of an
        // empty entry is how a tag input takes its last chip back.
        static void _keys(builder_t builder, _editing_state_t *editing, const item_t &item, const pyco::text::keymap_t &keymap, const pyco::text::edit_arguments_t &motion,
                          const _editing_options_t &options, _editing_result_t *result)
        {
            pyco::text::editor_t *editor = &editing->editor;
            for (uint32_t index = 0; index < item.key_count; index++)
            {
                const key_event_t &event = item.keys[index];
                bool reserved = false;
                for (uint32_t slot = 0; slot < options.reserved_count && !reserved; slot++)
                {
                    reserved = options.reserved[slot].key == event.key && options.reserved[slot].modifiers == event.modifiers;
                }
                if (reserved)
                {
                    // The caller's, however the keymap binds it: it is declared so that the
                    // core routes it here and nowhere else, and handed straight back.
                    if (result->unhandled_count < PYCO_COUNT_OF(result->unhandled))
                    {
                        result->unhandled[result->unhandled_count++] = event;
                    }
                    continue;
                }
                if (event.key == application::key_t::escape && event.modifiers == 0)
                {
                    pyco::text::editor_revert_to(editor, editing->carets, editing->undo_mark);
                    result->cancelled = true;
                    continue;
                }
                pyco::text::edit_command_t command = pyco::text::edit_command_t::none;
                for (uint32_t extra = 0; extra < options.extra_count; extra++)
                {
                    if (options.extra_bindings[extra].key == event.key && options.extra_bindings[extra].modifiers == event.modifiers)
                    {
                        command = options.extra_bindings[extra].command; // the host's, before the platform's
                        break;
                    }
                }
                // A multi-line field's submit, the chord every message box answers: before the keymap, so a binding
                // the platform's table may grow never turns it into text, and after the host's own, which win.
                bool enter = event.key == application::key_t::enter || event.key == application::key_t::keypad_enter;
                if (command == pyco::text::edit_command_t::none && options.multi_line && options.submits && enter && event.modifiers == application::MODIFIER_COMMAND)
                {
                    result->submitted = true;
                    continue;
                }
                if (command == pyco::text::edit_command_t::none)
                {
                    command = pyco::text::lookup(keymap, event.key, event.modifiers);
                }
                pyco::text::edit_arguments_t arguments = motion; // the view's lines and its page, for the motion commands
                arguments.time = time(builder);
                if (command != pyco::text::edit_command_t::none && apply(editor, editing->carets, command, arguments))
                {
                    continue;
                }
                // Enter is a newline in a text area and a commit in a field, which is the same
                // rule read twice: the editor refuses insert_newline on one line, and what the
                // editor refused is the field's.
                if (!options.multi_line && enter && event.modifiers == 0)
                {
                    result->committed = true;
                    continue;
                }
                if (result->unhandled_count < PYCO_COUNT_OF(result->unhandled))
                {
                    result->unhandled[result->unhandled_count++] = event;
                }
            }
        }

        // SDL counts the IME's caret in characters and the editing core takes bytes; -1 is
        // "the IME does not say", which is the end of the preedit.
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

        // Typed text first, then the preedit: an IME delivers the commit as typed text and the
        // empty preedit that ends it in the same frame, and the commit belongs before the
        // preedit that replaces it.
        static void _typing(builder_t builder, _editing_state_t *editing, const item_t &item, const _editing_options_t &options)
        {
            pyco::text::editor_t *editor = &editing->editor;
            if (item.typed && item.typed[0] && !options.read_only)
            {
                pyco::text::clear_composition(editor, editing->carets); // the typed text *is* what the IME committed
                pyco::text::edit_arguments_t arguments = {};
                arguments.text = string(item.typed);
                arguments.time = time(builder);
                apply(editor, editing->carets, pyco::text::edit_command_t::insert_text, arguments);
            }
            if (item.editing && !options.read_only)
            {
                string_t preedit = string(item.editing);
                if (preedit.length)
                {
                    pyco::text::set_composition(editor, editing->carets, preedit, _preedit_caret(preedit, item.editing_start));
                }
                else
                {
                    pyco::text::clear_composition(editor, editing->carets);
                }
            }
        }

        // ---- drawing -----------------------------------------------------------------------

        static void _fill(render_buffer_t buffer, rectangle_t rectangle, color_t color)
        {
            style_t style = {};
            style.fill = solid(color);
            add_rect(buffer, rectangle, style);
        }

        static void _draw_paragraph(render_buffer_t buffer, const pyco::text::paragraph_t &paragraph, const _editing_frame_t &frame, float32_t scroll, const paint_t &paint)
        {
            add_text(buffer, paragraph, {-scroll / frame.scale, _line_top(paragraph, frame) / frame.scale}, paint);
        }

        // The placeholder is a paragraph of its own rather than a text element beside the
        // value: it must sit exactly where the first glyph of the value will.
        static void _draw_placeholder(render_buffer_t buffer, const char *placeholder, const _editing_frame_t &frame)
        {
            if (!placeholder || !placeholder[0])
            {
                return;
            }
            pyco::text::layout_options_t layout = {};
            pyco::text::paragraph_t paragraph = pyco::text::layout(frame.text, frame.style, string(placeholder), layout, allocator_temporary());
            _draw_paragraph(buffer, paragraph, frame, 0.0f, frame.placeholder);
        }

        // An idle element: the caller's value, or the placeholder under it. Laid out here and
        // not through a text leaf so that focusing the element moves nothing.
        static void _draw_idle(builder_t builder, const item_t &item, const char *text, const _editing_options_t &options, const _editing_frame_t &frame)
        {
            render_buffer_t buffer = element_render(builder, item.element);
            if (options.idle_text || !text[0])
            {
                // Something stands in for the value while the element is idle: a multi-selection
                // whose values differ has none to show. Drawn in place of it rather than by
                // leaving the element out, which would change the field's shape, its id and its
                // place in the keyboard order from frame to frame. And an empty value shows its
                // placeholder. Either way a text drag held over it would put its text at the
                // start - of nothing, or of a value it replaces whole.
                _draw_placeholder(buffer, options.idle_text ? options.idle_text : options.placeholder, frame);
                if (item.drag_over)
                {
                    _draw_caret(buffer, 0.0f, 0.0f, frame.line_pixels, frame);
                }
                return;
            }
            string_t value = string(text);
            if (frame.password)
            {
                uint32_t graphemes = _graphemes_before(value, value.length);
                char *bullets = (char *)allocate(allocator_temporary(), (size_t)graphemes * BULLET_BYTES + 1);
                for (uint32_t index = 0; index < graphemes; index++)
                {
                    memcpy(bullets + (size_t)index * BULLET_BYTES, BULLET, BULLET_BYTES);
                }
                value = {bullets, graphemes * BULLET_BYTES};
            }
            pyco::text::layout_options_t layout = {};
            pyco::text::paragraph_t paragraph = pyco::text::layout(frame.text, frame.style, value, layout, allocator_temporary());
            _draw_paragraph(buffer, paragraph, frame, 0.0f, frame.value);
            if (item.drag_over)
            {
                // Where a text drag held here would put its text: the byte under the pointer in
                // the very paragraph that is drawn, which is the one the drop will hit - an idle
                // element and an editing one lay the value out alike, so focusing moves nothing.
                float32_t top = _line_top(paragraph, frame);
                rectangle_t caret = pyco::text::caret_rectangle(paragraph, pyco::text::offset_at(paragraph, value, {item.pointer.x, item.pointer.y - top}));
                _draw_caret(buffer, caret.x, top + caret.y, caret.height, frame);
            }
        }

        // The focused element: the selection behind the glyphs, the glyphs, the preedit's rule
        // under them, and the caret over everything - the element's own, or the mark of where a
        // text drag held over it would put its text.
        static void _draw_editing(builder_t builder, _editing_state_t *editing, const item_t &item, const _editing_options_t &options, const _display_t &display, const _editing_frame_t &frame,
                                  const _drop_caret_t &drop)
        {
            render_buffer_t buffer = element_render(builder, item.element);
            const pyco::text::editor_t &editor = editing->editor;
            if (!display.valid)
            {
                return;
            }
            pyco::text::composition_t composition = pyco::text::editor_composition(editor, editing->carets);
            bool empty = pyco::text::buffer_length(editor.buffer) == 0 && !composition.active;
            if (empty)
            {
                _draw_placeholder(buffer, options.placeholder, frame);
            }
            const pyco::text::paragraph_t &paragraph = display.paragraph;
            float32_t top = _line_top(paragraph, frame);
            float32_t scale = frame.scale;
            float32_t scrolled = editing->scroll * scale; // the points it is kept in, as this frame's pixels
            // The element holds the keyboard wherever it has an editor to draw a selection from; what
            // is left to ask is its window.
            color_t selection = _selection_color(builder, true);

            for (uint32_t index = 0; index < pyco::text::editor_caret_count(editor, editing->carets); index++)
            {
                pyco::text::caret_t caret = pyco::text::editor_caret(editor, editing->carets, index);
                if (caret.anchor == caret.head)
                {
                    continue;
                }
                rectangle_t from = pyco::text::caret_rectangle(paragraph, _display_offset(display, *editing, minimum(caret.anchor, caret.head)));
                rectangle_t to = pyco::text::caret_rectangle(paragraph, _display_offset(display, *editing, maximum(caret.anchor, caret.head)));
                _fill(buffer, {(from.x - scrolled) / scale, (top + from.y) / scale, (to.x - from.x) / scale, from.height / scale}, selection);
            }
            if (!empty)
            {
                _draw_paragraph(buffer, paragraph, frame, scrolled, frame.value);
            }
            if (composition.active && !display.password)
            {
                rectangle_t from = pyco::text::caret_rectangle(paragraph, composition.offset);
                rectangle_t to = pyco::text::caret_rectangle(paragraph, composition.offset + composition.text.length);
                float32_t baseline = (top + from.y + from.height) / scale;
                _fill(buffer, {(from.x - scrolled) / scale, baseline - UNDERLINE_WIDTH, (to.x - from.x) / scale, UNDERLINE_WIDTH}, frame.tokens->text_muted);
            }
            if (drop.shown)
            {
                // the mark a held text drag draws in place of the caret: steady, so it asks for nothing
                rectangle_t caret = pyco::text::caret_rectangle(paragraph, drop.whole ? 0 : _display_offset(display, *editing, drop.offset));
                _draw_caret(buffer, caret.x - scrolled, top + caret.y, caret.height, frame);
            }
            else if (!options.read_only && _caret_drawn(builder, editing->blink_at, options.source))
            {
                rectangle_t caret = pyco::text::caret_rectangle(paragraph, _caret_offset(display, *editing));
                _draw_caret(buffer, caret.x - scrolled, top + caret.y, caret.height, frame);
            }
        }

        // ---- the multi-line half -----------------------------------------------------------
        //
        // A text area is a scroll container that takes the keyboard, with one child sized to
        // the whole content and the lines drawn into *that*. So the core owns the scrolling -
        // the wheel, the thumbs, the clip, the offset's lifetime - and none of the arithmetic
        // below carries an offset: a line is drawn where the line is. The one thing left here
        // is putting the caret back in view, which is set_scroll_offset.
        //
        // The editing core lays vertical motion over the *view's* lines, so it is given the
        // same paragraphs the drawing uses: one per logical line, from the line cache, which
        // lays a line out only when its text or its width has changed. Walking every logical
        // line each frame is therefore a lookup per line - and the content a text area holds
        // is the caller's array, which is what bounds that walk.

        // How a line of the element is laid out: unwrapped, or wrapped at the width the frame
        // says - **said to be a bound** (`constrained`), since that width is computed from the
        // room the solve left and a room of nothing is still a room: the lines wrap there as
        // they do at one pixel. Read as "0 = they do not wrap", an area squeezed to exactly no
        // room laid its lines out whole and was as short as one line - the sentinel the text
        // module's own `width` had, one level up.
        static pyco::text::layout_options_t _wrapped(const _editing_frame_t &frame)
        {
            pyco::text::layout_options_t options = {};
            if (frame.wraps)
            {
                options.wrap = pyco::text::wrap_t::word;
                options.width = frame.wrap_pixels;
                options.constrained = true;
            }
            return options;
        }

        struct _line_source_t
        {
            _editing_state_t *editing;
            const _editing_frame_t *frame;
        };

        // `text`: what the paragraph was laid out from - the line with its preedit - for a hit test of it.
        static const pyco::text::paragraph_t *_line_of(void *user_data, uint32_t line, string_t *text)
        {
            _line_source_t *source = (_line_source_t *)user_data;
            pyco::text::layout_options_t options = _wrapped(*source->frame);
            pyco::text::span_provider_t spans = {};
            const pyco::text::paragraph_t *paragraph = pyco::text::cached_line(source->editing->lines, source->frame->text, source->editing->editor, source->editing->carets, line, source->frame->style, options, spans);
            *text = paragraph ? pyco::text::cached_paragraph_text(*source->editing->lines, paragraph) : string_t{};
            return paragraph;
        }

        // Where every logical line sits in the content, in pixels from its top: `top` has one
        // entry per line and one past them, which is the content's height.
        struct _lines_t
        {
            const float32_t *top;
            uint32_t count;
            float32_t width; // the widest line: what a text area that does not wrap scrolls across
        };

        // **The tops' room is asked**: a line count is what was pasted, any number of them. Refused, the
        // frame lays the content out not at all - said, `*lines` empty - and its caller draws the area without its text and
        // asks for another frame, never placing a pointer or a drop over lines it does not have.
        static bool _measure_lines(_line_source_t *source, _lines_t *lines)
        {
            *lines = {};
            uint32_t count = pyco::text::buffer_line_count(source->editing->editor.buffer);
            float32_t *top = (float32_t *)allocate(allocator_temporary(), sizeof(float32_t) * ((size_t)count + 1));
            if (!top)
            {
                set_error("ui: the room for a text area's %u line(s) was refused: not laid out this frame", count);
                return false;
            }
            float32_t y = 0.0f;
            float32_t width = 0.0f;
            for (uint32_t line = 0; line < count; line++)
            {
                top[line] = y;
                string_t laid_out = {};
                const pyco::text::paragraph_t *paragraph = _line_of(source, line, &laid_out);
                y += paragraph ? paragraph->size.y : source->frame->line_pixels;
                width = maximum(width, paragraph ? paragraph->size.x : 0.0f);
            }
            top[count] = y;
            *lines = {top, count, width};
            return true;
        }

        // The logical line a content y is on, clamped to the ends: a point above the first
        // line answers with the first and one below the last with the last, which is what
        // makes a selection dragged out of the element keep going.
        static uint32_t _line_at(const _lines_t &lines, float32_t y)
        {
            uint32_t low = 0;
            uint32_t high = lines.count;
            while (low + 1 < high)
            {
                uint32_t middle = (low + high) / 2;
                if (lines.top[middle] <= y)
                {
                    low = middle;
                }
                else
                {
                    high = middle;
                }
            }
            return low;
        }

        // Where the preedit sits on one line, when it is on that line at all. The line cache
        // lays out `editor_line_text`, which splices the preedit in, so that line's drawn
        // offsets and its buffer offsets differ by exactly this much past it.
        struct _line_preedit_t
        {
            uint32_t at, length; // bytes into the line
        };

        static _line_preedit_t _preedit_on(const _editing_state_t &editing, uint32_t line, uint32_t begin)
        {
            pyco::text::composition_t composition = pyco::text::editor_composition(editing.editor, editing.carets);
            if (!composition.active || pyco::text::buffer_line_of(editing.editor.buffer, composition.offset) != line)
            {
                return {};
            }
            return {composition.offset - begin, composition.text.length};
        }

        static uint32_t _to_drawn(const _line_preedit_t &preedit, uint32_t local) { return preedit.length && local > preedit.at ? local + preedit.length : local; }

        static uint32_t _to_local(const _line_preedit_t &preedit, uint32_t drawn)
        {
            if (!preedit.length || drawn <= preedit.at)
            {
                return drawn;
            }
            return drawn >= preedit.at + preedit.length ? drawn - preedit.length : preedit.at;
        }

        // A point in the content to a byte of the buffer, and a byte of the buffer to where
        // its caret is drawn in the content. Both go through the line it is on, whose
        // paragraph the cache has already laid out for the drawing.
        static uint32_t _content_offset_at(_line_source_t *source, const _lines_t &lines, vector2_t content)
        {
            const pyco::text::editor_t &editor = source->editing->editor;
            uint32_t line = _line_at(lines, content.y);
            uint32_t begin = pyco::text::buffer_line_offset(editor.buffer, line);
            string_t text = {};
            const pyco::text::paragraph_t *paragraph = _line_of(source, line, &text);
            if (!paragraph)
            {
                return begin;
            }
            uint32_t drawn = pyco::text::offset_at(*paragraph, text, {content.x, content.y - lines.top[line]});
            return begin + _to_local(_preedit_on(*source->editing, line, begin), drawn);
        }

        static rectangle_t _content_caret(_line_source_t *source, const _lines_t &lines, uint32_t offset)
        {
            const pyco::text::editor_t &editor = source->editing->editor;
            uint32_t line = minimum(pyco::text::buffer_line_of(editor.buffer, offset), lines.count - 1);
            uint32_t begin = pyco::text::buffer_line_offset(editor.buffer, line);
            _line_preedit_t preedit = _preedit_on(*source->editing, line, begin);
            // While an IME is composing, the caret is the IME's, inside the preedit - which is
            // drawn and is not in the buffer, so it is placed in drawn offsets from the start.
            uint32_t ime_caret = pyco::text::editor_composition(editor, source->editing->carets).caret;
            uint32_t drawn = preedit.length ? preedit.at + minimum(ime_caret, preedit.length) : _to_drawn(preedit, offset - begin);
            string_t laid_out = {};
            const pyco::text::paragraph_t *paragraph = _line_of(source, line, &laid_out);
            rectangle_t caret = {0.0f, 0.0f, CARET_WIDTH * source->frame->scale, source->frame->line_pixels};
            if (paragraph)
            {
                caret = pyco::text::caret_rectangle(*paragraph, drawn);
            }
            caret.y += lines.top[line];
            return caret;
        }

        // A byte range of one drawn line, as it is drawn: a band per visual line it spans,
        // filled for a selection and ruled along its bottom for a preedit. A selection that
        // runs past the end of a hard-broken line shows the break itself as a short block,
        // which is what says the newline is selected too - a blank line inside a selection is
        // otherwise indistinguishable from one outside it. The break is the paragraph's own
        // where the paragraph holds it, and the caller's (`ends_at_break`) where it does not:
        // a code view lays every line out separately, so its paragraphs contain no newline at
        // all and only the row knows whether one follows.
        uint32_t _text_bands(const pyco::text::paragraph_t &paragraph, uint32_t from, uint32_t to, float32_t top, float32_t scale, bool underline, bool ends_at_break, rectangle_t *out)
        {
            uint32_t count = 0;
            for (uint32_t visual = 0; visual < paragraph.line_count; visual++)
            {
                const pyco::text::line_t &line = paragraph.lines[visual];
                uint32_t begin = clamp(from, line.byte_begin, line.byte_end);
                uint32_t end = clamp(to, line.byte_begin, line.byte_end);
                if (end < begin)
                {
                    continue;
                }
                float32_t left = pyco::text::caret_rectangle(paragraph, begin).x;
                float32_t width = pyco::text::caret_rectangle(paragraph, end).x - left;
                bool broken = line.hard_break || (ends_at_break && visual + 1 == paragraph.line_count);
                if (!underline && to > line.byte_end && broken)
                {
                    width += SELECTION_BREAK_WIDTH * scale;
                }
                if (!(width > 0.0f))
                {
                    continue;
                }
                float32_t height = line.ascent + line.descent;
                out[count++] = underline ? rectangle_t{left / scale, (top + line.top + height) / scale - UNDERLINE_WIDTH, width / scale, UNDERLINE_WIDTH}
                                         : rectangle_t{left / scale, (top + line.top) / scale, width / scale, height / scale};
            }
            return count;
        }

        void _draw_text_bands(render_buffer_t buffer, const pyco::text::paragraph_t &paragraph, uint32_t from, uint32_t to, float32_t top, float32_t scale, color_t color, bool underline,
                              bool ends_at_break)
        {
            rectangle_t *bands = allocate_array<rectangle_t>(allocator_temporary(), (size_t)paragraph.line_count + 1);
            if (!bands)
            {
                // a band each visual line, and a pasted line wraps into any number: refused, none drawn
                // this frame and said, nothing else of the frame changed
                set_error("ui: the room for a paragraph's %u band(s) was refused: not drawn this frame", paragraph.line_count);
                return;
            }
            uint32_t count = _text_bands(paragraph, from, to, top, scale, underline, ends_at_break, bands);
            for (uint32_t band = 0; band < count; band++)
            {
                _fill(buffer, bands[band], color);
            }
        }

        // The content child: the whole of what the value takes, which is what the core scrolls
        // the viewport over. Wrapped, it grows to the container's content box - so there is
        // never anything to scroll sideways and the width the lines wrapped at is the width
        // they are drawn in.
        static element_t _declare_content(builder_t builder, const _editing_frame_t &frame, vector2_t size, source_t source)
        {
            box_t content = {};
            content.id = "content";
            content.width = frame.wrap ? grow() : fixed(size.x / frame.scale);
            content.height = fixed(size.y / frame.scale);
            content.source = source;
            return box(builder, content, source);
        }

        // The tracks of a scroll container are drawn over the far edges of its content, so
        // what a thumb would cover is the element's own to keep clear of: a wrapped line
        // breaks before the vertical one, and the content is grown past the horizontal one so
        // that the last row can be scrolled clear of it. Which thumbs are there is last
        // frame's answer, like every other geometry question here.
        static _bars_t _bars(builder_t builder, const element_result_t &solved, float32_t scale)
        {
            float32_t bar = scrollbar_width(builder) * scale;
            _bars_t bars = {};
            bars.vertical = scroll_track_shows(solved.content_extent.y, solved.viewport.y) ? bar : 0.0f; // the solver's own rule
            bars.horizontal = scroll_track_shows(solved.content_extent.x, solved.viewport.x) ? bar : 0.0f;
            return bars;
        }

        // Where the content is drawn from, clamped to what there is to scroll: the store's
        // offset is a frame ahead of the solve's clamp, so a value that just shrank would
        // otherwise draw a frame from past its own end.
        static float32_t _content_offset(builder_t builder, uint64_t id, float32_t content_height, const rectangle_t &viewport, float32_t scale)
        {
            return clamp((float32_t)scroll_offset(builder, id).y * scale, 0.0f, maximum(0.0f, content_height - viewport.height));
        }

        // The strip a horizontal thumb takes is not the value's: the lines stop at it exactly
        // as they stop at the element's own edge. The clip is in the content's space, so it
        // travels with the scroll; without it the row the strip was added for is drawn under
        // the thumb instead of below the last one.
        static bool _clip_above_bar(render_buffer_t buffer, const _editing_frame_t &frame, const rectangle_t &viewport, float32_t offset_y, float32_t width)
        {
            if (!(frame.bars.horizontal > 0.0f) || !(viewport.height > 0.0f))
            {
                return false;
            }
            clip_push(buffer, {0.0f, 0.0f, width / frame.scale, (offset_y + viewport.height - frame.bars.horizontal) / frame.scale});
            return true;
        }

        // An idle text area: the caller's value, laid out in one paragraph exactly as the
        // element lays its lines out, so that focusing it moves nothing. There is no editor
        // and no line cache here - an unfocused area costs one layout and the offset the core
        // is already keeping for it, which is why it can still be scrolled and wheeled.
        static void _draw_idle_lines(builder_t builder, const item_t &item, const char *text, const _editing_options_t &options, const _editing_frame_t &frame, const rectangle_t &viewport)
        {
            uint64_t id = item.id;
            const char *value = options.idle_text ? options.idle_text : text;
            bool placeholder = !value[0] && options.placeholder && options.placeholder[0];
            if (placeholder)
            {
                value = options.placeholder;
            }
            pyco::text::layout_options_t layout = _wrapped(frame);
            pyco::text::paragraph_t paragraph = pyco::text::layout(frame.text, frame.style, string(value), layout, allocator_temporary());
            vector2_t size = {paragraph.size.x + frame.bars.vertical, paragraph.size.y + frame.bars.horizontal};
            element_t content = _declare_content(builder, frame, size, options.source);
            render_buffer_t buffer = element_render(builder, content);
            bool clipped = _clip_above_bar(buffer, frame, viewport, _content_offset(builder, id, size.y, viewport, frame.scale), size.x);
            add_text(buffer, paragraph, {0.0f, 0.0f}, placeholder || options.idle_text ? frame.placeholder : frame.value);
            if (item.drag_over)
            {
                // Where a text drag held here would put its text. The item is the container, so
                // its pointer is in the viewport and the offset the core has the content at is
                // what stands between the two - as for a press. Over a stand-in or a placeholder
                // that is the start: there is no value under the pointer to be between bytes of.
                rectangle_t caret = {0.0f, 0.0f, 0.0f, frame.line_pixels};
                if (!placeholder && !options.idle_text)
                {
                    scroll_offset_t at = scroll_offset(builder, id);
                    caret = pyco::text::caret_rectangle(paragraph, pyco::text::offset_at(paragraph, string(value), {item.pointer.x + (float32_t)at.x * frame.scale, item.pointer.y + (float32_t)at.y * frame.scale}));
                }
                _draw_caret(buffer, caret.x, caret.y, caret.height, frame);
            }
            if (clipped)
            {
                clip_pop(buffer);
            }
        }

        // The focused text area: the visible lines and nothing else - the selection behind
        // the glyphs, the glyphs, the preedit's rule under them, the caret over everything.
        static void _draw_lines(builder_t builder, _line_source_t *source, const _lines_t &lines, const _editing_options_t &options, const rectangle_t &viewport, float32_t offset_y,
                                const _drop_caret_t &drop)
        {
            const _editing_frame_t &frame = *source->frame;
            const pyco::text::editor_t &editor = source->editing->editor;
            float32_t scale = frame.scale;
            vector2_t size = {lines.width + frame.bars.vertical, lines.top[lines.count] + frame.bars.horizontal};
            element_t element = _declare_content(builder, frame, size, options.source);
            render_buffer_t buffer = element_render(builder, element);
            bool clipped = _clip_above_bar(buffer, frame, viewport, offset_y, size.x);
            pyco::text::caret_set_t carets = source->editing->carets;
            if (pyco::text::buffer_length(editor.buffer) == 0 && !pyco::text::editor_composition(editor, carets).active && options.placeholder && options.placeholder[0])
            {
                pyco::text::layout_options_t layout = _wrapped(frame);
                pyco::text::paragraph_t paragraph = pyco::text::layout(frame.text, frame.style, string(options.placeholder), layout, allocator_temporary());
                add_text(buffer, paragraph, {0.0f, 0.0f}, frame.placeholder);
            }
            float32_t bottom = offset_y + (viewport.height > 0.0f ? viewport.height : lines.top[lines.count]);
            bool blink = !drop.shown && !options.read_only && _caret_drawn(builder, source->editing->blink_at, options.source); // the drop's mark in its place is steady and asks for nothing
            color_t selection = _selection_color(builder, true);                                                                // the focused text area: the element holds the keyboard, and its window is what is asked
            for (uint32_t line = _line_at(lines, offset_y); line < lines.count && lines.top[line] < bottom; line++)
            {
                string_t laid_out = {};
                const pyco::text::paragraph_t *paragraph = _line_of(source, line, &laid_out);
                if (!paragraph)
                {
                    continue;
                }
                uint32_t begin = pyco::text::buffer_line_offset(editor.buffer, line);
                _line_preedit_t preedit = _preedit_on(*source->editing, line, begin);
                float32_t top = lines.top[line];
                for (uint32_t index = 0; index < pyco::text::editor_caret_count(editor, carets); index++)
                {
                    pyco::text::caret_t caret = pyco::text::editor_caret(editor, carets, index);
                    uint32_t from = minimum(caret.anchor, caret.head);
                    uint32_t to = maximum(caret.anchor, caret.head);
                    if (from == to || to <= begin)
                    {
                        continue;
                    }
                    _draw_text_bands(buffer, *paragraph, from > begin ? _to_drawn(preedit, from - begin) : 0, _to_drawn(preedit, to - begin), top, scale, selection, false);
                }
                add_text(buffer, *paragraph, {0.0f, top / scale}, frame.value);
                if (preedit.length)
                {
                    _draw_text_bands(buffer, *paragraph, preedit.at, preedit.at + preedit.length, top, scale, frame.tokens->text_muted, true);
                }
            }
            if (drop.shown || blink)
            {
                // the element's own caret, or - in its place - where a text drag held over it would put its text
                rectangle_t caret = _content_caret(source, lines, drop.shown ? (drop.whole ? 0 : drop.offset) : pyco::text::editor_caret(editor, carets, 0).head);
                _draw_caret(buffer, caret.x, caret.y, caret.height, frame);
            }
            if (clipped)
            {
                clip_pop(buffer);
            }
        }

        // A press places the caret, a press that moves drags a selection out, a double click
        // takes the word - the same gestures as one line, in the content's space: the item is
        // the container, so its pointer is in the viewport and the offset is what stands
        // between the two.
        static void _pointer_lines(_line_source_t *source, const item_t &item, const _lines_t &lines, vector2_t offset)
        {
            _editing_state_t *editing = source->editing;
            pyco::text::editor_t *editor = &editing->editor;
            vector2_t content = {item.pointer.x + offset.x, item.pointer.y + offset.y};
            if (item.pressed)
            {
                _press_at(editing, _content_offset_at(source, lines, content));
            }
            else if (editing->dragging && item.held)
            {
                _press_held(editing, _content_offset_at(source, lines, content));
            }
            if (item.released)
            {
                _press_released(editing);
            }
            if (item.double_clicked)
            {
                apply(editor, editing->carets, pyco::text::edit_command_t::select_word);
            }
        }

        // The caret back into view, in the frame it moved in. Only then: the wheel and the
        // thumbs are the person's, and an area that scrolled itself back every frame could
        // not be read past its caret.
        static void _reveal_caret(builder_t builder, uint64_t container, const rectangle_t &caret, const rectangle_t &viewport, float32_t scale)
        {
            if (!(viewport.width > 0.0f) || !(viewport.height > 0.0f) || !(scale > 0.0f))
            {
                return; // the element has not been solved yet: there is no window to reveal into
            }
            float32_t margin = SCROLL_MARGIN * scale;
            scroll_offset_t offset = scroll_offset(builder, container);
            float64_t x = offset.x * (float64_t)scale;
            float64_t y = offset.y * (float64_t)scale;
            x = minimum(x, (float64_t)(caret.x - margin));
            x = maximum(x, (float64_t)(caret.x + caret.width + margin - viewport.width));
            y = minimum(y, (float64_t)caret.y);
            y = maximum(y, (float64_t)(caret.y + caret.height - viewport.height));
            set_scroll_offset(builder, container, {maximum(x, 0.0) / (float64_t)scale, maximum(y, 0.0) / (float64_t)scale});
        }

        // ---- the element -------------------------------------------------------------------

        _editing_result_t _editing(builder_t builder, const char *name, uint64_t key, char *text, size_t capacity, const _editing_options_t &options)
        {
            _editing_result_t result = {};
            if (!text || capacity < MINIMUM_VALUE_CAPACITY)
            {
                set_error("ui: an editing element needs a byte array and room for a byte and its terminator");
                return result;
            }
            context_t owner = context(builder);
            state_kind_t kind = _editing_kind(owner);
            _editing_frame_t frame = _resolve_frame(builder, options);

            box_t value = {};
            value.id = name;
            value.key = key;
            value.width = _extent_unset(options.width) ? grow() : options.width;
            value.height = _extent_unset(options.height) ? fixed(frame.scale > 0.0f ? frame.line_pixels / frame.scale : frame.line_pixels) : options.height;
            value.source = options.source;
            if (frame.multi_line)
            {
                // The core does the scrolling: the content is one child of this container and
                // the thumbs are the core's. Wrapped there is nothing to scroll sideways, and
                // a track that can never move is still a track - so it says so.
                value.overflow = frame.wrap ? overflow_t::scroll_y : overflow_t::scroll;
                value.scrollbars = true;
            }
            else
            {
                value.overflow = overflow_t::clip; // the core clips what is drawn here to this rectangle
            }

            item_t before = interaction(builder, value);
            const _editing_state_t *snapshot = (const _editing_state_t *)state(builder, before.id, kind);

            // What the solve made of the element last frame: the window a caret is revealed
            // into, and the width its lines wrapped at - which is the content child's, since
            // that child grows to exactly the room inside the scrollbar.
            rectangle_t viewport = {};
            if (frame.multi_line)
            {
                element_result_t solved = element_result(builder, before.id);
                float32_t now = frame.scale / solved.scale; // last frame's pixels in this frame's, which the lines are laid out at: 1 while no zoom moves
                viewport = {0.0f, 0.0f, solved.viewport.x * now, solved.viewport.y * now};
                frame.bars = _bars(builder, solved, frame.scale);
                frame.wraps = frame.wrap && solved.present;
                frame.wrap_pixels = frame.wraps ? maximum(0.0f, viewport.width - frame.bars.vertical) : 0.0f;
            }

            // The paints, from the state the resolve gave it - which folds a scope that forces
            // `disabled`, not only one that sets it - and from the scope's own text paint,
            // which is how a field's frame dims everything inside it at once.
            scope_t inherited = scope(builder);
            bool dimmed = before.state == control_state_t::disabled;
            frame.value = dimmed ? solid(frame.tokens->text_disabled)
                                 : (inherited.text.kind != paint_kind_t::unset ? inherited.text : solid(frame.tokens->text));
            frame.placeholder = dimmed ? solid(frame.tokens->text_disabled) : solid(frame.tokens->text_muted);

            // The chords: the editing core's table, and Escape - which nothing binds, and which
            // is the field's own revert. Escape is declared only while there is something to
            // revert, so an unedited field inside a dialog lets it through to the dialog. All
            // of them are the element's `focus_keys`, declared every frame: routed to it only
            // while it has the keyboard, and there in the frame the keyboard arrives in, which
            // is routed by this frame's declarations.
            pyco::text::keymap_t keymap = pyco::text::default_keymap(options.multi_line);
            pyco::text::editor_options_t live = _editor_options(options, capacity);
            chord_t chords[MAXIMUM_EDIT_CHORDS];
            uint32_t chord_count = 0;
            for (uint32_t binding = 0; binding < keymap.count && chord_count < MAXIMUM_EDIT_CHORDS - 1; binding++)
            {
                if (!_acts(keymap.bindings[binding].command, live))
                {
                    continue;
                }
                chords[chord_count++] = {keymap.bindings[binding].key, keymap.bindings[binding].modifiers};
            }
            if (snapshot && _edited(*snapshot))
            {
                chords[chord_count++] = {application::key_t::escape, 0};
            }
            // A text area's submit: declared, or it would never arrive. The keymap binds Enter with no modifier alone, so
            // these are no second declaration; a host's reserved or extra chord below finds them already there.
            if (options.multi_line && options.submits && chord_count + 2 <= MAXIMUM_EDIT_CHORDS)
            {
                chords[chord_count++] = {application::key_t::enter, application::MODIFIER_COMMAND};
                chords[chord_count++] = {application::key_t::keypad_enter, application::MODIFIER_COMMAND};
            }
            // The host's extra bindings are declared for the same reason the reserved ones are:
            // the core routes a chord only to an element that asked for it, so a binding nothing
            // declares is a binding that never arrives. `_acts` is asked of these too, so a host
            // cannot bind an editing command into a read-only element by the back door.
            for (uint32_t extra = 0; extra < options.extra_count && chord_count < MAXIMUM_EDIT_CHORDS; extra++)
            {
                if (!_acts(options.extra_bindings[extra].command, live))
                {
                    continue;
                }
                bool already = false;
                for (uint32_t index = 0; index < chord_count && !already; index++)
                {
                    already = chords[index].key == options.extra_bindings[extra].key &&
                              chords[index].modifiers == options.extra_bindings[extra].modifiers;
                }
                if (!already)
                {
                    chords[chord_count++] = {options.extra_bindings[extra].key, options.extra_bindings[extra].modifiers};
                }
            }
            // The caller's reserved chords are declared too, whether or not the keymap already
            // binds them: an undeclared one would route past the element - to spatial
            // navigation, or to whatever ancestor declares it - instead of coming back in
            // `unhandled`. Declared once: the resolve routes a press to every declaration it
            // finds, so a chord listed twice arrives twice and a combo field's list would step
            // two rows per arrow.
            for (uint32_t slot = 0; slot < options.reserved_count && chord_count < MAXIMUM_EDIT_CHORDS; slot++)
            {
                bool already = false;
                for (uint32_t index = 0; index < chord_count && !already; index++)
                {
                    already = chords[index].key == options.reserved[slot].key && chords[index].modifiers == options.reserved[slot].modifiers;
                }
                if (!already)
                {
                    chords[chord_count++] = options.reserved[slot];
                }
            }

            // **The chords left alone** (`passed`): taken out of the declaration whatever put them in, so they route on to
            // the ancestors as any chord the focused control does not declare. Nothing in `_keys` asks: an undeclared
            // chord never arrives here.
            uint32_t passed_count = minimum(options.passed_count, EDIT_PASSED_CHORDS);
            if (options.passed_count > EDIT_PASSED_CHORDS)
            {
                char words[128];
                snprintf(words, sizeof(words), "editing: %u passed chords, past EDIT_PASSED_CHORDS (%u): the rest are the field's", options.passed_count, EDIT_PASSED_CHORDS);
                diagnose(builder, diagnostic_kind_t::too_many_passed_chords, words);
            }
            uint32_t kept = 0;
            for (uint32_t index = 0; index < chord_count; index++)
            {
                bool passed = false;
                for (uint32_t slot = 0; slot < passed_count && options.passed && !passed; slot++)
                {
                    passed = options.passed[slot].key == chords[index].key && options.passed[slot].modifiers == chords[index].modifiers;
                }
                if (!passed)
                {
                    chords[kept++] = chords[index];
                }
            }
            chord_count = kept;

            item_options_t interactive = {};
            interactive.focusable = true;
            interactive.tab_stop = true;
            interactive.no_activation_keys = true; // Enter and Space are text here, not activation
            interactive.text_input = !options.read_only;
            interactive.cursor = application::cursor_t::text;
            interactive.no_focus_ring = true; // the frame around the value draws the focused look
            interactive.role = options.role != role_t::none ? options.role : role_t::text_field;
            interactive.label = options.label;
            // Dropped text (above). The caret is what says "here": the core's highlight would be
            // a second box inside the frame this element sits in, and the frame - where there is
            // one - takes its focused look for a drag over its value instead.
            drop_target_t takes_text = {TEXT_DROP_FORMATS, PYCO_COUNT_OF(TEXT_DROP_FORMATS), 0};
            if (!options.read_only && !options.no_text_drop)
            {
                interactive.drop_target = &takes_text;
                interactive.no_drop_highlight = true;
            }
            interactive.focus_keys = chords;
            interactive.focus_key_count = chord_count;
            // A text area is opened as a container: its content is a child of it, so that the
            // core scrolls what is drawn rather than the component subtracting an offset.
            result.item = frame.multi_line ? begin_item(builder, value, interactive, options.source) : item(builder, value, interactive, options.source);
            item_t taken = result.item;
            // **Its pointer in this frame's pixels**: the line it places a
            // caret in is laid out at this frame's scale and the pointer is last frame's pixels,
            // which part while a zoom moves. Taken once here, so every press, drag and drop below
            // reads one number; 1 while no zoom moves.
            float32_t now = frame.scale / taken.scale;
            taken.pointer = {taken.pointer.x * now, taken.pointer.y * now};
            bool disabled = taken.state == control_state_t::disabled;
            result.activated = taken.focus_gained;
            result.deactivated = taken.focus_lost;

            // **A drop opens the session in its own frame**, whether or not the element has the
            // keyboard: the drag's bytes are this frame's and no later one's, so the paste is now.
            // The keyboard is asked for below and arrives with the next frame, which finds the
            // session it would have opened; if it does not arrive, the session ends as any does.
            bool dropped = taken.dropped && !disabled;
            _editing_state_t *editing = nullptr;
            if ((taken.focused || dropped) && !disabled)
            {
                editing = (_editing_state_t *)write_state(builder, taken.id, kind);
            }
            else if (snapshot)
            {
                // Focus has gone. The value was written back on every change already, so there
                // is nothing to commit but the news of it, and the editor is handed back.
                result.committed = _edited(*snapshot);
                release_state(builder, taken.id, kind);
            }
            if (!editing)
            {
                if (frame.multi_line)
                {
                    _draw_idle_lines(builder, taken, text, options, frame, viewport);
                    end_box(builder);
                }
                else
                {
                    _draw_idle(builder, taken, text, options, frame);
                }
                return result;
            }
            // **Made from what the copy holds**: a second declaration of the id in this frame is handed the
            // first's copy, editor and all, where the snapshot - last frame's - still says nothing was there.
            if (!editing->made)
            {
                // Focus has arrived: a fresh editor over the caller's value.
                editing->made = true;
                pyco::text::editor_init(&editing->editor, allocator(owner), live);
                editing->carets = pyco::text::attach_carets(&editing->editor); // freed with the editor
                editing->lines = allocate_struct<pyco::text::line_cache_t>(allocator(owner));
                pyco::text::line_cache_init(editing->lines, allocator(owner), 0);
                pyco::text::editor_set_text(&editing->editor, string(text));
                editing->undo_mark = pyco::text::editor_undo_mark(editing->editor);
                editing->value_hash = hash_text(text);
                uint32_t end = pyco::text::buffer_length(editing->editor.buffer);
                uint32_t at = options.initial_caret && options.initial_caret < end ? options.initial_caret : end;
                // A stand-in arrives with the whole value selected however the keyboard came: what
                // the person saw was the em dash, and the value behind it is one of the selection's.
                bool select_all = options.select_all_on_focus || options.idle_text;
                pyco::text::editor_set_selection(&editing->editor, editing->carets, select_all ? 0 : at, select_all ? end : at);
                editing->press_selects_all = options.idle_text && taken.pressed;
                editing->blink_at = time(builder);
                editing->caret_version = pyco::text::carets_version(editing->editor, editing->carets);
            }
            // A stand-in was what the person aimed a drop at only if the element was idle until
            // now: one that has the keyboard shows its value, and a drop there is between bytes.
            bool whole = options.idle_text && !snapshot;
            _drop_caret_t drop_caret = {};
            pyco::text::editor_t *editor = &editing->editor;
            // Every frame, not only at creation: read_only, a length cap, a filter and whether
            // Tab indents are the caller's and may change while the element has the keyboard -
            // a form that locks a field mid-edit has to be obeyed at once, not at the next
            // focus. `live` is the same record the chords were decided from, so a command that
            // was not declared is also one the editor could not have carried out.
            pyco::text::editor_set_options(editor, live);

            // The caller changed the value behind the field: take theirs, and let Escape revert
            // to that rather than to what was there when focus arrived. The caret goes to the
            // end, where typing carries on - editor_set_text replaces the carets with one at
            // the start, which would put the next keystroke in front of the value.
            uint64_t caller_hash = hash_text(text);
            if (caller_hash != editing->value_hash)
            {
                pyco::text::editor_set_text(editor, string(text));
                uint32_t end = pyco::text::buffer_length(editor->buffer);
                pyco::text::editor_set_selection(editor, editing->carets, end, end);
                editing->value_hash = caller_hash;
                editing->undo_mark = pyco::text::editor_undo_mark(*editor);
            }
            // From here the text moves by the person's own commands alone - a drop, a key,
            // what is typed. Not from further up: the caller's value taken in, just above, moves
            // the buffer too and is nobody's edit.
            uint64_t text_before = editor->buffer.version;

            pyco::text::line_cache_begin(editing->lines);
            _line_source_t source = {editing, &frame};
            _lines_t lines = {};
            bool laid_out = false; // the lines' tops had this frame
            pyco::text::edit_arguments_t motion = {};
            if (frame.multi_line)
            {
                // The pointer is the container's, so the content's origin is the offset the
                // core has it at - this frame's, the wheel included.
                scroll_offset_t at = scroll_offset(builder, taken.id);
                vector2_t origin = {(float32_t)at.x * frame.scale, (float32_t)at.y * frame.scale};
                laid_out = _measure_lines(&source, &lines);
                if (laid_out)
                {
                    _pointer_lines(&source, taken, lines, origin);
                }
                if (laid_out && (dropped || taken.drag_over))
                {
                    uint32_t under = _content_offset_at(&source, lines, {taken.pointer.x + origin.x, taken.pointer.y + origin.y});
                    drop_caret = {taken.drag_over && !taken.drop.on_focus, whole, under}; // on the focus the element's own caret is the mark
                    if (dropped)
                    {
                        _drop_text(editing, taken.drop, whole, under, time(builder));
                    }
                }
                // Vertical motion walks the view's lines, not the buffer's: a wrapped line is
                // several of them, and a caret run down a ragged column keeps its column in
                // pixels rather than in characters. Both come from the paragraphs the drawing
                // is about to use.
                motion.layout = {_line_of, &source};
                motion.page_lines = maximum(1u, (uint32_t)(viewport.height / frame.line_pixels));
            }
            else
            {
                _display_t pressed = _editor_display(editing, frame);
                _pointer(editing, taken, pressed, frame);
                if ((dropped || taken.drag_over) && pressed.valid)
                {
                    uint32_t under = _offset_at(pressed, *editing, frame, taken.pointer, editing->scroll * frame.scale);
                    drop_caret = {taken.drag_over && !taken.drop.on_focus, whole, under}; // on the focus the element's own caret is the mark
                    if (dropped)
                    {
                        _drop_text(editing, taken.drop, whole, under, time(builder));
                    }
                }
            }
            if (dropped && !taken.focused)
            {
                focus(builder, taken.id, focus_reason_t::pointer); // a drop is the pointer's: `keyboard` would light every keyboard affordance
            }
            _keys(builder, editing, taken, keymap, motion, options, &result);
            _typing(builder, editing, taken, options);

            result.changed = _write_value(*editor, text, capacity, &editing->value_hash);
            // **Over a stand-in an edit is a change whatever it leaves.** The array holds one of
            // several values the person was never shown, so "the bytes are the ones they were"
            // says nothing of the others: the very value it holds, pasted over the dash, is the
            // edit that makes them one, and an app that applies a selection's edit on `changed`
            // has to be told. An edit is the buffer moved by a command - which a caret does not
            // do, nor a command the editor refused - and Escape is none: it puts back.
            if (options.idle_text && !result.cancelled && editor->buffer.version != text_before)
            {
                result.changed = true;
            }
            uint64_t carets_now = pyco::text::carets_version(*editor, editing->carets);
            bool moved = carets_now != editing->caret_version;
            if (moved)
            {
                editing->caret_version = carets_now;
                editing->blink_at = time(builder); // typing and motion keep the caret solid
            }

            if (frame.multi_line)
            {
                if (moved)
                {
                    laid_out = _measure_lines(&source, &lines); // the text under them may have just changed
                }
                if (!laid_out)
                {
                    // the tops refused, said: the area without its text this frame, and another asked for
                    request_frame(builder, 0.0f, options.source);
                    end_box(builder);
                    return result;
                }
                if (moved || result.activated)
                {
                    _reveal_caret(builder, taken.id, _content_caret(&source, lines, pyco::text::editor_caret(*editor, editing->carets, 0).head), viewport, frame.scale);
                }
                float32_t offset_y = _content_offset(builder, taken.id, lines.top[lines.count] + frame.bars.horizontal, viewport, frame.scale);
                _draw_lines(builder, &source, lines, options, viewport, offset_y, drop_caret);
                end_box(builder);
                return result;
            }
            _display_t display = _editor_display(editing, frame);
            _scroll_to_caret(editing, taken, display, frame);
            _draw_editing(builder, editing, taken, options, display, frame, drop_caret);
            return result;
        }

        float32_t _editing_bar_height(builder_t builder, uint64_t value_id)
        {
            element_result_t solved = element_result(builder, value_id);
            return scroll_track_shows(solved.content_extent.x, solved.viewport.x) ? scrollbar_width(builder) : 0.0f; // the solver's own rule
        }

        uint32_t _editing_rows(builder_t builder, uint64_t value_id, const char *text, const _editing_options_t &options)
        {
            _editing_frame_t frame = _resolve_frame(builder, options);
            element_result_t solved = element_result(builder, value_id);
            // The same width the element itself will wrap at, or the rows counted here are
            // not the rows drawn and a growing area settles one row off.
            frame.bars = _bars(builder, solved, frame.scale);
            frame.wraps = frame.wrap && solved.present;
            frame.wrap_pixels = frame.wraps ? maximum(0.0f, solved.viewport.x * (frame.scale / solved.scale) - frame.bars.vertical) : 0.0f; // in this frame's pixels, as the element's own
            pyco::text::layout_options_t layout = _wrapped(frame);
            pyco::text::paragraph_t paragraph = pyco::text::layout(frame.text, frame.style, string(text ? text : ""), layout, allocator_temporary());
            return maximum(paragraph.line_count, 1u);
        }
    } // namespace ui
} // namespace pyco
