// window.cpp - displays, windows and their state, the custom titlebar and the hit test.

#include "internal.h"
#include <math.h> // isfinite: a kept place

namespace pyco
{
    namespace application
    {
        // ---- displays ----------------------------------------------------------------
        // pyco base display indices: 0 is the primary display, the rest follow SDL's order.

        SDL_DisplayID _display_id(uint32_t display_index)
        {
            SDL_DisplayID primary = SDL_GetPrimaryDisplay();
            if (display_index == 0)
            {
                return primary;
            }
            int count = 0;
            SDL_DisplayID *displays = SDL_GetDisplays(&count);
            SDL_DisplayID id = 0;
            uint32_t next_index = 1;
            for (int list_index = 0; list_index < count && !id; list_index++)
            {
                if (displays[list_index] == primary)
                {
                    continue;
                }
                if (next_index++ == display_index)
                {
                    id = displays[list_index];
                }
            }
            SDL_free(displays);
            return id;
        }

        uint32_t _display_index(SDL_DisplayID id)
        {
            SDL_DisplayID primary = SDL_GetPrimaryDisplay();
            if (!id || id == primary)
            {
                return 0;
            }
            int count = 0;
            SDL_DisplayID *displays = SDL_GetDisplays(&count);
            uint32_t result = 0;
            uint32_t next_index = 1;
            for (int list_index = 0; list_index < count && !result; list_index++)
            {
                if (displays[list_index] == primary)
                {
                    continue;
                }
                if (displays[list_index] == id)
                {
                    result = next_index;
                }
                next_index++;
            }
            SDL_free(displays);
            return result;
        }

        void _set_display_stand_in(const display_t *displays, uint32_t count)
        {
            count = displays ? minimum(count, MAXIMUM_STOOD_DISPLAYS) : 0;
            for (uint32_t index = 0; index < count; index++)
            {
                state.stood_displays[index] = displays[index];
            }
            state.stood_display_count = count;
            state.display_stand_in = count > 0;
        }

        uint32_t display_count()
        {
            if (state.display_stand_in)
            {
                return state.stood_display_count;
            }
            int count = 0;
            SDL_DisplayID *displays = SDL_GetDisplays(&count);
            SDL_free(displays);
            return count > 0 ? (uint32_t)count : 0;
        }

        static rectangle_t _rectangle_from_sdl(const SDL_Rect &rect) { return {(float32_t)rect.x, (float32_t)rect.y, (float32_t)rect.w, (float32_t)rect.h}; }

        display_t display(uint32_t display_index)
        {
            display_t info = {};
            if (state.display_stand_in)
            {
                return display_index < state.stood_display_count ? state.stood_displays[display_index] : info;
            }
            SDL_DisplayID id = _display_id(display_index);
            if (!id)
            {
                return info;
            }
            const char *name = SDL_GetDisplayName(id);
            info.name = string_duplicate(allocator_temporary(), name ? name : "");
            SDL_Rect bounds = {};
            if (SDL_GetDisplayBounds(id, &bounds))
            {
                info.bounds = _rectangle_from_sdl(bounds);
            }
            SDL_Rect usable = {};
            if (SDL_GetDisplayUsableBounds(id, &usable))
            {
                info.usable_bounds = _rectangle_from_sdl(usable);
            }
            const SDL_DisplayMode *mode = SDL_GetDesktopDisplayMode(id);
            if (mode)
            {
                info.pixel_density = mode->pixel_density > 0.0f ? mode->pixel_density : 1.0f;
                info.pixel_width = (int32_t)((float32_t)mode->w * info.pixel_density + 0.5f);
                info.pixel_height = (int32_t)((float32_t)mode->h * info.pixel_density + 0.5f);
                info.refresh_rate = mode->refresh_rate;
            }
            float32_t content_scale = SDL_GetDisplayContentScale(id);
            info.content_scale = content_scale > 0.0f ? content_scale : 1.0f;
            info.primary = id == SDL_GetPrimaryDisplay();
            return info;
        }

        window_place_t place_of(rectangle_t rectangle)
        {
            window_place_t place = {};
            place.rectangle = rectangle;
            uint32_t count = display_count();
            vector2_t centre = {rectangle.x + rectangle.width * 0.5f, rectangle.y + rectangle.height * 0.5f};
            uint32_t chosen = count > 0 ? 0 : count; // 0 is the primary display
            for (uint32_t index = 0; index < count; index++)
            {
                rectangle_t on = display(index).bounds;
                if (centre.x >= on.x && centre.y >= on.y && centre.x < on.x + on.width && centre.y < on.y + on.height)
                {
                    chosen = index;
                    break;
                }
            }
            if (chosen < count)
            {
                display_t found = display(chosen);
                snprintf(place.display, sizeof(place.display), "%s", found.name ? found.name : "");
                place.display_bounds = found.bounds;
            }
            return place;
        }

        // **A place kept is a place**: its rectangle and the bounds it was kept against finite, and the
        // rectangle with an area - a file's `nan` or `inf`, or a width of 0, is no place.
        static bool _place_kept(const window_place_t &kept)
        {
            const rectangle_t &at = kept.rectangle;
            const rectangle_t &was = kept.display_bounds;
            bool finite = isfinite(at.x) && isfinite(at.y) && isfinite(at.width) && isfinite(at.height) && isfinite(was.x) && isfinite(was.y) && isfinite(was.width) &&
                          isfinite(was.height);
            return finite && at.width > 0.0f && at.height > 0.0f;
        }

        // Every edge of the rectangle where an integer holds it: what a window is given in.
        static bool _place_holds(const rectangle_t &at)
        {
            const float64_t lowest = (float64_t)INT32_MIN;
            const float64_t highest = (float64_t)INT32_MAX;
            float64_t right = (float64_t)at.x + (float64_t)at.width;
            float64_t bottom = (float64_t)at.y + (float64_t)at.height;
            return at.x >= lowest && at.y >= lowest && right <= highest && bottom <= highest;
        }

        window_place_t place_on_display(const window_place_t &kept)
        {
            uint32_t count = display_count();
            bool kept_place = _place_kept(kept);
            if (count == 0)
            {
                // No display to put it on: as kept where it is a place an integer holds, else no place at all.
                if (kept_place && _place_holds(kept.rectangle))
                {
                    return kept;
                }
                set_error("application: place_on_display: a kept place that is no place (not finite, no area, or past what an integer holds), and no display: none answered");
                return {};
            }
            if (!kept_place)
            {
                // No place: the primary's usable bounds, as for a display that is gone.
                set_error("application: place_on_display: a kept place that is no place (not finite, or no area): the primary display's usable bounds");
                display_t primary = display(0);
                window_place_t place = {};
                place.rectangle = primary.usable_bounds.width > 0.0f ? primary.usable_bounds : primary.bounds;
                snprintf(place.display, sizeof(place.display), "%s", primary.name ? primary.name : "");
                place.display_bounds = primary.bounds;
                return place;
            }
            int32_t chosen = -1;
            for (uint32_t index = 0; index < count; index++)
            {
                display_t candidate = display(index);
                char name[sizeof(kept.display)] = {};
                snprintf(name, sizeof(name), "%s", candidate.name ? candidate.name : "");
                if (strncmp(name, kept.display, sizeof(name)) != 0)
                {
                    continue;
                }
                rectangle_t was = kept.display_bounds;
                bool same = candidate.bounds.x == was.x && candidate.bounds.y == was.y && candidate.bounds.width == was.width && candidate.bounds.height == was.height;
                if (chosen < 0 || same)
                {
                    chosen = (int32_t)index;
                }
            }
            display_t found = display(chosen >= 0 ? (uint32_t)chosen : 0);
            window_place_t place = {};
            rectangle_t rectangle = kept.rectangle;
            rectangle.x += found.bounds.x - kept.display_bounds.x;
            rectangle.y += found.bounds.y - kept.display_bounds.y;
            rectangle_t usable = found.usable_bounds.width > 0.0f ? found.usable_bounds : found.bounds;
            rectangle.width = minimum(rectangle.width, usable.width);
            rectangle.height = minimum(rectangle.height, usable.height);
            rectangle.x = clamp(rectangle.x, usable.x, usable.x + usable.width - rectangle.width);
            rectangle.y = clamp(rectangle.y, usable.y, usable.y + usable.height - rectangle.height);
            place.rectangle = rectangle;
            snprintf(place.display, sizeof(place.display), "%s", found.name ? found.name : "");
            place.display_bounds = found.bounds;
            return place;
        }

        uint32_t window_display(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            return slot ? _display_index(SDL_GetDisplayForWindow(slot->sdl)) : 0;
        }

        // ---- windows -----------------------------------------------------------------

        // SDL rewrites the style mask on fullscreen and border / resizable toggles; the
        // macOS custom titlebar has to be put back afterwards.
        void _apply_custom_titlebar(window_slot_t *slot)
        {
#if defined(__APPLE__)
            // Toggling the full-size content view changes the content size without moving the
            // frame, and SDL only learns sizes from frame changes. So: assert the wanted size
            // under SDL's own style mask (the frame then includes a titlebar), toggle, assert it
            // again (the frame shrinks onto the content). Both steps move the frame, both
            // notify SDL, and the window ends at the size it had before - no drift across
            // fullscreen round trips, where SDL restores the frame under the plain mask.
            bool can_resize = !(SDL_GetWindowFlags(slot->sdl) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED | SDL_WINDOW_MINIMIZED));
            int32_t width = slot->windowed_width, height = slot->windowed_height;
            if (width <= 0 || height <= 0)
            {
                SDL_GetWindowSize(slot->sdl, &width, &height);
            }
            if (can_resize && slot->custom_titlebar)
            {
                SDL_SetWindowSize(slot->sdl, width, height);
            }
            _apple_set_custom_titlebar(slot->sdl, slot->custom_titlebar);
            if (slot->custom_titlebar)
            {
                _apple_set_titlebar_height(slot->sdl, slot->titlebar_height); // AppKit re-lays the buttons out across transitions
            }
            if (can_resize)
            {
                SDL_SetWindowSize(slot->sdl, width, height);
                SDL_GetWindowSize(slot->sdl, &slot->windowed_width, &slot->windowed_height);
            }
#else
            PYCO_UNUSED(slot);
#endif
        }

        window_t make_window(const window_description_t &description)
        {
            PYCO_ASSERT(state.initialized);
            const char *title = description.title ? description.title : "pyco base";
            int32_t width = description.width > 0 ? description.width : 1280;
            int32_t height = description.height > 0 ? description.height : 720;
            handle_t handle = pool_alloc(&state.windows);
            if (!handle_is_valid(handle))
            {
                set_error("make_window: too many windows (MAXIMUM_WINDOWS = %u)", MAXIMUM_WINDOWS);
                return {};
            }
            SDL_DisplayID display_id = _display_id(description.display);
            if (!display_id)
            {
                log_warn("application: display %u not found, using the primary display", description.display);
                display_id = SDL_GetPrimaryDisplay();
            }
            SDL_Window *parent = handle_is_valid(description.parent.handle) ? _sdl_window(description.parent) : nullptr;
            bool borderless = description.borderless;
#if !defined(__APPLE__)
            borderless = borderless || description.custom_titlebar; // no system buttons to keep: the app draws its own
#endif
            SDL_PropertiesID properties = SDL_CreateProperties();
            SDL_SetStringProperty(properties, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title);
            SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, width);
            SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, height);
            SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_X_NUMBER, description.positioned ? description.x : (int64_t)SDL_WINDOWPOS_CENTERED_DISPLAY(display_id));
            SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_Y_NUMBER, description.positioned ? description.y : (int64_t)SDL_WINDOWPOS_CENTERED_DISPLAY(display_id));
            SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, !description.fixed_size);
            SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, !description.no_high_dpi);
            SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, description.fullscreen);
            SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, description.hidden || state.window_stand_in); // a window made shown under a case's stand-in is a show it records and does not carry out
            SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_BORDERLESS_BOOLEAN, borderless);
            SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_MAXIMIZED_BOOLEAN, description.maximized);
            SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_MINIMIZED_BOOLEAN, description.minimized);
            SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_ALWAYS_ON_TOP_BOOLEAN, description.always_on_top);
            SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_TRANSPARENT_BOOLEAN, description.transparent);
            SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_UTILITY_BOOLEAN, description.utility);
            SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_FOCUSABLE_BOOLEAN, !description.not_focusable);
            if (parent)
            {
                SDL_SetPointerProperty(properties, SDL_PROP_WINDOW_CREATE_PARENT_POINTER, parent);
            }
            SDL_Window *sdl = SDL_CreateWindowWithProperties(properties);
            SDL_DestroyProperties(properties);
            if (!sdl)
            {
                set_error("SDL_CreateWindow failed: %s", SDL_GetError());
                pool_release(&state.windows, handle);
                return {};
            }
            window_slot_t *slot = pool_get(&state.windows, handle);
            slot->sdl = sdl;
            slot->id = SDL_GetWindowID(sdl);
            SDL_WindowFlags flags = SDL_GetWindowFlags(sdl);
            slot->has_focus = (flags & SDL_WINDOW_INPUT_FOCUS) != 0;
            slot->mouse_inside = (flags & SDL_WINDOW_MOUSE_FOCUS) != 0;
            slot->no_quit_on_close = description.no_quit_on_close;
            slot->hidden_by_app = description.hidden;
            slot->stood_shown = !description.hidden;
            slot->stood_activated = !description.hidden; // made shown, it is shown as `show` shows one
            slot->custom_titlebar = description.custom_titlebar;
            SDL_GetWindowPosition(sdl, &slot->origin_x, &slot->origin_y); // the origin as the drag between windows reads it: kept in the order its moves come from here on
            if (description.minimum_width > 0 || description.minimum_height > 0)
            {
                SDL_SetWindowMinimumSize(sdl, maximum(description.minimum_width, 0), maximum(description.minimum_height, 0));
            }
            if (slot->custom_titlebar)
            {
                _apply_custom_titlebar(slot);
            }
#if !defined(__APPLE__)
            _icon_apply(sdl); // the application's icon is every window's here; on macOS it is AppKit's, and no window's
#endif
            int32_t pixel_width = 0, pixel_height = 0;
            SDL_GetWindowSizeInPixels(sdl, &pixel_width, &pixel_height);
            log_info("application: window '%s' %dx%d points, %dx%d pixels, content scale %.2f%s", title, width, height, pixel_width, pixel_height, content_scale({handle}), slot->custom_titlebar ? ", custom titlebar" : "");
            return {handle};
        }

        // Whether `ancestor` is above `window`, walked up SDL's own parents - nothing kept.
        static bool _window_below(SDL_Window *window, SDL_Window *ancestor)
        {
            for (SDL_Window *parent = SDL_GetWindowParent(window); parent; parent = SDL_GetWindowParent(parent))
            {
                if (parent == ancestor)
                {
                    return true;
                }
            }
            return false;
        }

        void destroy(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            if (!slot)
            {
                return;
            }
            log_debug("application: destroy window %u begin", handle_index(window.handle));
            _drag_window_gone(window);
            // SDL destroys a window's children with it, so a slot of a window below this one
            // is let go of here as of the window itself - before SDL is asked, while the
            // parents can still be walked - or it would stand on a window that is gone.
            for (uint32_t slot_index = 0; slot_index < state.windows.capacity; slot_index++)
            {
                window_slot_t *below = &state.windows.items[slot_index];
                if (below->sdl && below != slot && _window_below(below->sdl, slot->sdl))
                {
                    window_t child = {handle_make(slot_index, handle_type_t::window, (uint32_t)atomic_load(&state.windows.generations[slot_index]))};
                    _drop_forget(child);
                    _drag_window_gone(child);
                    pool_release(&state.windows, child.handle);
                }
            }
            _drop_forget(window); // a drag from another application over it is over, and what was kept of it is given back
            SDL_DestroyWindow(slot->sdl);
            pool_release(&state.windows, window.handle);
            log_debug("application: destroy window done");
        }

        bool is_valid(window_t window) { return _window_slot(window) != nullptr; }
        uint32_t window_count() { return state.windows.count; }

        window_t focused_window()
        {
            for (uint32_t slot_index = 0; slot_index < state.windows.capacity; slot_index++)
            {
                window_slot_t *slot = &state.windows.items[slot_index];
                if (slot->sdl && slot->has_focus)
                {
                    return {handle_make(slot_index, handle_type_t::window, (uint32_t)atomic_load(&state.windows.generations[slot_index]))};
                }
            }
            return {};
        }

        bool close_requested(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            return slot && slot->close_requested;
        }

        // Hooks are removed by tombstoning, not by compacting. A hook's own callback can remove
        // a hook: jobs' update hook runs the run_on_main queue, and one of those jobs may
        // destroy an audio or ui context, which unhooks it. Compacting with swap-with-last
        // under the dispatch loop moved an unvisited hook into a slot already passed and shrank
        // hook_count underneath, so a hook was skipped or run twice. A tombstone is skipped
        // from the moment it is set - a hook removed mid-dispatch is never called again - and
        // the array is compacted once dispatch is over.

        // ---- per window ------------------------------------------------------------

        void window_size(window_t window, int32_t *width, int32_t *height)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_GetWindowSize(slot->sdl, width, height);
            }
            else
            {
                *width = *height = 0;
            }
        }

        void pixel_size(window_t window, int32_t *width, int32_t *height)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_GetWindowSizeInPixels(slot->sdl, width, height);
            }
            else
            {
                *width = *height = 0;
            }
        }

        float32_t pixel_density(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            float32_t density = slot ? SDL_GetWindowPixelDensity(slot->sdl) : 1.0f;
            return density > 0.0f ? density : 1.0f;
        }

        float32_t content_scale(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            float32_t scale = slot ? SDL_GetDisplayContentScale(SDL_GetDisplayForWindow(slot->sdl)) : 1.0f;
            return scale > 0.0f ? scale : 1.0f;
        }

        float32_t dpi_scale(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            float32_t scale = slot ? SDL_GetWindowDisplayScale(slot->sdl) : 1.0f;
            return scale > 0.0f ? scale : 1.0f;
        }

        void set_title(window_t window, const char *title)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                if (state.window_stand_in)
                {
                    slot->stood_titles++; // counted for a case; a title on a hidden window shows nothing, so it is set too
                }
                SDL_SetWindowTitle(slot->sdl, title);
            }
        }

        bool has_focus(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            return slot && slot->has_focus;
        }

        // ---- window state ------------------------------------------------------------

        void set_size(window_t window, int32_t width, int32_t height)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot && width > 0 && height > 0)
            {
                SDL_SetWindowSize(slot->sdl, width, height);
            }
        }

        void window_position(window_t window, int32_t *x, int32_t *y)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_GetWindowPosition(slot->sdl, x, y);
            }
            else
            {
                *x = *y = 0;
            }
        }

        void set_position(window_t window, int32_t x, int32_t y)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_SetWindowPosition(slot->sdl, x, y);
                if (state.window_stand_in)
                {
                    // the move SDL queues from inside its own call, which no case pumps: told where SDL makes it
                    event_t moved = {};
                    moved.type = event_type_t::window_moved;
                    moved.window = window;
                    int32_t taken_x = 0;
                    int32_t taken_y = 0;
                    SDL_GetWindowPosition(slot->sdl, &taken_x, &taken_y);
                    moved.x = (float32_t)taken_x;
                    moved.y = (float32_t)taken_y;
                    _post_event(moved);
                }
            }
        }

        // ---- the window under a point ----------------------------------------

        // The window of the process the rectangles answer for: the newest whose rectangle holds
        // the point, a newer window opening in front, **`below` left out** - the window a drag
        // moves stands in front of every other, pressed or shown in front not focusable, so "below
        // it" is every window but it (it was "older than it", which an older
        // window dragged over a newer one is not). Every window counted under a case's stand-in,
        // the shown ones on a platform with no question of its own.
        static window_t _window_at_by_rectangles(float32_t x, float32_t y, window_t below)
        {
            window_slot_t *under = _window_slot(below);
            uint32_t found_index = UINT32_MAX;
            SDL_WindowID found_id = 0;
            for (uint32_t slot_index = 0; slot_index < state.windows.capacity; slot_index++)
            {
                window_slot_t *slot = &state.windows.items[slot_index];
                if (!slot->sdl || slot == under || (!state.window_stand_in && (SDL_GetWindowFlags(slot->sdl) & SDL_WINDOW_HIDDEN)))
                {
                    continue;
                }
                int32_t width = 0, height = 0;
                SDL_GetWindowSize(slot->sdl, &width, &height);
                bool inside = x >= (float32_t)slot->origin_x && y >= (float32_t)slot->origin_y && x < (float32_t)(slot->origin_x + width) && y < (float32_t)(slot->origin_y + height);
                if (inside && (found_index == UINT32_MAX || slot->id > found_id))
                {
                    found_index = slot_index;
                    found_id = slot->id;
                }
            }
            if (found_index == UINT32_MAX)
            {
                return {};
            }
            return {handle_make(found_index, handle_type_t::window, (uint32_t)atomic_load(&state.windows.generations[found_index]))};
        }

        window_t _window_at(float32_t x, float32_t y, window_t below)
        {
#if defined(__APPLE__)
            if (!state.window_stand_in)
            {
                // every window but `below`: the front one at the point, and where that is `below`,
                // the one under it there - whichever order the window server keeps them in
                window_slot_t *under = _window_slot(below);
                SDL_Window *found = _apple_window_at(x, y, nullptr);
                if (found && under && found == under->sdl)
                {
                    found = _apple_window_at(x, y, under->sdl);
                }
                return found ? _window_from_sdl_id(SDL_GetWindowID(found)) : window_t{};
            }
#endif
            return _window_at_by_rectangles(x, y, below);
        }

        void _set_window_stand_in(bool stand_in) { state.window_stand_in = stand_in; }
        bool _window_stand_in() { return state.window_stand_in; }

        void center(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            if (!slot)
            {
                return;
            }
            SDL_DisplayID display_id = SDL_GetDisplayForWindow(slot->sdl);
            SDL_SetWindowPosition(slot->sdl, (int32_t)SDL_WINDOWPOS_CENTERED_DISPLAY(display_id), (int32_t)SDL_WINDOWPOS_CENTERED_DISPLAY(display_id));
        }

        void set_minimum_size(window_t window, int32_t width, int32_t height)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_SetWindowMinimumSize(slot->sdl, maximum(width, 0), maximum(height, 0));
            }
        }

        void set_maximum_size(window_t window, int32_t width, int32_t height)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_SetWindowMaximumSize(slot->sdl, maximum(width, 0), maximum(height, 0));
            }
        }

        // The app's word is not written here. SDL sends "shown" inside this call wherever it
        // shows the window (SDL_video.c, SDL_ShowWindow), and the event watch writes the word as
        // that is sent: a line here would be that write a second time. And it would be the one
        // writer ahead of its moment. A child of a hidden window is not shown by this call - SDL
        // keeps it for when its parent is, and says "shown" then - and a platform's show may
        // complete later than the call: there the word would say "on show" under a flag that
        // still says hidden, which reads as a window nobody can see. Cleared by the fact of the
        // window being shown, the word cannot be ahead of it. It stands on two things:
        // SDL_EVENT_WINDOW_SHOWN stays enabled (SDL sends only an enabled event), and the watch
        // is installed, without which `init` fails.
        // Under a case's stand-in `show`, `hide` and `raise` are recorded on the
        // slot and not carried out: a case drives the dock's windows on hidden windows, and nothing
        // may be put on the user's screen by a run nobody watches.
        void show(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot && state.window_stand_in)
            {
                slot->stood_shown = true;
                slot->stood_activated = true; // a real show takes the keyboard
                slot->hidden_by_app = false;  // what the event watch writes as SDL says SHOWN, which a real show sends
            }
            else if (slot)
            {
                SDL_ShowWindow(slot->sdl);
            }
        }

        // **Shown and the keyboard left where it is**: SDL's own hint for a show without
        // activation, set around this one show and put back as it stood - reset where nobody had set it,
        // so a hint of the app's is never left rewritten. SDL reads it inside the show alone
        // (SDL_cocoawindow.m:2762, `Cocoa_ShowWindow`).
        void show_without_activating(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot && state.window_stand_in)
            {
                slot->stood_shown = true;
                slot->stood_activated = false;
                slot->hidden_by_app = false;
            }
            else if (slot)
            {
                bool was_set = SDL_GetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN) != nullptr;
                bool activated = SDL_GetHintBoolean(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, true);
                SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
                SDL_ShowWindow(slot->sdl);
                if (was_set)
                {
                    SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, activated ? "1" : "0");
                }
                else
                {
                    SDL_ResetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN);
                }
            }
        }

        void hide(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                slot->hidden_by_app = true; // the app's word, kept and written before SDL is called: SDL's flag is the OS's hide of the application too
                if (state.window_stand_in)
                {
                    slot->stood_shown = false;
                    return;
                }
                SDL_HideWindow(slot->sdl);
            }
        }

        void raise(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot && state.window_stand_in)
            {
                slot->stood_raised = ++state.stood_raises;
            }
            else if (slot)
            {
                SDL_RaiseWindow(slot->sdl);
            }
        }

        void minimize(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_MinimizeWindow(slot->sdl);
            }
        }

        void maximize(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_MaximizeWindow(slot->sdl);
            }
        }

        void restore(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_RestoreWindow(slot->sdl);
            }
        }

        void set_fullscreen(window_t window, bool fullscreen)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_SetWindowFullscreen(slot->sdl, fullscreen);
            }
        }

        void set_bordered(window_t window, bool bordered)
        {
            window_slot_t *slot = _window_slot(window);
            if (!slot)
            {
                return;
            }
            SDL_SetWindowBordered(slot->sdl, bordered);
            if (slot->custom_titlebar)
            {
                _apply_custom_titlebar(slot);
            }
        }

        void set_resizable(window_t window, bool resizable)
        {
            window_slot_t *slot = _window_slot(window);
            if (!slot)
            {
                return;
            }
            SDL_SetWindowResizable(slot->sdl, resizable);
            if (slot->custom_titlebar)
            {
                _apply_custom_titlebar(slot);
            }
        }

        void set_always_on_top(window_t window, bool always_on_top)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_SetWindowAlwaysOnTop(slot->sdl, always_on_top);
            }
        }

        void set_opacity(window_t window, float32_t opacity)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_SetWindowOpacity(slot->sdl, clamp(opacity, 0.0f, 1.0f));
            }
        }

        void set_focusable(window_t window, bool focusable)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_SetWindowFocusable(slot->sdl, focusable);
            }
        }

        void flash(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_FlashWindow(slot->sdl, SDL_FLASH_UNTIL_FOCUSED);
            }
        }

        static bool _window_flag(window_t window, SDL_WindowFlags flag)
        {
            window_slot_t *slot = _window_slot(window);
            return slot && (_window_flags(slot) & flag) != 0;
        }
        // **A window's flags, as the library reads them**: SDL's - but under a
        // case's stand-in, hidden as the stand-in recorded it, since there `show` and `hide` are
        // recorded and not carried out. One answer for every read of whether a window is on screen
        // that the app or the library decides by; the drag pasteboard's read alone asks SDL, being
        // about the real screen and the user's own last drag.
        SDL_WindowFlags _window_flags(const window_slot_t *slot)
        {
            SDL_WindowFlags flags = SDL_GetWindowFlags(slot->sdl);
            if (state.window_stand_in)
            {
                flags = slot->stood_shown ? (flags & ~(SDL_WindowFlags)SDL_WINDOW_HIDDEN) : (flags | SDL_WINDOW_HIDDEN);
            }
            return flags;
        }
        bool is_visible(window_t window) { return _window_slot(window) && !_window_flag(window, SDL_WINDOW_HIDDEN); }
        bool is_minimized(window_t window) { return _window_flag(window, SDL_WINDOW_MINIMIZED); }
        bool is_maximized(window_t window) { return _window_flag(window, SDL_WINDOW_MAXIMIZED); }
        bool is_fullscreen(window_t window) { return _window_flag(window, SDL_WINDOW_FULLSCREEN); }
        // SDL's flag, of a window that is on show: set at the OS's word that nobody can see it
        // and cleared by every expose. A window the app hid may carry it too - what the OS said
        // of it before it went, or as it went - and is not occluded but hidden.
        bool _flags_occluded(SDL_WindowFlags flags) { return (flags & SDL_WINDOW_OCCLUDED) != 0 && (flags & SDL_WINDOW_HIDDEN) == 0; }
        bool is_occluded(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            return slot && _flags_occluded(_window_flags(slot));
        }
        // On show - the app has it so, whatever SDL's hidden flag says - and nobody can see it:
        // SDL says it is hidden (the OS hid the application: Command-H), minimized or occluded.
        bool _flags_unseen(bool hidden_by_app, SDL_WindowFlags flags) { return !hidden_by_app && (flags & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_OCCLUDED)) != 0; }

        // **Hidden by the app: the app's word of the window, and of every window above it.** A
        // child goes with its parent - SDL hides it with a parent that is hidden, does not show
        // it under one, and brings it back when the parent is shown (SDL_video.c, SDL_HideWindow
        // and SDL_ShowWindow), flagging it hidden meanwhile - so a child under a window the app
        // hid is hidden by the app, through its parent, whatever its own word says: not on
        // show, and not a window the OS took away. Asked of the parents as SDL names them, at
        // the moment it is wanted: nothing of SDL's hierarchy is kept here. A parent that is no
        // window of pyco base's ends the walk.
        bool _hidden_by_app(const window_slot_t *slot)
        {
            while (slot)
            {
                if (slot->hidden_by_app)
                {
                    return true;
                }
                SDL_Window *parent = SDL_GetWindowParent(slot->sdl);
                slot = parent ? _window_slot(_window_from_sdl_id(SDL_GetWindowID(parent))) : nullptr;
            }
            return false;
        }

        bool _window_unseen(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot && state.window_unseen)
            {
                return state.window_unseen(state.activity_inputs_user_data, window); // a case's answer, in the platform's stead
            }
            return slot && _flags_unseen(_hidden_by_app(slot), _window_flags(slot));
        }
        bool is_borderless(window_t window) { return _window_flag(window, SDL_WINDOW_BORDERLESS); }
        bool mouse_inside(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            return slot && slot->mouse_inside;
        }

        // ---- custom titlebar and hit testing -------------------------------------------

        void set_custom_titlebar(window_t window, bool enabled)
        {
            window_slot_t *slot = _window_slot(window);
            if (!slot || slot->custom_titlebar == enabled)
            {
                return;
            }
            slot->custom_titlebar = enabled;
#if defined(__APPLE__)
            _apply_custom_titlebar(slot);
#else
            SDL_SetWindowBordered(slot->sdl, !enabled);
#endif
        }

        void set_titlebar_height(window_t window, float32_t height)
        {
            window_slot_t *slot = _window_slot(window);
            if (!slot)
            {
                return;
            }
            slot->titlebar_height = height > 0.0f ? height : 0.0f;
#if defined(__APPLE__)
            if (slot->custom_titlebar)
            {
                _apple_set_titlebar_height(slot->sdl, slot->titlebar_height);
            }
#endif
        }

        titlebar_metrics_t titlebar_metrics(window_t window)
        {
            titlebar_metrics_t metrics = {};
            window_slot_t *slot = _window_slot(window);
            if (!slot || !slot->custom_titlebar)
            {
                return metrics;
            }
#if defined(__APPLE__)
            if (!(SDL_GetWindowFlags(slot->sdl) & (SDL_WINDOW_BORDERLESS | SDL_WINDOW_FULLSCREEN)))
            {
                _apple_titlebar_metrics(slot->sdl, &metrics.height, &metrics.left_inset);
                metrics.system_buttons = metrics.height > 0.0f;
            }
#endif
            // The app's chosen height wins over the system's: the bar is the app's to draw, and
            // the system buttons were moved to match when it asked.
            if (slot->titlebar_height > 0.0f && metrics.height > 0.0f)
            {
                metrics.height = slot->titlebar_height;
            }
            return metrics;
        }

        static SDL_HitTestResult SDLCALL _hit_test(SDL_Window *sdl, const SDL_Point *point, void *user_data)
        {
            window_slot_t *slot = (window_slot_t *)user_data;
            if (!slot->hit_test || slot->sdl != sdl)
            {
                return SDL_HITTEST_NORMAL;
            }
            window_t window = _window_from_sdl_id(slot->id);
            hit_test_t result = slot->hit_test(window, {(float32_t)point->x, (float32_t)point->y}, slot->hit_test_user_data);
            return (uint32_t)result <= (uint32_t)SDL_HITTEST_RESIZE_LEFT ? (SDL_HitTestResult)(uint32_t)result : SDL_HITTEST_NORMAL;
        }

        bool _hit_test_draggable(SDL_Window *sdl, float32_t x, float32_t y)
        {
            for (uint32_t slot_index = 0; slot_index < state.windows.capacity; slot_index++)
            {
                window_slot_t *slot = &state.windows.items[slot_index];
                if (slot->sdl != sdl)
                {
                    continue;
                }
                if (!slot->hit_test)
                {
                    return false; // nothing declared draggable
                }
                window_t window = _window_from_sdl_id(slot->id);
                return slot->hit_test(window, {x, y}, slot->hit_test_user_data) == hit_test_t::draggable;
            }
            return false;
        }

        SDL_Window *sdl_window(window_t window) { return _sdl_window(window); }

        bool set_hit_test(window_t window, hit_test_callback_t callback, void *user_data)
        {
            window_slot_t *slot = _window_slot(window);
            if (!slot)
            {
                return false;
            }
            slot->hit_test = callback;
            slot->hit_test_user_data = user_data;
            if (!SDL_SetWindowHitTest(slot->sdl, callback ? _hit_test : nullptr, slot))
            {
                set_error("set_hit_test: %s", SDL_GetError());
                slot->hit_test = nullptr;
                return false;
            }
            return true;
        }

    } // namespace application
} // namespace pyco
