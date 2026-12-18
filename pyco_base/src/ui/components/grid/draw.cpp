// pyco_base/src/ui/components/grid/draw.cpp - the style table, the paragraph
// cache, and one row of cells into one buffer.
//
// The order a row is drawn in is the whole of this file's design, and it is not arbitrary:
//
//     1. the row's ground        the stripe, or the grid's surface
//     2. every cell's fill       from its style
//     3. the selection wash      the ranges intersecting this row, as merged x spans
//     4. the gridlines           one vertical per visible column border, one horizontal under
//     5. every cell's borders    the explicit ones, over the gridlines
//     6. every cell's content    text, icon, or the app's own drawing, clipped to the cell
//
// **The content is last and the rules are under it.** A hairline drawn over a glyph is a defect
// that looks like bad rasterisation, and it is worst exactly where it is most visible - a cell
// spilling across three column borders would be drawn striped. The selection wash sits under the
// rules rather than over them, so a selected region still reads as a grid of cells rather than as
// a block of color.
//
// The two-pass shape - every fill in the row down before any content - is also what makes
// **spill** correct by construction: a cell whose text is wider than its column draws over its
// empty neighbours without having to know anything about their backgrounds.
//
// The gridlines are drawn **in the row's own buffer**, like the table's. That is what survives the
// virtualisation and the horizontal scroll, since each row is already placed where its rules
// belong - and it cannot be done per *pane* instead: the pane's own buffer is emitted before its
// children, so the lines would be under every cell's fill, and an element declared after the rows
// to carry them would be over every cell's text. The row is the only place in the order where they
// belong.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        static constexpr uint32_t _GRID_CACHE_PROBE = 4; // entries a direct-mapped lookup may walk

        // ---- the tokens --------------------------------------------------------------------

        _grid_tokens_t _grid_theme(const theme_t &theme)
        {
            _grid_tokens_t out = {};
            out.surface = theme.grid.surface.a > 0.0f ? theme.grid.surface : theme.background;
            out.stripe = theme.grid.stripe; // {} = a theme with no stripes, which is a real answer
            out.gridline = theme.grid.gridline.a > 0.0f ? theme.grid.gridline : _fade(theme.border, 0.6f);
            out.header = theme.grid.header.a > 0.0f ? theme.grid.header : theme.background_recessed;
            out.header_text = theme.grid.header_text.a > 0.0f ? theme.grid.header_text : theme.text_muted;
            // **A wash over the header's own ground, and derived from the accent**, which is the
            // `table_stripe` lesson said for this band: the fallback was `surface_active`, and in
            // the Default preset `surface_active`, `background_recessed` and `divider` are all
            // 0x363636 - the same value `header` itself falls back to. A selected column header
            // was therefore drawn in exactly the color of an unselected one, on the preset the
            // library opens in, and nothing said so because the token *had* a value.
            // An accent wash cannot land on the ground it is drawn over, on
            // any preset, by construction - and it is the same accent the selection's own wash and
            // border are drawn in, so one mark leads the eye from the header to the range.
            out.header_active = theme.grid.header_active.a > 0.0f ? theme.grid.header_active : _fade(theme.accent, 0.34f);
            // **A header a selection merely reaches is not a header that is selected**, and the
            // difference between the two is what tells a person where a range is without their
            // having to trace its edges. Derived rather than given a token of its own - the same
            // construction `selection_idle` uses below, and for the same reason: two values a
            // preset could set apart would be two values that drift, and there is only one right
            // answer once the strong one is chosen.
            out.header_touched = _fade(out.header_active, 0.45f);
            out.band_seam = theme.grid.band_seam.a > 0.0f ? theme.grid.band_seam : theme.border;
            // **Derived and not a token of its own.** A shadow is one idea with one right answer
            // once the seam's color is chosen, and a preset that could set the two apart is a
            // preset where they drift. It is drawn against the sheet's own surface, where the
            // seam's color at a low alpha reads as depth on a light preset and on a dark one
            // alike - which a fixed black does not.
            out.band_shadow = _fade(out.band_seam, 0.30f);
            color_t selection = theme.grid.selection.a > 0.0f ? theme.grid.selection : _fade(theme.accent, 0.20f);
            out.selection = selection;
            // **What changes when the keyboard is elsewhere is the selection, not the caret.** The
            // active cell's outline is drawn either way - it is the grid's caret and a person has
            // to see where they were - and the wash is what tells a range that is merely the copy
            // source from one that is about to receive the next keystroke.
            out.selection_idle = _fade(selection, 0.5f);
            out.active_outline = theme.grid.active_outline.a > 0.0f ? theme.grid.active_outline : theme.accent;
            // **The handle falls back to the selection's own outline, not to the accent.** It is
            // the corner of that border and not a mark beside it, so one paint says so - the same
            // argument the active outline and the selection border already make about each other,
            // said once more for the thing drawn on top of both. A preset that wants it apart from
            // the border still sets the token; unset, the two cannot drift.
            out.fill_handle = theme.grid.fill_handle.a > 0.0f ? theme.grid.fill_handle : out.active_outline;
            out.pending = theme.grid.pending.a > 0.0f ? theme.grid.pending : _fade(theme.text_muted, 0.25f);
            return out;
        }

        // ---- the paragraph cache -----------------------------------------------------------

        // **The value first and the registration's `user_data` second** - `state_release_t`'s own
        // order, and the two were once the other way round. Both parameters are
        // `void *`, so nothing complained: the hook was handed the entry as its `user_data` and
        // null as its `value`, read the null, found nothing to free and returned. A grid's cache
        // is 4 096 entries plus every paragraph in it, and none of it was ever given back - for
        // the life of the process, silently. It was invisible to every `--track-memory` run as
        // well, because the block came from `allocator_default()` rather than from the grid's own
        // allocator; putting it where it belongs is what made the leak show up in the core tests'
        // own tracking allocator on the very next run. **An untracked allocation is an unchecked
        // one**, which is the second half of why anything that allocates takes an allocator.
        static void _grid_kept_release(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data);
            _grid_kept_handle_t *handle = (_grid_kept_handle_t *)value;
            if (!handle || !handle->block)
            {
                return;
            }
            _grid_kept_t *cache = handle->block;
            for (uint32_t index = 0; index < GRID_CACHE_ENTRIES; index++)
            {
                if (cache->entries[index].live)
                {
                    pyco::text::free_paragraph(&cache->entries[index].paragraph, cache->allocator);
                }
            }
            allocator_t *allocator = cache->allocator;
            free(allocator, cache->entries, sizeof(_grid_kept_entry_t) * GRID_CACHE_ENTRIES);
            free(allocator, cache->merges, sizeof(grid_merge_t) * GRID_MAXIMUM_MERGES);
            free(allocator, cache, sizeof(_grid_kept_t));
            handle->block = nullptr;
        }

        static state_kind_t _kept_kind(context_t context)
        {
            // A kind is its name, and a value that owns something the store cannot see registers a
            // **release hook**: this owns every paragraph's glyph array, and a `while_declared`
            // entry that expired with no hook would leak all of them.
            return register_state(context, "ui.grid.kept", sizeof(_grid_kept_handle_t), alignof(_grid_kept_handle_t),
                                  state_lifetime_t::while_declared, _grid_kept_release, nullptr);
        }

        _grid_kept_t *_grid_kept_find(builder_t builder, uint64_t grid_id)
        {
            // **A reader never makes one.** The block is made by `grid_view`'s open alone, and only
            // from what its write copy holds (a second write of the id in a frame is
            // handed the first's copy, so a second open finds the block the first made). A reader
            // writes nothing: it answers from the entry as last frame left it, or from nothing,
            // which is the honest answer for a grid that has not been drawn yet - and a reader that
            // made one from the snapshot, which says none, would make a second beside grid_view's.
            const _grid_kept_handle_t *existing = (const _grid_kept_handle_t *)state(builder, grid_id, _kept_kind(ui::context(builder)));
            return existing ? existing->block : nullptr;
        }

        _grid_kept_t *_grid_kept_open(builder_t builder, uint64_t grid_id, allocator_t *allocator)
        {
            context_t context = ui::context(builder);
            state_kind_t kind = _kept_kind(context);
            const _grid_kept_handle_t *existing = (const _grid_kept_handle_t *)state(builder, grid_id, kind);
            if (existing && existing->block)
            {
                // Read by value and mutated **through the pointer**: the store copies an entry's
                // bytes and applies the copy at `end`, so anything the entry owns has to live off
                // to one side of it. That is the same shape the editor's document takes, and it is
                // why there is exactly one live owner however many frames read it.
                // **Opening does not advance the clock**: the frame counter is what eviction
                // reads, and a second caller asking for the cache in the same frame - a test, an
                // app measuring a column - would otherwise make every entry look a frame older
                // than it is. `grid_view` advances it, once, where a frame actually begins.
                return existing->block;
            }
            _grid_kept_handle_t *handle = (_grid_kept_handle_t *)write_state(builder, grid_id, kind);
            if (!handle)
            {
                return nullptr;
            }
            if (handle->block)
            {
                // **Made only from what the copy holds**: an open earlier in this frame - the grid declared
                // twice - made the block, and this write is handed that open's copy, where the snapshot says none.
                return handle->block;
            }
            // **The grid's own**, like everything else it owns: a caller that put its sheet on a
            // tracking allocator of its own gets the paragraph cache there too, which is the whole
            // point of having handed one over.
            if (!allocator)
            {
                allocator = allocator_default();
            }
            _grid_kept_t *cache = allocate_struct<_grid_kept_t>(allocator);
            if (!cache)
            {
                return nullptr;
            }
            *cache = {};
            cache->allocator = allocator;
            cache->entries = allocate_array<_grid_kept_entry_t>(allocator, GRID_CACHE_ENTRIES);
            if (!cache->entries)
            {
                free(allocator, cache, sizeof(_grid_kept_t));
                return nullptr;
            }
            for (uint32_t index = 0; index < GRID_CACHE_ENTRIES; index++)
            {
                cache->entries[index] = {};
            }
            cache->merges = allocate_array<grid_merge_t>(allocator, GRID_MAXIMUM_MERGES);
            if (!cache->merges)
            {
                free(allocator, cache->entries, sizeof(_grid_kept_entry_t) * GRID_CACHE_ENTRIES);
                free(allocator, cache, sizeof(_grid_kept_t));
                return nullptr;
            }
            handle->block = cache;
            return cache;
        }

        // A laid-out paragraph's key: everything it is derived from, mixed (why each part: _grid_cached_text). The mixing
        // multiplies wrap by design, which is why it is a function of its own - pyco_base/sanitizer/unsigned.ignore.in
        // names it, and the cache's own arithmetic stays checked.
        static uint64_t _grid_text_key(const pyco::text::text_style_t &style, string_t content, const pyco::text::layout_options_t &layout,
                                       uint32_t style_index)
        {
            uint64_t key = hash_fnv1a_64(content.data, content.length);
            uint32_t width_bits = 0, size_bits = 0;
            memcpy(&width_bits, &layout.width, sizeof(width_bits));
            memcpy(&size_bits, &style.pixel_size, sizeof(size_bits));
            key ^= (uint64_t)style_index * 0x9E3779B97F4A7C15ull;
            key ^= (uint64_t)width_bits << 8;
            key ^= (uint64_t)size_bits << 40;
            key ^= style.face.handle.value * 0xBF58476D1CE4E5B9ull;
            key ^= ((uint64_t)layout.align | ((uint64_t)layout.wrap << 4) | ((uint64_t)layout.truncate << 8) | ((uint64_t)(layout.constrained ? 1u : 0u) << 12)) *
                   0xD6E8FEB86659FD93ull;
            return key | 1ull; // 0 is the empty slot's key, and a real hash may land on it
        }

        const pyco::text::paragraph_t *_grid_cached_text(_grid_kept_t *cache, pyco::text::context_t text,
                                                         const pyco::text::text_style_t &style, string_t content,
                                                         const pyco::text::layout_options_t &layout,
                                                         uint32_t style_index)
        {
            if (!cache || !content.length || !content.data)
            {
                return nullptr;
            }
            // **The width is the exact one handed to `text::layout`, in pixels, and it is not
            // rounded** to keep the hit rate up during a resize. The width is what decides
            // truncation and where a wrapped line breaks, so two columns a third of a pixel apart
            // sharing one laid-out paragraph is a cell drawn with another cell's ellipsis. A drag
            // misses for the column being dragged and for no other, which is what a cache is
            // allowed to cost.
            // **A key is only sound while it names everything the value is derived from**, and a
            // laid-out paragraph is derived from the text, the face and em it was shaped at, and
            // every option the layout was asked for. The style *index* stands for the first two
            // only while a style is an index, and three things make that false here: a header's
            // default treatment is the band's rather than the table's entry 0, so a header "5"
            // centred and a cell "5" aligned left shared a text, a width and an index and would
            // have shared the paragraph, with whichever was laid out first deciding how both were
            // drawn; the **zoom** multiplies the em without touching the index, and a column
            // whose width at one zoom equals another's at twice it then collides outright, which
            // is a cell drawn at another cell's size; and the grid's **face** is the scope's, so
            // a theme change that carries a different family leaves every entry shaped in the old
            // one until it is evicted. So the em and the face are named here rather than stood
            // for - which is also why this no longer takes a `scale`: the em already carries it,
            // and the one caller that needed the key to vary by size was passing the em through
            // that parameter to get it.
            uint64_t key = _grid_text_key(style, content, layout, style_index);

            uint32_t base = (uint32_t)(key % GRID_CACHE_ENTRIES);
            uint32_t oldest = base;
            for (uint32_t step = 0; step < _GRID_CACHE_PROBE; step++)
            {
                uint32_t index = (base + step) % GRID_CACHE_ENTRIES;
                _grid_kept_entry_t *entry = &cache->entries[index];
                if (entry->live && entry->key == key)
                {
                    entry->touched = cache->frame;
                    return &entry->paragraph;
                }
                if (!entry->live)
                {
                    oldest = index;
                    break;
                }
                if (cache->entries[index].touched < cache->entries[oldest].touched)
                {
                    oldest = index;
                }
            }

            // A miss lays the paragraph out into the **cache's own** allocator and never into the
            // frame arena, or the entry dies with the frame that made it. The table is bounded and
            // direct-mapped with a short probe, so a miss costs one layout and one eviction and
            // never a rehash.
            _grid_kept_entry_t *entry = &cache->entries[oldest];
            if (entry->live)
            {
                pyco::text::free_paragraph(&entry->paragraph, cache->allocator);
                cache->live--;
            }
            entry->paragraph = pyco::text::layout(text, style, content, layout, cache->allocator);
            if (!entry->paragraph.lines)
            {
                entry->live = false; // not laid out, and said: nothing kept, the cell's text drawn when next asked
                return nullptr;
            }
            entry->key = key;
            entry->touched = cache->frame;
            entry->live = true;
            cache->live++;
            return &entry->paragraph;
        }

        _grid_merges_t _grid_last_merges(builder_t builder, grid_t *grid)
        {
            _grid_merges_t merges = {};
            if (!grid)
            {
                return merges;
            }
            _grid_kept_t *kept = _grid_kept_find(builder, _grid_id_of(builder, grid));
            if (kept)
            {
                merges.items = kept->merges;
                merges.count = kept->merge_count;
            }
            return merges;
        }

        // ---- styles ------------------------------------------------------------------------

        const grid_style_t *_grid_style_at(const grid_options_t &options, uint32_t index)
        {
            // Index 0 is the theme's default and is never read from the table, so an app may pass
            // a table whose first entry is a real style without it meaning anything odd.
            if (!index || !options.styles || index >= options.style_count)
            {
                return nullptr;
            }
            return &options.styles[index];
        }

        // Which of two neighbours draws the edge between them. The file formats' rule: **the
        // heavier border wins, and on a tie the leading cell's** - decided once per edge from the
        // two style indices, so the edge is drawn once and two cells cannot draw a double-width
        // line between them by accident.
        grid_border_t _edge_border(const grid_border_t &leading, const grid_border_t &trailing)
        {
            if (trailing.style == grid_border_style_t::none)
            {
                return leading;
            }
            if (leading.style == grid_border_style_t::none)
            {
                return trailing;
            }
            return trailing.width > leading.width ? trailing : leading;
        }

        // A border run. Dashed and dotted are runs of short strokes and `double_line` is a pair of
        // hairlines: the renderer has no dash pattern and is not getting one, which is the same
        // answer the charts gave when they wanted one.
        void _grid_draw_border(render_buffer_t buffer, const grid_border_t &border, const _grid_tokens_t &tokens, float32_t x,
                               float32_t y, float32_t length, bool vertical, float32_t hairline)
        {
            if (border.style == grid_border_style_t::none || length <= 0.0f)
            {
                return;
            }
            float32_t width = border.width > 0.0f ? border.width : hairline;
            color_t color = border.color.a > 0.0f ? border.color : tokens.gridline;
            style_t paint = {.fill = solid(color)};
            if (border.style == grid_border_style_t::solid)
            {
                add_rect(buffer, vertical ? rectangle_t{x, y, width, length} : rectangle_t{x, y, length, width}, paint);
                return;
            }
            if (border.style == grid_border_style_t::double_line)
            {
                float32_t gap = width;
                add_rect(buffer, vertical ? rectangle_t{x, y, hairline, length} : rectangle_t{x, y, length, hairline}, paint);
                add_rect(buffer,
                         vertical ? rectangle_t{x + hairline + gap, y, hairline, length}
                                  : rectangle_t{x, y + hairline + gap, length, hairline},
                         paint);
                return;
            }
            float32_t dash = border.style == grid_border_style_t::dashed ? 4.0f : width;
            float32_t step = dash + (border.style == grid_border_style_t::dashed ? 3.0f : width * 2.0f);
            for (float32_t at = 0.0f; at < length; at += step)
            {
                float32_t run = at + dash < length ? dash : length - at;
                add_rect(buffer,
                         vertical ? rectangle_t{x, y + at, width, run} : rectangle_t{x + at, y, run, width}, paint);
            }
        }

        // ---- one row -----------------------------------------------------------------------

        // What the row pass holds for one cell while it draws the row. The whole row is pulled
        // before anything is drawn, because **spill and shared borders both look at neighbours** -
        // and the pull's `string_t` is free the moment the call returns, so the text is copied
        // here. Ten bytes a cell is nothing; making an app keep its formatted strings alive for a
        // frame is a rule nobody can follow over a streamed store.
        struct _grid_pulled_t
        {
            grid_cell_t cell;
            uint32_t column; // **the entry, because the array is the *visible* columns**: the pull
                             // steps over a hidden run rather than through it, so a slot's index in
                             // here is no longer its distance from `column_first`
            float32_t x, width;
            const grid_merge_t *merge; // the merge covering it, if any
            bool anchor;               // ...and whether this is that merge's own cell
        };

        static bool _cell_is_empty(const _grid_pulled_t &pulled)
        {
            return !pulled.cell.pending && !pulled.cell.draw && !pulled.cell.declare &&
                   (!pulled.cell.text.length || !pulled.cell.text.data) && !pulled.cell.icon;
        }

        static grid_align_t _horizontal_of(const grid_style_t *style)
        {
            return style ? style->horizontal : grid_align_t::leading;
        }

        // How far a cell's content may run. **Spill stops at the first non-empty neighbour**, at
        // the pane's edge, at a `no_spill` style and at a merged region - and a leading-aligned
        // cell spills right, a trailing one left, a centred one both ways, which is what a reader
        // expects and what the file formats describe.
        static void _spill(const _grid_pulled_t *pulled, uint32_t count, uint32_t index, const grid_options_t &options,
                           float32_t *out_x, float32_t *out_width)
        {
            const _grid_pulled_t &cell = pulled[index];
            *out_x = cell.x;
            *out_width = cell.width;
            const grid_style_t *style = _grid_style_at(options, cell.cell.style);
            if ((style && style->no_spill) || cell.merge)
            {
                return;
            }
            grid_align_t align = _horizontal_of(style);
            bool rightwards = align != grid_align_t::trailing;
            bool leftwards = align == grid_align_t::trailing || align == grid_align_t::center;
            if (rightwards)
            {
                for (uint32_t next = index + 1; next < count; next++)
                {
                    if (!_cell_is_empty(pulled[next]) || pulled[next].merge)
                    {
                        break;
                    }
                    *out_width += pulled[next].width;
                }
            }
            if (leftwards)
            {
                for (uint32_t previous = index; previous > 0; previous--)
                {
                    if (!_cell_is_empty(pulled[previous - 1]) || pulled[previous - 1].merge)
                    {
                        break;
                    }
                    *out_x -= pulled[previous - 1].width;
                    *out_width += pulled[previous - 1].width;
                }
            }
        }

        // The content of one cell against a rectangle: the app's own drawing, or an icon and the
        // text laid out with the style's alignment. Shared by the row pass and by a merge, which
        // draws the anchor cell's content against the merged rectangle rather than against one row
        // - which is what makes vertical centring mean what it should inside a merge.
        void _grid_draw_content(_grid_frame_t *frame, builder_t builder, render_buffer_t buffer, const grid_cell_t &cell,
                                rectangle_t content, rectangle_t text_area, uint32_t row, uint32_t column, bool selected,
                                bool active)
        {
            // Two rectangles, and the difference between them **is** spill. `content` is the
            // cell's own - what an app's drawing, a declared control and the icon are given and
            // clipped to, because spill is a property of *text* and not a licence for a callback
            // to paint over its neighbours - and `text_area` is what the text is laid out in and
            // clipped to, which for a spilling cell reaches into the empty cells beside it. The
            // two are the same rectangle wherever nothing spills, and both are the merged
            // rectangle for a merge.
            //
            // The layout width has to be the spilled one and not merely the clip: laid out at the
            // cell's width the text is **truncated at the column edge**, so what a wider clip then
            // reveals is an ellipsis with empty space after it rather than the rest of the words.
            const grid_style_t *style = _grid_style_at(frame->options, cell.style);
            if (!style)
            {
                // The band's own default where there is one, which is how a header comes to be
                // centred without a case for headers anywhere in here. An app that gives a header
                // a style index replaces it whole, exactly as it does for a cell.
                style = frame->default_style;
            }
            clip_push(buffer, content);
            if (cell.pending)
            {
                // A pending cell draws the placeholder and **never the stale text**: a store that
                // has not answered yet is a different thing from a cell with nothing in it, and a
                // grid that drew them alike would be lying about the data while it loaded.
                float32_t bar = content.height * 0.3f;
                add_rect(buffer, {content.x, content.y + (content.height - bar) * 0.5f, content.width * 0.45f, bar},
                         {.fill = solid(frame->tokens.pending), .corner_radius = corners(bar * 0.5f)});
                clip_pop(buffer);
                return;
            }
            // **`draw` and `declare` replace the content and nothing else.** The ground, the fill,
            // the wash, the rules and the borders are already down and the clip is the cell's, so
            // what the callback does not draw is not drawn - and a cell with either one gets no
            // text from here.
            if (cell.draw)
            {
                cell.draw(cell.user_data, buffer, content);
                clip_pop(buffer);
                return;
            }
            if (cell.declare)
            {
                clip_pop(buffer);
                grid_cell_context_t context = {row, column, content, selected, active};
                cell.declare(cell.user_data, builder, context);
                return;
            }

            float32_t inset = frame->padding + (style ? style->indent : 0.0f);
            rectangle_t box = {text_area.x + inset, text_area.y, text_area.width - inset - frame->padding, text_area.height};
            if (cell.icon && frame->options.icons)
            {
                float32_t glyph = frame->font_size;
                if (box.width > glyph && content.width > glyph)
                {
                    add_icon(buffer, *frame->options.icons, cell.icon - 1, {box.x, box.y + (box.height - glyph) * 0.5f},
                             glyph,
                             style && style->text.kind != paint_kind_t::unset ? style->text : solid(frame->text_color));
                    box.x += glyph + frame->padding;
                    box.width -= glyph + frame->padding;
                }
            }
            if (!cell.text.length || !cell.text.data || box.width <= 0.0f)
            {
                clip_pop(buffer);
                return;
            }
            // The text's own clip, which is the spilled rectangle: it is pushed *over* the cell's
            // so that a spilling run may leave the column, and popped with it below.
            clip_pop(buffer);
            clip_push(buffer, text_area);

            pyco::text::text_style_t text_style = {};
            text_style.face = style && pyco::text::is_valid(frame->text, style->face) ? style->face : frame->face;
            float32_t em = style && style->font_size.set ? style->font_size.value : frame->font_size;
            text_style.pixel_size = em * frame->scale * frame->zoom;

            // **Spill is for text that does not fit, and alignment is about the cell.** The area
            // was widened into the empty neighbours before anything was measured, and laying the
            // text out against *that* width is what aligns it there: a centred header with three
            // empty columns to its right came out centred over the four of them, which reads as
            // the wrong column entirely and is how this was found. So the text is measured first,
            // and a run that fits in its own cell is laid out and aligned in its own cell - the
            // spilled rectangle stays as the **clip**, which is all it was ever for. A wrapping
            // cell never takes the spilled width either, since the width is what decides the line
            // breaking and wrapping into a neighbour is not spill.
            if (!style || !style->wrap)
            {
                pyco::text::text_style_t measuring = text_style;
                float32_t natural = pyco::text::measure(frame->text, measuring, cell.text).x / frame->scale;
                float32_t lead = box.x - text_area.x; // the inset, and the icon where there is one
                float32_t own = content.width - lead - frame->padding;
                if (natural <= own)
                {
                    box.x = content.x + lead;
                    box.width = own;
                }
            }
            else
            {
                box.x = content.x + (box.x - text_area.x);
                box.width = content.width - (box.x - content.x) - frame->padding;
            }

            // A bound, and one that reaches nothing. A **wrapping** cell is laid out in its own
            // column and never in what it spills over, so in a column no wider than its paddings,
            // beside an empty neighbour, its room is 0 or under it while there is still a
            // rectangle to draw in - and handed over bare that was "no width at all": the wrap
            // gone at the very width it mattered most, the whole text on one line across the
            // neighbours. (A cell that is cut has room by here: with none it returned above.)
            pyco::text::layout_options_t layout = {};
            layout.width = maximum(box.width, 0.0f) * frame->scale;
            layout.constrained = true;
            if (style && style->wrap)
            {
                layout.wrap = pyco::text::wrap_t::word;
            }
            else
            {
                layout.truncate = pyco::text::truncate_t::end;
            }
            grid_align_t horizontal = _horizontal_of(style);
            // The text module's own three, and `justify` reads as leading: it has no justified
            // line breaking, and a cell is the last place to invent one.
            layout.align = horizontal == grid_align_t::center     ? pyco::text::align_t::center
                           : horizontal == grid_align_t::trailing ? pyco::text::align_t::right
                                                                  : pyco::text::align_t::left;

            const pyco::text::paragraph_t *paragraph =
                _grid_cached_text(frame->kept, frame->text, text_style, cell.text, layout, cell.style);
            // **`shrink_to_fit` is ignored with `wrap`**, which contradicts it: one makes the text
            // narrower until it fits on a line and the other says there may be as many lines as it
            // takes. The em is reduced until the text fits or reaches GRID_MINIMUM_EM.
            if (paragraph && style && style->shrink_to_fit && !style->wrap)
            {
                float32_t floor_em = GRID_MINIMUM_EM * frame->scale * frame->zoom;
                while (paragraph && paragraph->size.x > layout.width && text_style.pixel_size > floor_em)
                {
                    text_style.pixel_size *= 0.92f;
                    if (text_style.pixel_size < floor_em)
                    {
                        text_style.pixel_size = floor_em;
                    }
                    paragraph = _grid_cached_text(frame->kept, frame->text, text_style, cell.text, layout, cell.style);
                }
            }
            if (!paragraph)
            {
                clip_pop(buffer);
                return;
            }
            float32_t height = paragraph->size.y / frame->scale;
            grid_align_t vertical = style ? style->vertical : grid_align_t::center;
            float32_t top = box.y + (box.height - height) * 0.5f;
            if (vertical == grid_align_t::leading)
            {
                top = box.y;
            }
            else if (vertical == grid_align_t::trailing)
            {
                top = box.y + box.height - height;
            }
            paint_t paint = style && style->text.kind != paint_kind_t::unset ? style->text : solid(frame->text_color);
            // **A rotation turns the text and not the cell.** The clip stays axis-aligned, because
            // a rotated clip is not what a cell is - a sheet with a slanted header still has
            // rectangular cells under it.
            if (style && style->rotation != 0.0f)
            {
                // About the cell's leading-bottom corner, which is where a slanted header turns
                // from in every sheet. The buffer's transform rotates about its own origin, so the
                // text is drawn at the origin and the translation puts that corner where it goes.
                transform_t turn = {};
                turn.rotation = style->rotation;
                turn.translation = {box.x, box.y + box.height};
                transform_push(buffer, turn);
                add_text(buffer, *paragraph, {0.0f, top - (box.y + box.height)}, paint);
                transform_pop(buffer);
            }
            else
            {
                add_text(buffer, *paragraph, {box.x, top}, paint);
            }
            clip_pop(buffer);
        }

        void _grid_declare_row(_grid_frame_t *frame, builder_t builder, const viewport_t &viewport, uint32_t row,
                               uint32_t column_first, uint32_t column_last, float64_t row_origin, float64_t column_origin,
                               const _grid_merges_t &merges)
        {
            grid_t *grid = frame->grid;
            float32_t zoom = frame->zoom;
            float32_t height = grid_axis_size(grid->rows, row) * zoom;
            if (height <= 0.0f)
            {
                return; // hidden: it occupies no space, so it is not a very short row
            }
            // Placed from the viewport in float64 and reduced to a float32 only once the offset
            // has been taken off, which is what keeps a row exact a billion points down the
            // content: the two large numbers cancel before anything is narrowed.
            float64_t top = (grid_axis_position(&grid->rows, row) - row_origin) * (float64_t)zoom - viewport.offset_y;

            box_t box = {};
            box.id = "row";
            box.key = (uint64_t)row + 1;
            box.position = position_t::absolute;
            box.offset = {0.0f, (float32_t)top};
            box.width = fixed(viewport.size.x);
            box.height = fixed(height);
            box.overflow = overflow_t::clip;
            element_t element = begin_box(builder, box);
            render_buffer_t buffer = element_render(builder, element);
            float32_t hairline = 1.0f / frame->scale;

            // 1. the row's ground, then the stripe over it. A stripe is a translucent wash, so it
            //    is measured against the surface the rows sit on by construction - which is the
            //    lesson `table_stripe` shipped without.
            add_rect(buffer, {0.0f, 0.0f, viewport.size.x, height}, {.fill = solid(frame->tokens.surface)});
            if (frame->striped && (row & 1u) && frame->tokens.stripe.a > 0.0f)
            {
                add_rect(buffer, {0.0f, 0.0f, viewport.size.x, height}, {.fill = solid(frame->tokens.stripe)});
            }

            // The pull: the whole row before anything is drawn - and **only the columns a person
            // can see**. The array used to be one slot per index in the window, which a filter
            // turns into one slot per hidden column as well: a run of three thousand five hundred
            // filtered columns is an array of them on the temporary arena, per row, walked six
            // times over. The window is stepped through instead, so both the array and every pass
            // below are the viewport's size.
            uint32_t capacity = column_last >= column_first ? column_last - column_first + 1 : 0;
            uint32_t visible = 0;
            for (uint32_t column = _axis_visible_from(&grid->columns, column_first); column <= column_last;
                 column = _axis_visible_from(&grid->columns, column + 1))
            {
                visible++;
            }
            uint32_t count = visible < capacity ? visible : capacity;
            _grid_pulled_t *pulled = allocate_array<_grid_pulled_t>(allocator_temporary(), count ? count : 1);
            uint32_t cursor = 0;
            uint32_t column = _axis_visible_from(&grid->columns, column_first);
            for (uint32_t index = 0; index < count; index++, column = _axis_visible_from(&grid->columns, column + 1))
            {
                _grid_pulled_t *entry = &pulled[index];
                *entry = {};
                entry->column = column;
                entry->width = grid_axis_size(grid->columns, column) * zoom;
                entry->x = (float32_t)((grid_axis_position(&grid->columns, column) - column_origin) * (float64_t)zoom -
                                       viewport.offset_x);
                entry->merge = _grid_merge_at(merges, row, column, &cursor);
                entry->anchor = entry->merge && entry->merge->row == row && entry->merge->column == column;
                if (entry->width <= 0.0f || entry->merge)
                {
                    // **Every cell a merge covers is skipped here, the anchor included.** The
                    // merge draws its own content against the merged rectangle, and pulling the
                    // anchor twice would break the one rule this pull has - that a cell is asked
                    // for once because it is on screen - for the one cell an app is most likely to
                    // have made expensive.
                    continue;
                }
                if (frame->options.cell)
                {
                    frame->options.cell(frame->options.user_data, row, column, &entry->cell);
                    if (entry->cell.text.length && entry->cell.text.data)
                    {
                        char *copy = allocate_array<char>(allocator_temporary(), entry->cell.text.length);
                        memcpy(copy, entry->cell.text.data, entry->cell.text.length);
                        entry->cell.text = {copy, entry->cell.text.length};
                    }
                }
            }

            // 2. every cell's fill.
            for (uint32_t index = 0; index < count; index++)
            {
                const _grid_pulled_t &entry = pulled[index];
                const grid_style_t *style = _grid_style_at(frame->options, entry.cell.style);
                if (entry.width <= 0.0f || !style || style->fill.kind == paint_kind_t::unset)
                {
                    continue;
                }
                add_rect(buffer, {entry.x, 0.0f, entry.width, height}, {.fill = style->fill});
            }

            // 3. the selection wash, as merged spans rather than as cells.
            grid_range_t spans[GRID_MAXIMUM_RANGES];
            uint32_t span_count = _grid_row_spans(*grid, row, column_first, column_last, spans, GRID_MAXIMUM_RANGES);
            color_t wash = frame->focused ? frame->tokens.selection : frame->tokens.selection_idle;
            for (uint32_t index = 0; index < span_count; index++)
            {
                float64_t from = (grid_axis_position(&grid->columns, spans[index].column_begin) - column_origin) *
                                     (float64_t)zoom -
                                 viewport.offset_x;
                float64_t to = (grid_axis_position(&grid->columns, spans[index].column_end) - column_origin) * (float64_t)zoom -
                               viewport.offset_x;
                add_rect(buffer, {(float32_t)from, 0.0f, (float32_t)(to - from), height}, {.fill = solid(wash)});
            }

            // 4. the gridlines: one vertical per visible column border and one horizontal under
            //    the row. About 1 200 quads for a dense viewport of forty by thirty, against 4 800
            //    for a border on every cell edge - and none at all when they are off.
            if (frame->gridlines)
            {
                style_t rule = {.fill = solid(frame->tokens.gridline)};
                for (uint32_t index = 0; index < count; index++)
                {
                    if (pulled[index].width > 0.0f)
                    {
                        add_rect(buffer, {pulled[index].x + pulled[index].width - hairline, 0.0f, hairline, height}, rule);
                    }
                }
                add_rect(buffer, {0.0f, height - hairline, viewport.size.x, hairline}, rule);
            }

            // 5. every cell's explicit borders, over the gridlines. A shared edge is decided once
            //    from the two neighbours' styles, so two cells cannot draw a double-width line
            //    between them by accident.
            for (uint32_t index = 0; index < count; index++)
            {
                const _grid_pulled_t &entry = pulled[index];
                const grid_style_t *style = _grid_style_at(frame->options, entry.cell.style);
                if (entry.width <= 0.0f)
                {
                    continue;
                }
                const grid_style_t *after = index + 1 < count ? _grid_style_at(frame->options, pulled[index + 1].cell.style) : nullptr;
                grid_border_t leading = style ? style->left : grid_border_t{};
                grid_border_t trailing = _edge_border(style ? style->right : grid_border_t{},
                                                      after ? after->left : grid_border_t{});
                _grid_draw_border(buffer, leading, frame->tokens, entry.x, 0.0f, height, true, hairline);
                _grid_draw_border(buffer, trailing, frame->tokens, entry.x + entry.width - hairline, 0.0f, height, true, hairline);
                if (style)
                {
                    _grid_draw_border(buffer, style->top, frame->tokens, entry.x, 0.0f, entry.width, false, hairline);
                    _grid_draw_border(buffer, style->bottom, frame->tokens, entry.x, height - hairline, entry.width, false, hairline);
                }
            }

            // 6. every cell's content, last, so that no rule is ever drawn over a glyph.
            for (uint32_t index = 0; index < count; index++)
            {
                const _grid_pulled_t &entry = pulled[index];
                if (entry.width <= 0.0f || (entry.merge && !entry.anchor))
                {
                    continue;
                }
                if (entry.merge)
                {
                    continue; // a merge draws its own content over the rows it spans
                }
                float32_t spill_x = entry.x, spill_width = entry.width;
                _spill(pulled, count, index, frame->options, &spill_x, &spill_width);
                bool active = grid->active_row == row && grid->active_column == entry.column;
                _grid_draw_content(frame, builder, buffer, entry.cell, {entry.x, 0.0f, entry.width, height},
                                   {spill_x, 0.0f, spill_width, height}, row, entry.column,
                                   grid_selected(*grid, row, entry.column), active);
            }
            end_box(builder);
        }

        // ---- autofit ---------------------------------------------------------------------

        void grid_autofit_column(context_t context, grid_t *grid, uint32_t column, uint32_t first_row, uint32_t last_row,
                                 float32_t maximum_width, const grid_options_t &options)
        {
            if (!grid || !options.cell || column >= grid->columns.count)
            {
                return;
            }
            // **Measured through the same pull the drawing uses**, so what fits is what will be
            // drawn - a second source of text here would be a column sized for something else.
            pyco::text::context_t text = text_context(context);
            float32_t widest = 0.0f;
            uint32_t end = last_row < grid->rows.count ? last_row + 1 : grid->rows.count;
            // The **visible** rows of the range, stepped over rather than through: a filter hides
            // a run inside it, and an autofit after one measured nothing over every hidden row in
            // it while paying for every index.
            for (uint32_t row = _axis_visible_from(&grid->rows, first_row); row < end;
                 row = _axis_visible_from(&grid->rows, row + 1))
            {
                grid_cell_t cell = {};
                options.cell(options.user_data, row, column, &cell);
                if (cell.pending || !cell.text.length || !cell.text.data)
                {
                    continue; // a cell the store has not answered for measures nothing
                }
                const grid_style_t *style = _grid_style_at(options, cell.style);
                pyco::text::text_style_t measured = {};
                measured.face = style && pyco::text::is_valid(text, style->face) ? style->face : default_face(context);
                measured.pixel_size = style && style->font_size.set ? style->font_size.value : default_font_size(context);
                vector2_t size = pyco::text::measure(text, measured, cell.text);
                if (!(size.y > 0.0f))
                {
                    return; // refused, and said - no text measures to no height: the column exactly as it was
                }
                float32_t width = size.x;
                if (style)
                {
                    width += style->indent;
                }
                widest = maximum(widest, width);
            }
            if (widest <= 0.0f)
            {
                return; // nothing measurable in the range: leave the column exactly as it was
            }
            float32_t wanted = widest + _GRID_CELL_PADDING * 2.0f;
            float32_t floor_width = _axis_minimum(grid->columns);
            if (wanted < floor_width)
            {
                wanted = floor_width;
            }
            if (maximum_width > 0.0f && wanted > maximum_width)
            {
                wanted = maximum_width;
            }
            grid_axis_set_size(&grid->columns, column, wanted);
        }
    } // namespace ui
} // namespace pyco
