// atlas.cpp - the text context and its atlas.
// Pages are bitmaps packed by shelves, in two sets of
// one packer: R8 coverage, and premultiplied RGBA for color glyphs; an entry
// is a stable index, so a find in the glyphs' map or the keyed one reaches it across
// compactions. Pages are CPU bitmaps with a version counter: the context owns no GPU objects,
// and every consumer (a ui context's gpu renderer) keeps its own mirrors and re-uploads a page
// whose version moved. Any thread, under the context's mutex.
//
// Lifetimes: a consumer holds a frame (begin_frame / end_frame) from the first quad it asks
// for to its draw, and compaction - which evicts the entries untouched for
// ATLAS_EVICTION_FRAMES calls and repacks what is left - runs only while no frame is open and
// only under pressure (the atlas grew past its first page, or an insert found no room). Once the
// last page there may be is open, the next compaction also evicts oldest first down to half the
// room, never what the frame just ended touched.

#include "internal.h"
#include <stdlib.h> // qsort

namespace pyco
{
    namespace text
    {
        constexpr uint32_t DEFAULT_PAGE_SIZE = 1024;
        constexpr uint32_t DEFAULT_PAGE_MAXIMUM = 8;
        constexpr uint32_t DEFAULT_COLOR_PAGE_MAXIMUM = 2; // 4 MB each at 1024: emoji are few beside text
        constexpr uint32_t ENTRY_PADDING = 1;              // pixels between entries: bilinear sampling at an entry's edge never reads its neighbour

        static pool_t<_text_context_t> contexts; // the registry: the only static

        static size_t _page_bytes(const _text_context_t *state, const _page_set_t *set) { return (size_t)state->page_size * state->page_size * set->bytes_per_pixel; }

        _text_context_t *_context(context_t context)
        {
            if (!contexts.items)
            {
                return nullptr;
            }
            return pool_get(&contexts, context.handle);
        }

        context_t create(const description_t &description)
        {
            allocator_t *allocator = description.allocator ? description.allocator : allocator_default();
            if (!contexts.items)
            {
                pool_init(&contexts, allocator_default(), handle_type_t::text_context, MAXIMUM_CONTEXTS);
            }
            handle_t handle = pool_alloc(&contexts);
            if (!handle_is_valid(handle))
            {
                set_error("text: create: too many contexts (MAXIMUM_CONTEXTS = %u)", MAXIMUM_CONTEXTS);
                return {};
            }
            _text_context_t *state = pool_get(&contexts, handle);
            state->self = {handle};
            state->context_id = handle_index(handle) + 1;
            state->allocator = allocator;
            state->mutex = mutex_create();
            state->page_size = description.atlas_page_size ? description.atlas_page_size : DEFAULT_PAGE_SIZE;
            state->coverage.maximum = description.atlas_page_maximum ? description.atlas_page_maximum : DEFAULT_PAGE_MAXIMUM;
            state->coverage.bytes_per_pixel = 1;
            list_init(&state->coverage.pages, allocator, state->coverage.maximum);
            state->color.maximum = description.atlas_color_page_maximum ? description.atlas_color_page_maximum : DEFAULT_COLOR_PAGE_MAXIMUM;
            state->color.bytes_per_pixel = 4;
            list_init(&state->color.pages, allocator, state->color.maximum);
            list_init(&state->entries, allocator, 256);
            state->free_entry = NO_ENTRY;
            map_init(&state->keys, allocator, 256);
            map_init(&state->glyphs, allocator, 1024);
            list_init(&state->sequences, allocator, 64);
            map_init(&state->sequence_index, allocator, 64);
            state->no_system_fallback = description.no_system_fallback;
            // Its faces' pool and its languages, each asked: a refused one refuses the create whole, said, and what was had
            // is let go by the destroy any context ends with.
            bool made = _faces_init(state);
            if (!made)
            {
                set_error("text: create: the room for its faces was refused");
            }
            made = made && _set_languages_locked(state, description.languages); // no other thread has the handle yet
            state->active = true;
            if (!made)
            {
                destroy({handle});
                return {};
            }
            log_debug("text: context created, %u x %u pages, %u at most, %u color", state->page_size, state->page_size, state->coverage.maximum, state->color.maximum);
            return {handle};
        }

        void destroy(context_t context)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                return;
            }
            if (state->open_frames)
            {
                log_warn("text: context destroyed with %u frame(s) still open", state->open_frames);
            }
            _cascades_free(state);
            free(state->allocator, state->languages, state->languages_bytes);
            _faces_free(state);
            _page_set_t *sets[2] = {&state->coverage, &state->color};
            for (_page_set_t *set : sets)
            {
                for (uint32_t page_index = 0; page_index < set->pages.length; page_index++)
                {
                    _page_t *page = &set->pages.data[page_index];
                    free(state->allocator, page->pixels, _page_bytes(state, set));
                    list_free(&page->shelves);
                }
                list_free(&set->pages);
            }
            list_free(&state->entries);
            map_free(&state->keys);
            map_free(&state->glyphs);
            list_free(&state->sequences);
            map_free(&state->sequence_index);
            pyco::destroy(state->mutex);
            log_debug("text: context destroyed");
            pool_release(&contexts, context.handle);
        }

        bool is_valid(context_t context)
        {
            return _context(context) != nullptr;
        }

        uint32_t _refusals(context_t context)
        {
            _text_context_t *state = _context(context);
            return state ? (uint32_t)atomic_load(&state->refusals) : 0;
        }

        // ---- pages and entries -------------------------------------------------------------

        // **A page is had whole before it is the set's**: its slot in the list, its pixels and its first shelf's
        // room, and only then pushed - never a page over pixels refused, which a copy would write through. A refusal is
        // null, said and counted, the set as it was; the place answers false and the glyph is asked again next frame.
        static _page_t *_open_page(_text_context_t *state, _page_set_t *set)
        {
            if (set->pages.length >= set->maximum)
            {
                return nullptr;
            }
            size_t page_bytes = _page_bytes(state, set);
            uint8_t *pixels = list_reserve_more(&set->pages, 1) ? (uint8_t *)allocate_zeroed(state->allocator, page_bytes) : nullptr;
            list_t<_shelf_t> shelves = {};
            list_init(&shelves, state->allocator);
            if (!pixels || !list_reserve(&shelves, 16))
            {
                free(state->allocator, pixels, page_bytes);
                set_error("text: atlas: the room for a %u x %u page was refused", state->page_size, state->page_size);
                _refused(state);
                return nullptr;
            }
            _page_t *page = list_push_zeroed(&set->pages); // within the room reserved above
            page->pixels = pixels;
            page->shelves = shelves;
            page->version = 1;
            if (set->pages.length > 1)
            {
                state->pressure = true; // past the set's first page: worth evicting what nobody used for a while
            }
            if (set->pages.length >= set->maximum)
            {
                state->crowded = true; // the last page there may be: the next compaction makes room before it is wanted
            }
            return page;
        }

        // A shelf that fits: at least the entry's height, and not so tall that the entry wastes
        // the row (half again its height at most), with room left on it. Else a new shelf, else
        // nothing on this page.
        static bool _place_on_page(_text_context_t *state, _page_t *page, uint32_t width, uint32_t height, uint32_t *x, uint32_t *y)
        {
            uint32_t padded_width = width + ENTRY_PADDING;
            uint32_t padded_height = height + ENTRY_PADDING;
            for (uint32_t shelf_index = 0; shelf_index < page->shelves.length; shelf_index++)
            {
                _shelf_t *shelf = &page->shelves.data[shelf_index];
                if (shelf->height >= padded_height && shelf->height <= padded_height + padded_height / 2 && shelf->used + padded_width <= state->page_size)
                {
                    *x = shelf->used;
                    *y = shelf->y;
                    shelf->used += padded_width;
                    return true;
                }
            }
            if (page->next_shelf_y + padded_height <= state->page_size && padded_width <= state->page_size)
            {
                _shelf_t *shelf = list_push_zeroed(&page->shelves);
                if (!shelf)
                {
                    set_error("text: atlas: the room for a shelf was refused");
                    _refused(state);
                    return false; // no place on this page: the set's place answers false, as for a full one
                }
                shelf->y = page->next_shelf_y;
                shelf->height = padded_height;
                shelf->used = padded_width;
                page->next_shelf_y += padded_height;
                *x = 0;
                *y = shelf->y;
                return true;
            }
            return false;
        }

        // A place for width x height on some page: an existing one, else a new one. False when
        // every page is full and no more may open.
        static bool _place(_text_context_t *state, _page_set_t *set, uint32_t width, uint32_t height, uint32_t *page_index, uint32_t *x, uint32_t *y)
        {
            for (uint32_t index = 0; index < set->pages.length; index++)
            {
                if (_place_on_page(state, &set->pages.data[index], width, height, x, y))
                {
                    *page_index = index;
                    return true;
                }
            }
            _page_t *page = _open_page(state, set);
            if (!page || !_place_on_page(state, page, width, height, x, y))
            {
                return false;
            }
            *page_index = set->pages.length - 1;
            return true;
        }

        // `pixels` rows of width pixels of the set's kind, `stride` bytes apart.
        static void _copy_rows(_text_context_t *state, const _page_set_t *set, _page_t *page, uint32_t x, uint32_t y, uint32_t width, uint32_t height, const uint8_t *pixels, size_t stride)
        {
            size_t page_stride = (size_t)state->page_size * set->bytes_per_pixel;
            for (uint32_t row = 0; row < height; row++)
            {
                memcpy(page->pixels + (size_t)(y + row) * page_stride + (size_t)x * set->bytes_per_pixel, pixels + (size_t)row * stride, (size_t)width * set->bytes_per_pixel);
            }
            page->version++;
        }

        static uint32_t _new_entry(_text_context_t *state)
        {
            uint32_t index = state->free_entry;
            if (index != NO_ENTRY)
            {
                state->free_entry = state->entries.data[index].next_free;
            }
            else
            {
                index = state->entries.length;
                if (!list_push_zeroed(&state->entries))
                {
                    set_error("text: atlas: the room for entry %u was refused", index);
                    _refused(state);
                    return NO_ENTRY;
                }
            }
            _entry_t *entry = &state->entries.data[index];
            *entry = {};
            entry->live = true;
            entry->page = NO_PAGE;
            entry->face = NO_ENTRY;
            entry->frame = state->frame;
            entry->next_free = NO_ENTRY;
            state->live_entries++;
            return index;
        }

        // The largest extent one entry may have on either axis: a page less the padding that keeps
        // bilinear sampling off its neighbours. One answer for the placement that refuses anything
        // larger and for the caller that has to cut a larger mask into tiles, so the two cannot
        // disagree about where the line is.
        static uint32_t _entry_maximum(const _text_context_t *state)
        {
            return state->page_size > ENTRY_PADDING ? state->page_size - ENTRY_PADDING : 0;
        }

        static uint32_t _place_entry(_text_context_t *state, bool color, uint32_t width, uint32_t height, const uint8_t *pixels)
        {
            if (width == 0 || height == 0)
            {
                return _new_entry(state); // nothing to draw, and nothing to rasterise again
            }
            _page_set_t *set = color ? &state->color : &state->coverage;
            if (width > _entry_maximum(state) || height > _entry_maximum(state))
            {
                set_error("text: atlas: %u x %u does not fit a %u x %u page", width, height, state->page_size, state->page_size);
                return NO_ENTRY;
            }
            // The entry's room first: a place taken for an entry that cannot be had would strand its shelf room.
            if (state->free_entry == NO_ENTRY && !list_reserve_more(&state->entries, 1))
            {
                set_error("text: atlas: the room for entry %u was refused", state->entries.length);
                _refused(state);
                return NO_ENTRY;
            }
            uint32_t page_index = 0;
            uint32_t x = 0;
            uint32_t y = 0;
            uint32_t refusals_before = (uint32_t)atomic_load(&state->refusals);
            if (!_place(state, set, width, height, &page_index, &x, &y))
            {
                if ((uint32_t)atomic_load(&state->refusals) != refusals_before)
                {
                    return NO_ENTRY; // a page's or a shelf's room refused, and said: no pressure, the set is not full
                }
                state->pressure = true;
                state->crowded = true;
                // **Said once between two compactions**, which is once a frame where the ui
                // compacts at every begin - not once a glyph: past the first miss every glyph of a
                // frame that asks for more than the pages hold misses too, and the log would carry
                // a line for each.
                if (!state->said_full)
                {
                    state->said_full = true;
                    set_error("text: atlas: every %s page is full (%u pages of %u x %u; description_t::%s)", color ? "color" : "coverage", set->maximum, state->page_size, state->page_size, color ? "atlas_color_page_maximum" : "atlas_page_maximum");
                }
                return NO_ENTRY;
            }
            uint32_t index = _new_entry(state); // within the room had above
            _entry_t *entry = &state->entries.data[index];
            entry->color = color;
            entry->page = page_index;
            entry->x = x;
            entry->y = y;
            entry->width = width;
            entry->height = height;
            _copy_rows(state, set, &set->pages.data[page_index], x, y, width, height, pixels, (size_t)width * set->bytes_per_pixel);
            return index;
        }

        uint32_t _atlas_place(_text_context_t *state, uint32_t width, uint32_t height, const uint8_t *coverage)
        {
            return _place_entry(state, false, width, height, coverage);
        }

        uint32_t _atlas_place_color(_text_context_t *state, uint32_t width, uint32_t height, const uint8_t *rgba)
        {
            return _place_entry(state, true, width, height, rgba);
        }

        void _atlas_touch(_text_context_t *state, uint32_t entry)
        {
            state->entries.data[entry].frame = state->frame;
        }

        static void _view_of(const _entry_t &entry, _atlas_entry_t *view)
        {
            *view = {};
            if (entry.page != NO_PAGE)
            {
                view->page = entry.page;
                view->x = entry.x;
                view->y = entry.y;
                view->width = entry.width;
                view->height = entry.height;
            }
        }

        bool _atlas_find(context_t context, uint64_t key, _atlas_entry_t *entry)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                return false;
            }
            lock(state->mutex);
            const uint32_t *index = map_get(&state->keys, key);
            if (index)
            {
                _atlas_touch(state, *index);
                _view_of(state->entries.data[*index], entry);
            }
            unlock(state->mutex);
            return index != nullptr;
        }

        bool _atlas_insert(context_t context, uint64_t key, uint32_t width, uint32_t height, const uint8_t *coverage, _atlas_entry_t *entry)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: atlas insert: invalid context");
                return false;
            }
            lock(state->mutex);
            const uint32_t *existing = map_get(&state->keys, key);
            if (existing)
            {
                _atlas_touch(state, *existing); // inserted by another thread between a find and this insert: theirs
                _view_of(state->entries.data[*existing], entry);
                unlock(state->mutex);
                return true;
            }
            uint32_t index = _atlas_place(state, width, height, coverage);
            if (index == NO_ENTRY)
            {
                unlock(state->mutex);
                return false;
            }
            state->entries.data[index].key = key;
            map_set(&state->keys, key, index); // a cache: refused, the entry stays unkeyed - drawn this frame, aged out as any
            _view_of(state->entries.data[index], entry);
            unlock(state->mutex);
            return true;
        }

        uint32_t _atlas_entry_count(context_t context)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                return 0;
            }
            lock(state->mutex);
            uint32_t count = state->live_entries;
            unlock(state->mutex);
            return count;
        }

        // ---- frames and compaction ----------------------------------------------------------

        void begin_frame(context_t context)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: begin_frame: invalid context");
                return;
            }
            lock(state->mutex);
            state->open_frames++;
            unlock(state->mutex);
        }

        void end_frame(context_t context)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: end_frame: invalid context");
                return;
            }
            lock(state->mutex);
            if (state->open_frames)
            {
                state->open_frames--;
            }
            else
            {
                set_error("text: end_frame: no frame is open");
            }
            unlock(state->mutex);
        }

        static void _evict_locked(_text_context_t *state, uint32_t index)
        {
            _entry_t *entry = &state->entries.data[index];
            if (entry->face != NO_ENTRY)
            {
                map_remove(&state->glyphs, entry->key); // a glyph's bitmap: its packed key
            }
            else if (entry->key)
            {
                map_remove(&state->keys, entry->key);
            }
            entry->live = false;
            entry->next_free = state->free_entry;
            state->free_entry = index;
            state->live_entries--;
        }

        struct _repack_item_t
        {
            uint32_t height, width, entry;
        };

        static int _compare_repack_items(const void *first_pointer, const void *second_pointer)
        {
            const _repack_item_t *first = (const _repack_item_t *)first_pointer;
            const _repack_item_t *second = (const _repack_item_t *)second_pointer;
            if (first->height != second->height)
            {
                return first->height > second->height ? -1 : 1;
            }
            if (first->width != second->width)
            {
                return first->width > second->width ? -1 : 1;
            }
            return first->entry < second->entry ? -1 : (first->entry > second->entry ? 1 : 0);
        }

        // Every live entry with pixels of the set's kind, tallest first, into its pages emptied and refilled; the pages
        // left empty are dropped, every page's version moves. **Every new page's pixels are had before the first page is
        // touched**: a refusal frees them, is said and counted, and skips the repack whole - every entry where
        // it stood, every page's bytes as they were. -> false on that refusal.
        static bool _repack_set_locked(_text_context_t *state, _page_set_t *set, bool color)
        {
            allocator_t *scratch = allocator_temporary();
            uint32_t item_count = 0;
            uint32_t old_count = set->pages.length;
            size_t page_bytes = _page_bytes(state, set);
            _repack_item_t *items = allocate_array<_repack_item_t>(scratch, state->entries.length ? state->entries.length : 1);
            uint8_t **old_pixels = allocate_array<uint8_t *>(scratch, old_count ? old_count : 1);
            uint8_t **new_pixels = allocate_array<uint8_t *>(scratch, old_count ? old_count : 1);
            bool had = items && old_pixels && new_pixels;
            for (uint32_t page_index = 0; had && page_index < old_count; page_index++)
            {
                new_pixels[page_index] = (uint8_t *)allocate_zeroed(state->allocator, page_bytes);
                had = new_pixels[page_index] != nullptr;
            }
            if (!had)
            {
                for (uint32_t page_index = 0; new_pixels && page_index < old_count; page_index++)
                {
                    free(state->allocator, new_pixels[page_index], page_bytes);
                }
                set_error("text: atlas: the room to repack %u %s page(s) was refused: the pages stand as they were", old_count, color ? "color" : "coverage");
                _refused(state);
                return false;
            }
            for (uint32_t index = 0; index < state->entries.length; index++)
            {
                const _entry_t *entry = &state->entries.data[index];
                if (entry->live && entry->page != NO_PAGE && entry->color == color)
                {
                    items[item_count++] = {entry->height, entry->width, index};
                }
            }
            if (item_count > 1)
            {
                qsort(items, item_count, sizeof(_repack_item_t), _compare_repack_items);
            }
            size_t page_stride = (size_t)state->page_size * set->bytes_per_pixel;
            for (uint32_t page_index = 0; page_index < old_count; page_index++)
            {
                _page_t *page = &set->pages.data[page_index];
                old_pixels[page_index] = page->pixels;
                page->pixels = new_pixels[page_index];
                list_clear(&page->shelves);
                page->next_shelf_y = 0;
                page->version++;
            }
            for (uint32_t item_index = 0; item_index < item_count; item_index++)
            {
                _entry_t *entry = &state->entries.data[items[item_index].entry];
                uint32_t page_index = 0;
                uint32_t x = 0;
                uint32_t y = 0;
                if (!_place(state, set, entry->width, entry->height, &page_index, &x, &y))
                {
                    // cannot happen: what fit before fits sorted by height, and a page may still open
                    set_error("text: atlas: compaction found no room for a %u x %u entry", entry->width, entry->height);
                    _evict_locked(state, items[item_index].entry);
                    continue;
                }
                _copy_rows(state, set, &set->pages.data[page_index], x, y, entry->width, entry->height, old_pixels[entry->page] + (size_t)entry->y * page_stride + (size_t)entry->x * set->bytes_per_pixel, page_stride);
                entry->page = page_index;
                entry->x = x;
                entry->y = y;
            }
            for (uint32_t page_index = 0; page_index < old_count; page_index++)
            {
                free(state->allocator, old_pixels[page_index], page_bytes);
            }
            while (set->pages.length && list_last(&set->pages)->shelves.length == 0)
            {
                _page_t page = list_pop(&set->pages);
                free(state->allocator, page.pixels, page_bytes);
                list_free(&page.shelves);
            }
            return true;
        }

        // Counted though a set's repack was refused: after one, a live entry *may* stand elsewhere. A refusal leaves the
        // repack owed, and the next compaction does it.
        static void _repack_locked(_text_context_t *state)
        {
            state->repacks++;
            bool coverage = _repack_set_locked(state, &state->coverage, false);
            bool color = _repack_set_locked(state, &state->color, true);
            state->repack_owed = !(coverage && color);
        }

        // **What a set has spent is its shelf rows**: the
        // pages' heights taken by shelves, times their width - read from the shelves, exact. A page of large entries of
        // mixed heights is full of rows long before it is full of pixels: an entry taller than every shelf opens a row
        // of its own, and the rest of that row waits for entries of its height that may never come.
        static uint64_t _rows_spent(const _text_context_t *state, const _page_set_t *set)
        {
            uint64_t spent = 0;
            for (uint32_t page_index = 0; page_index < set->pages.length; page_index++)
            {
                spent += (uint64_t)set->pages.data[page_index].next_shelf_y * (uint64_t)state->page_size;
            }
            return spent;
        }

        struct _age_item_t
        {
            uint32_t frame, entry;
        };

        static int _compare_age_items(const void *first_pointer, const void *second_pointer)
        {
            const _age_item_t *first = (const _age_item_t *)first_pointer;
            const _age_item_t *second = (const _age_item_t *)second_pointer;
            if (first->frame != second->frame)
            {
                return first->frame < second->frame ? -1 : 1;
            }
            return first->entry < second->entry ? -1 : (first->entry > second->entry ? 1 : 0);
        }

        // **Room made before it is wanted**. Age alone evicts what nobody drew for
        // ATLAS_EVICTION_FRAMES compactions, and a zoom or a pinch draws every frame at a size it will
        // not draw at again: its bitmaps fill every page long before any is that old, and then every
        // glyph misses. So once the last page has been opened, or an insert found no room, the next
        // compaction evicts oldest first until what is live takes at most half of the room - the room
        // of `page_maximum` pages, not of the pages open - and **never an entry touched in the frame
        // just ended**, which a consumer may be drawing from (an age of one, this compaction having
        // counted itself) - and where several ui contexts draw from it, each compacting at its own
        // begin, never one touched within as many compactions as there are of them.
        // Mutex held; the caller repacks.
        // **One number for when, another for how much**. A set ACTS once its shelf rows take
        // more than half its room - what the packer has spent. Then it EVICTS oldest first only until its live entries'
        // padded area - what they need once repacked tallest-first - is at or under that half, which may be nothing at
        // all; and a set that acted is repacked whether or not anything left it. So a set whose rows are full of
        // stranded shelf ends repacks and has room again, and one whose entries really need more evicts as before.
        // Mutex held; -> whether the set acted, `evicted` counting what left.
        static bool _make_room_set_locked(_text_context_t *state, const _page_set_t *set, bool color, uint32_t *evicted)
        {
            uint64_t page_area = (uint64_t)state->page_size * (uint64_t)state->page_size;
            uint64_t half = (uint64_t)set->maximum * page_area / 2;
            if (_rows_spent(state, set) <= half)
            {
                return false;
            }
            uint64_t used = 0;
            allocator_t *scratch = allocator_temporary();
            _age_item_t *items = allocate_array<_age_item_t>(scratch, state->entries.length ? state->entries.length : 1);
            if (!items)
            {
                set_error("text: atlas: the room to age %u entries was refused: none evicted this compaction", state->entries.length);
                _refused(state);
                return false; // no room made, and nothing repacked: asked again at the next compaction
            }
            uint32_t item_count = 0;
            for (uint32_t index = 0; index < state->entries.length; index++)
            {
                const _entry_t *entry = &state->entries.data[index];
                if (!entry->live || entry->page == NO_PAGE || entry->color != color)
                {
                    continue;
                }
                used += (uint64_t)(entry->width + ENTRY_PADDING) * (uint64_t)(entry->height + ENTRY_PADDING);
                if (state->frame - entry->frame > maximum(state->consumers, 1u))
                {
                    items[item_count++] = {entry->frame, index};
                }
            }
            if (item_count > 1 && used > half)
            {
                qsort(items, item_count, sizeof(_age_item_t), _compare_age_items);
            }
            for (uint32_t item_index = 0; item_index < item_count && used > half; item_index++)
            {
                const _entry_t *entry = &state->entries.data[items[item_index].entry];
                used -= (uint64_t)(entry->width + ENTRY_PADDING) * (uint64_t)(entry->height + ENTRY_PADDING);
                _evict_locked(state, items[item_index].entry);
                (*evicted)++;
            }
            return true;
        }

        // Each set's room made on its own: a page of emoji crowds the color set and never evicts a letter. -> whether
        // either acted.
        static bool _make_room_locked(_text_context_t *state, uint32_t *evicted)
        {
            bool coverage = _make_room_set_locked(state, &state->coverage, false, evicted);
            bool color = _make_room_set_locked(state, &state->color, true, evicted);
            return coverage || color;
        }

        void _consumer(context_t context, bool add)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                return;
            }
            lock(state->mutex);
            if (add)
            {
                state->consumers++;
            }
            else if (state->consumers)
            {
                state->consumers--;
            }
            unlock(state->mutex);
        }

        bool compact(context_t context)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                set_error("text: compact: invalid context");
                return false;
            }
            lock(state->mutex);
            if (state->open_frames)
            {
                unlock(state->mutex);
                return false;
            }
            state->frame++;
            state->said_full = false;
            if (!state->pressure && !state->crowded && !state->repack_owed)
            {
                unlock(state->mutex);
                return true;
            }
            uint32_t evicted = 0;
            for (uint32_t index = 0; index < state->entries.length; index++)
            {
                const _entry_t *entry = &state->entries.data[index];
                if (entry->live && state->frame - entry->frame > ATLAS_EVICTION_FRAMES)
                {
                    _evict_locked(state, index);
                    evicted++;
                }
            }
            bool acted = state->crowded && _make_room_locked(state, &evicted);
            if (evicted || acted || state->repack_owed)
            {
                uint32_t pages_before = state->coverage.pages.length;
                uint32_t color_pages_before = state->color.pages.length;
                _repack_locked(state);
                state->pressure = state->repack_owed;
                log_debug("text: atlas compacted: %u entries evicted, %u pages -> %u, %u color pages -> %u", evicted, pages_before, state->coverage.pages.length, color_pages_before, state->color.pages.length);
            }
            // Crowded still only where what the frame just ended drew fills the room past its half:
            // the next compaction tries again, and nothing it may not evict is evicted.
            state->crowded = state->coverage.pages.length >= state->coverage.maximum || state->color.pages.length >= state->color.maximum;
            unlock(state->mutex);
            return true;
        }

        uint32_t atlas_page_size(context_t context)
        {
            _text_context_t *state = _context(context);
            return state ? state->page_size : 0;
        }

        uint32_t _atlas_entry_maximum(context_t context)
        {
            _text_context_t *state = _context(context);
            return state ? _entry_maximum(state) : 0; // the page size is fixed at create, so no lock
        }

        uint32_t _repack_count(context_t context)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                return 0;
            }
            lock(state->mutex);
            uint32_t count = state->repacks;
            unlock(state->mutex);
            return count;
        }

        uint32_t atlas_page_count(context_t context)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                return 0;
            }
            lock(state->mutex);
            uint32_t count = state->coverage.pages.length;
            unlock(state->mutex);
            return count;
        }

        static const uint8_t *_set_page(_text_context_t *state, const _page_set_t *set, uint32_t page_index, uint64_t *version)
        {
            lock(state->mutex);
            const uint8_t *pixels = nullptr;
            if (page_index < set->pages.length)
            {
                pixels = set->pages.data[page_index].pixels;
                *version = set->pages.data[page_index].version;
            }
            unlock(state->mutex);
            return pixels;
        }

        const uint8_t *atlas_page(context_t context, uint32_t page_index, uint64_t *version)
        {
            _text_context_t *state = _context(context);
            return state ? _set_page(state, &state->coverage, page_index, version) : nullptr;
        }

        uint32_t atlas_color_page_count(context_t context)
        {
            _text_context_t *state = _context(context);
            if (!state)
            {
                return 0;
            }
            lock(state->mutex);
            uint32_t count = state->color.pages.length;
            unlock(state->mutex);
            return count;
        }

        const uint8_t *atlas_color_page(context_t context, uint32_t page_index, uint64_t *version)
        {
            _text_context_t *state = _context(context);
            return state ? _set_page(state, &state->color, page_index, version) : nullptr;
        }
    } // namespace text
} // namespace pyco
