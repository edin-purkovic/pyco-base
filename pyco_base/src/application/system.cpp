// system.cpp - the cursor, message boxes, the clipboard, the application's icon and the system's opener for a link.

#include "internal.h"

#include <string.h> // memcpy
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shlobj.h> // SHParseDisplayName, SHOpenFolderAndSelectItems: reveal_in_file_manager
#endif

namespace pyco
{
    namespace application
    {
        // ---- the system's opener ----------------------------------------------------------

        static _open_url_hook_t g_open_url_hook; // a case's (internal.h); null: SDL's opener
        static void *g_open_url_user_data;

        void _open_url_hook_set(_open_url_hook_t hook, void *user_data)
        {
            g_open_url_hook = hook;
            g_open_url_user_data = user_data;
        }

        // RFC 3986's scheme at the text's start: a letter, then letters, digits, '+', '-' or '.', then ':'. What keeps a
        // text the opener is handed from ever being read as an option (a '-' first) or as a path.
        static bool _begins_with_scheme(string_t url)
        {
            if (url.length == 0 || !((url.data[0] >= 'a' && url.data[0] <= 'z') || (url.data[0] >= 'A' && url.data[0] <= 'Z')))
            {
                return false;
            }
            for (uint32_t index = 1; index < url.length; index++)
            {
                char character = url.data[index];
                if (character == ':')
                {
                    return true;
                }
                bool letter = (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z');
                bool digit = character >= '0' && character <= '9';
                if (!letter && !digit && character != '+' && character != '-' && character != '.')
                {
                    return false;
                }
            }
            return false; // no ':' after it
        }

        bool open_url(string_t url)
        {
            // Refused before anything is handed over, and never said with the text itself: it is a document's, and may be
            // anything - a control character in a log line is one more door.
            if (!url.data || url.length == 0)
            {
                set_error("application: open_url: an empty text opens nothing");
                return false;
            }
            if (url.length > URL_MAXIMUM)
            {
                set_error("application: open_url: %u bytes, past the %u a link may have", url.length, URL_MAXIMUM);
                return false;
            }
            for (uint32_t index = 0; index < url.length; index++)
            {
                uint8_t byte = (uint8_t)url.data[index];
                if (byte == 0)
                {
                    set_error("application: open_url: a zero byte at %u: refused", index);
                    return false;
                }
                if (byte < 0x20 || byte == 0x7F)
                {
                    set_error("application: open_url: a control character (0x%02X) at %u: refused", byte, index);
                    return false;
                }
            }
            if (pyco::text::utf8_valid_end(url, 0) != url.length)
            {
                set_error("application: open_url: not UTF-8 at %u: refused", pyco::text::utf8_valid_end(url, 0));
                return false;
            }
            if (!_begins_with_scheme(url))
            {
                set_error("application: open_url: the text does not begin with a scheme (a letter, then letters, digits, '+', '-' or '.', then ':'): refused");
                return false;
            }
            char *handed = (char *)allocate(allocator_temporary(), (size_t)url.length + 1, 1);
            if (!handed)
            {
                set_error("application: open_url: the room for %u bytes was refused", url.length + 1);
                return false;
            }
            memcpy(handed, url.data, url.length);
            handed[url.length] = 0;
            if (g_open_url_hook)
            {
                return g_open_url_hook(handed, g_open_url_user_data);
            }
            if (!SDL_OpenURL(handed))
            {
                set_error("application: open_url: the system's opener refused it: %s", SDL_GetError());
                return false;
            }
            return true;
        }

        // ---- the file manager's reveal ----------------------------------------------------------------

        bool reveal_in_file_manager(const char *path)
        {
            const char *who = "application::reveal_in_file_manager";
            filesystem::trash_cause_t cause = filesystem::trash_cause_t::none;
            const char *named = filesystem::_system_path_checked(who, path, false, &cause);
            if (!named)
            {
                return false;
            }
#if defined(__APPLE__)
            return _apple_reveal_in_file_manager(named);
#elif defined(_WIN32)
            // **Written and not compiled on the machine this is developed on.** The item's own ID list, handed whole with
            // no children named: the shell opens the folder that holds it and selects it - a folder too, in its parent.
            int wide_count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, named, -1, nullptr, 0);
            wchar_t *wide = wide_count > 0 ? allocate_array<wchar_t>(allocator_temporary(), (size_t)wide_count) : nullptr;
            if (!wide)
            {
                set_error("%s: the path is not UTF-8, or the room for its wide spelling was refused", who);
                return false;
            }
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, named, -1, wide, wide_count);
            HRESULT initialised = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            PIDLIST_ABSOLUTE item = nullptr;
            HRESULT result = SHParseDisplayName(wide, nullptr, &item, 0, nullptr);
            if (SUCCEEDED(result))
            {
                result = SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
                CoTaskMemFree(item);
            }
            if (SUCCEEDED(initialised))
            {
                CoUninitialize();
            }
            if (FAILED(result))
            {
                set_error("%s: the shell refused it (0x%08lX)", who, (unsigned long)result);
                return false;
            }
            return true;
#else
            // **Written and not compiled on the machine this is developed on.** The folder that holds it, opened by the
            // system's opener as a file URL, nothing selected: selecting it is FileManager1's ShowItems, a D-Bus call pyco
            // base has no door for.
            string_t folder = filesystem::path_directory({named, (uint32_t)strlen(named)});
            char *parent = (char *)allocate(allocator_temporary(), (size_t)folder.length + 2, 1);
            size_t uri_capacity = (size_t)folder.length * 3 + 16;
            char *uri = (char *)allocate(allocator_temporary(), uri_capacity, 1);
            if (!parent || !uri)
            {
                set_error("%s: the room for the folder's URL was refused", who);
                return false;
            }
            if (folder.length == 0)
            {
                memcpy(parent, "/", 2); // a name directly under the root
            }
            else
            {
                memcpy(parent, folder.data, folder.length);
                parent[folder.length] = 0;
            }
            if (!filesystem::file_uri(parent, uri, uri_capacity))
            {
                set_error("%s: the folder could not be spelled as a file URL", who);
                return false;
            }
            if (!SDL_OpenURL(uri))
            {
                set_error("%s: the system's opener refused the folder: %s", who, SDL_GetError());
                return false;
            }
            return true;
#endif
        }

        // ---- cursor and message boxes --------------------------------------------------

        void set_cursor(cursor_t cursor)
        {
            uint32_t cursor_index = (uint32_t)cursor < CURSOR_COUNT ? (uint32_t)cursor : 0;
            if (!state.cursors[cursor_index])
            {
                state.cursors[cursor_index] = SDL_CreateSystemCursor((SDL_SystemCursor)cursor_index);
            }
            if (state.cursors[cursor_index])
            {
                SDL_SetCursor(state.cursors[cursor_index]);
            }
        }

        void show_cursor(bool visible)
        {
            if (visible)
            {
                SDL_ShowCursor();
            }
            else
            {
                SDL_HideCursor();
            }
        }

        bool cursor_visible() { return SDL_CursorVisible(); }

        bool show_message_box(window_t window, message_box_t kind, const char *title, const char *message)
        {
            SDL_MessageBoxFlags flags = kind == message_box_t::error ? SDL_MESSAGEBOX_ERROR : kind == message_box_t::warning ? SDL_MESSAGEBOX_WARNING
                                                                                                                             : SDL_MESSAGEBOX_INFORMATION;
            if (!SDL_ShowSimpleMessageBox(flags, title ? title : "", message ? message : "", _sdl_window(window)))
            {
                set_error("show_message_box: %s", SDL_GetError());
                return false;
            }
            return true;
        }

        // ---- the application's icon -------------------------------------------

        bool _icon_make(icon_images_t *icon, const image_t &source, allocator_t *allocator)
        {
            *icon = {};
            uint32_t side = source.width;
            if (!source.pixels || !side || !source.height)
            {
                set_error("application::set_icon: an empty image");
                return false;
            }
            if (source.height != side)
            {
                set_error("application::set_icon: a %u x %u image is not square", source.width, source.height);
                return false;
            }
            bool ok = true;
            for (uint32_t size_index = 0; size_index < MAXIMUM_ICON_IMAGES && ok; size_index++)
            {
                uint32_t size = ICON_SIZES[size_index];
                // Every size the source reaches; under the base, the source itself is the base and
                // takes the place of the first size it does not reach.
                bool as_base = side < ICON_BASE && size >= side;
                if (size > side && !as_base)
                {
                    break;
                }
                // The 1x image is the one made in the 32's place: the source itself where it is
                // smaller (17 to 31), and of one 16 or smaller the only image, the first.
                if (size == ICON_BASE)
                {
                    icon->base = icon->count;
                }
                ok = image_thumbnail(source, as_base ? side : size, allocator, &icon->images[icon->count]);
                icon->count += ok ? 1 : 0;
                if (as_base)
                {
                    break;
                }
            }
            if (!ok)
            {
                set_error("application::set_icon: out of memory for the icon's %u sizes", MAXIMUM_ICON_IMAGES);
                _icon_free(icon);
            }
            return ok;
        }

        void _icon_free(icon_images_t *icon)
        {
            for (uint32_t image_index = 0; image_index < icon->count; image_index++)
            {
                image_free(&icon->images[image_index]);
            }
            *icon = {};
        }

#if !defined(__APPLE__)
        // One image as a surface of SDL's own, its pixels copied in: a window's icon keeps the
        // alternates it was handed by reference, so none may point at pixels that are freed.
        static SDL_Surface *_icon_surface_of(const image_t &image)
        {
            SDL_Surface *surface = SDL_CreateSurface((int)image.width, (int)image.height, SDL_PIXELFORMAT_RGBA32);
            if (!surface)
            {
                return nullptr;
            }
            for (uint32_t row = 0; row < image.height; row++)
            {
                memcpy((uint8_t *)surface->pixels + (size_t)row * (size_t)surface->pitch, image.pixels + (size_t)row * image.width * 4, (size_t)image.width * 4);
            }
            return surface;
        }

        // The base with every other size as an alternate: SDL_SetWindowIcon's 1x and its larger
        // and smaller pictures. Windows and X11 read the base alone (SDL 3.4); Wayland reads all.
        static SDL_Surface *_icon_surface(const icon_images_t &icon)
        {
            SDL_Surface *base = _icon_surface_of(icon.images[icon.base]);
            for (uint32_t image_index = 0; base && image_index < icon.count; image_index++)
            {
                if (image_index == icon.base)
                {
                    continue;
                }
                SDL_Surface *alternate = _icon_surface_of(icon.images[image_index]);
                bool added = alternate && SDL_AddSurfaceAlternateImage(base, alternate);
                SDL_DestroySurface(alternate); // the base holds its own reference
                if (!added)
                {
                    SDL_DestroySurface(base);
                    base = nullptr;
                }
            }
            return base;
        }

        void _icon_apply(SDL_Window *window)
        {
            if (state.icon && !SDL_SetWindowIcon(window, state.icon))
            {
                log_warn("application: a window took no icon: %s", SDL_GetError()); // Wayland without xdg_toplevel_icon_v1: the window is no less a window
            }
        }
#endif

        bool set_icon(const image_t &image)
        {
            PYCO_ASSERT(is_main_thread());
            if (!state.initialized)
            {
                set_error("application::set_icon: before application::init");
                return false;
            }
            icon_images_t icon = {};
            if (!_icon_make(&icon, image, state.allocator)) // an empty or a non-square image, said by it
            {
                return false;
            }
#if defined(__APPLE__)
            bool ok = _apple_set_application_icon(icon.images, icon.count);
#else
            SDL_Surface *surface = _icon_surface(icon);
            bool ok = surface != nullptr;
            if (ok)
            {
                SDL_DestroySurface(state.icon); // the windows that hold it keep their own references
                state.icon = surface;
                for (uint32_t slot_index = 0; slot_index < state.windows.capacity; slot_index++)
                {
                    if (state.windows.items[slot_index].sdl)
                    {
                        _icon_apply(state.windows.items[slot_index].sdl);
                    }
                }
            }
            else
            {
                set_error("application::set_icon: %s", SDL_GetError());
            }
#endif
            _icon_free(&icon);
            return ok;
        }

#if !defined(__APPLE__)
        void _icon_shutdown()
        {
            SDL_DestroySurface(state.icon);
            state.icon = nullptr;
        }
#endif

        // ---- clipboard ---------------------------------------------------------------

        bool set_clipboard_text(const char *text)
        {
            if (!SDL_SetClipboardText(text ? text : ""))
            {
                set_error("set_clipboard_text: %s", SDL_GetError());
                return false;
            }
            return true;
        }

        const char *clipboard_text()
        {
            char *text = SDL_GetClipboardText();
            const char *copy = string_duplicate(allocator_temporary(), text);
            SDL_free(text);
            return copy;
        }

        bool has_clipboard_text() { return SDL_HasClipboardText(); }

        static void _free_clipboard_copy(clipboard_copy_t *copy)
        {
            if (!copy)
            {
                return;
            }
            allocator_t *owner = allocator();
            for (uint32_t index = 0; index < copy->count; index++)
            {
                clipboard_flavor_slot_t *slot = &copy->flavors[index];
                if (slot->mime_type)
                {
                    free(owner, slot->mime_type, strlen(slot->mime_type) + 1);
                }
                if (slot->data)
                {
                    free(owner, slot->data, slot->size + 1); // the bytes and the zero past them, as `_clipboard_terminated` allocated
                }
            }
            free(owner, copy->flavors, sizeof(clipboard_flavor_slot_t) * copy->count);
            free(owner, copy, sizeof(clipboard_copy_t));
        }

        // **Every flavour is held with a zero byte past its bytes**. SDL 3.4.20's
        // Cocoa clipboard asks a copy that offers `text/uri-list` for those bytes inside
        // `SDL_SetClipboardData` itself and reads them as a C string (`SDL_strdup`,
        // SDL_cocoaclipboard.m:103-105, `SetURLsFromTextURIs`), so bytes held exactly sized would
        // be read past their end. The size handed to SDL stays the flavour's own: the zero is
        // never part of what is pasted. Null when the room was refused.
        static void *_clipboard_terminated(allocator_t *owner, const void *bytes, size_t size)
        {
            uint8_t *block = size < SIZE_MAX ? (uint8_t *)allocate(owner, size + 1, 1) : nullptr;
            if (!block)
            {
                return nullptr;
            }
            memcpy(block, bytes, size);
            block[size] = 0;
            return block;
        }

        // **The OS asks from inside `poll()`**, at whatever moment something pastes - which for
        // the lazy form is where the serialisation actually happens. Called once per flavour and
        // not once per ask: `produced` records that the provider was consulted, whatever it
        // answered, so a provider that refused is not asked again and one that answered is not
        // asked to answer twice.
        //
        // It works on the copy it was **registered with**, never on `state.clipboard_copy`: while
        // a replacement is being installed the OS may still be asking the outgoing copy for its
        // promises, and the two must not be confused for one another.
        static const void *SDLCALL _clipboard_provide(void *user_data, const char *mime_type, size_t *size)
        {
            clipboard_copy_t *copy = (clipboard_copy_t *)user_data;
            *size = 0;
            if (!copy || !mime_type)
            {
                return nullptr;
            }
            clipboard_flavor_slot_t *slot = nullptr;
            for (uint32_t index = 0; index < copy->count; index++)
            {
                if (strcmp(copy->flavors[index].mime_type, mime_type) == 0)
                {
                    slot = &copy->flavors[index];
                    break;
                }
            }
            if (!slot)
            {
                return nullptr; // a mime type this copy never offered
            }
            if (!slot->produced && copy->provide)
            {
                slot->produced = true; // before the call, so a provider that asks the clipboard something cannot recurse into producing this same flavour
                void *data = nullptr;
                size_t produced = 0;
                // Into the application's own allocator, not the caller's or a frame's: these
                // bytes have to stay alive until this copy's cleanup runs, which is whenever the
                // clipboard is next replaced or cleared - minutes later, or never.
                if (copy->provide(copy->user_data, slot->mime_type, allocator(), &data, &produced) && data && produced)
                {
                    // Held again with the zero past it: the provider's block is its exact size,
                    // and nothing of ours may ask it to allocate one more.
                    slot->data = _clipboard_terminated(allocator(), data, produced);
                    if (slot->data)
                    {
                        slot->size = produced;
                    }
                    else
                    {
                        set_error("clipboard: the room to hold %zu byte(s) of %s was refused; the flavour is absent", produced, slot->mime_type);
                    }
                    free(allocator(), data, produced);
                }
            }
            if (!slot->data)
            {
                return nullptr; // refused: absent rather than empty, which is a different answer to a paste
            }
            *size = slot->size;
            return slot->data;
        }

        // Hands back the copy this cleanup was registered with - and clears the module's pointer
        // only if that copy is still the live one. SDL fires this from **inside**
        // `SDL_SetClipboardData`, by which time the replacement is already installed.
        static void SDLCALL _clipboard_cleanup(void *user_data)
        {
            clipboard_copy_t *copy = (clipboard_copy_t *)user_data;
            if (state.clipboard_copy == copy)
            {
                state.clipboard_copy = nullptr;
            }
            _free_clipboard_copy(copy);
        }

        // What both forms do. The copy is built whole before SDL is told about it, because the
        // OS may materialise a promise **during** `SDL_SetClipboardData` - macOS asks for every
        // flavour of the item it is writing - and a provider that found a half-built copy would
        // put an empty flavour on the clipboard.
        static bool _stage_clipboard(const char *const *mime_types, const clipboard_flavor_t *flavors, uint32_t count, clipboard_provide_t provide, void *user_data, const char *caller)
        {
            allocator_t *owner = allocator();
            clipboard_copy_t *copy = allocate_struct<clipboard_copy_t>(owner);
            copy->flavors = allocate_array<clipboard_flavor_slot_t>(owner, count);
            memset(copy->flavors, 0, sizeof(clipboard_flavor_slot_t) * count);
            copy->count = count;
            copy->provide = provide;
            copy->user_data = user_data;
            for (uint32_t index = 0; index < count; index++)
            {
                const char *mime_type = flavors ? flavors[index].mime_type : mime_types[index];
                copy->flavors[index].mime_type = string_duplicate(owner, mime_type);
                if (flavors)
                {
                    copy->flavors[index].data = _clipboard_terminated(owner, flavors[index].data, flavors[index].size);
                    copy->flavors[index].size = flavors[index].size;
                    copy->flavors[index].produced = true; // nothing to produce: the eager form is its own provider
                }
            }
            // Live before the call: the outgoing copy's cleanup runs inside it and asks whether
            // it is still the live one, and the answer has to be no.
            state.clipboard_copy = copy;
            // SDL duplicates the mime types it is handed, so this array need not outlive the
            // call - but the copy's own strings must, since they are what an ask is matched
            // against and what SDL duplicates *from*.
            const char **offered = allocate_array<const char *>(allocator_temporary(), count);
            for (uint32_t index = 0; index < count; index++)
            {
                offered[index] = copy->flavors[index].mime_type;
            }
            if (!SDL_SetClipboardData(_clipboard_provide, _clipboard_cleanup, copy, offered, count))
            {
                set_error("%s: %s", caller, SDL_GetError());
                // SDL clears the clipboard itself on one of its failure paths, which fires this
                // copy's own cleanup - so give it back only if that has not already happened.
                if (state.clipboard_copy == copy)
                {
                    state.clipboard_copy = nullptr;
                    _free_clipboard_copy(copy);
                }
                return false;
            }
            return true;
        }

        // Every mime type of one copy has to be distinct, or an ask has two answers and which one
        // the OS gets depends on the order they were written in. Caught here rather than left to
        // the first platform that notices.
        static bool _clipboard_names_valid(const char *const *mime_types, const clipboard_flavor_t *flavors, uint32_t count, const char *caller)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                const char *mime_type = flavors ? flavors[index].mime_type : mime_types[index];
                if (!mime_type || !mime_type[0])
                {
                    set_error("%s: flavour %u has no mime type", caller, index);
                    return false;
                }
                if (flavors && (!flavors[index].data || !flavors[index].size))
                {
                    set_error("%s: flavour %u (%s) has no data; a flavour of no bytes is refused rather than offered as an empty one", caller, index, mime_type);
                    return false;
                }
                for (uint32_t other = 0; other < index; other++)
                {
                    const char *earlier = flavors ? flavors[other].mime_type : mime_types[other];
                    if (strcmp(earlier, mime_type) == 0)
                    {
                        set_error("%s: %s is offered twice; one copy answers each mime type once", caller, mime_type);
                        return false;
                    }
                }
            }
            return true;
        }

        bool set_clipboard_data(const clipboard_flavor_t *flavors, uint32_t count)
        {
            if (!flavors || !count)
            {
                set_error("set_clipboard_data: at least one flavour is required; clear_clipboard empties it");
                return false;
            }
            if (!_clipboard_names_valid(nullptr, flavors, count, "set_clipboard_data"))
            {
                return false;
            }
            return _stage_clipboard(nullptr, flavors, count, nullptr, nullptr, "set_clipboard_data");
        }

        bool set_clipboard_provider(const char *const *mime_types, uint32_t count, clipboard_provide_t provide, void *user_data)
        {
            if (!mime_types || !count || !provide)
            {
                set_error("set_clipboard_provider: mime types and a provider are required; clear_clipboard empties the clipboard");
                return false;
            }
            if (!_clipboard_names_valid(mime_types, nullptr, count, "set_clipboard_provider"))
            {
                return false;
            }
            return _stage_clipboard(mime_types, nullptr, count, provide, user_data, "set_clipboard_provider");
        }

        bool clipboard_data(allocator_t *allocator, const char *mime_type, void **data, size_t *size)
        {
            *data = nullptr;
            *size = 0;
            size_t sdl_size = 0;
            void *sdl_data = SDL_GetClipboardData(mime_type, &sdl_size);
            if (!sdl_data)
            {
                set_error("clipboard_data(%s): %s", mime_type, SDL_GetError());
                return false;
            }
            // **Another program's size, its room asked**: the bytes and a terminator, `sdl_size + 1` in
            // size_t, which only SIZE_MAX itself would wrap - no room to ask for there, said as a refusal is.
            uint8_t *copy = sdl_size < SIZE_MAX ? (uint8_t *)allocate(allocator, sdl_size + 1, 1) : nullptr;
            if (!copy)
            {
                set_error("clipboard_data(%s): the room for %zu byte(s) was refused", mime_type, sdl_size);
                SDL_free(sdl_data);
                return false;
            }
            memcpy(copy, sdl_data, sdl_size);
            copy[sdl_size] = 0;
            SDL_free(sdl_data);
            *data = copy;
            *size = sdl_size;
            return true;
        }

        bool has_clipboard_data(const char *mime_type) { return SDL_HasClipboardData(mime_type); }

        uint32_t clipboard_mime_types(allocator_t *allocator, const char ***out)
        {
            if (out)
            {
                *out = nullptr;
            }
            size_t count = 0;
            char **types = SDL_GetClipboardMimeTypes(&count);
            if (!types || !count)
            {
                // An empty clipboard is a **miss and not a failure**, so it does not go through
                // `set_error` - the same rule a `find` that returns null follows. Asking what is
                // on an empty clipboard is the ordinary case, not a mistake.
                SDL_free(types);
                return 0;
            }
            // One block: the array of pointers followed by the strings they point into, so an
            // arena reclaims the whole answer at once and there is nothing per entry to release.
            size_t bytes = sizeof(const char *) * count;
            for (size_t index = 0; index < count; index++)
            {
                bytes += strlen(types[index]) + 1;
            }
            uint8_t *block = (uint8_t *)allocate(allocator, bytes, alignof(const char *));
            const char **pointers = (const char **)block;
            char *text = (char *)(block + sizeof(const char *) * count);
            for (size_t index = 0; index < count; index++)
            {
                size_t length = strlen(types[index]) + 1;
                memcpy(text, types[index], length);
                pointers[index] = text;
                text += length;
            }
            SDL_free(types);
            if (out)
            {
                *out = pointers;
            }
            return (uint32_t)count;
        }

        void clear_clipboard()
        {
            clipboard_copy_t *copy = state.clipboard_copy;
            if (!copy)
            {
                return; // nothing of ours is on it, and a second clear is not a second cleanup
            }
            SDL_ClearClipboardData(); // runs this copy's cleanup, which is what frees it and clears the pointer
            if (state.clipboard_copy == copy)
            {
                // It did not, which means SDL did not have the callback registered any more. The
                // copy is still ours to give back, and the alternative is leaking it silently.
                state.clipboard_copy = nullptr;
                _free_clipboard_copy(copy);
            }
        }

        void _clipboard_shutdown()
        {
            // Explicit, and before SDL_Quit: the cleanup frees through the application's
            // allocator, so it must not be left to run at whatever point SDL decides to tear the
            // video device down.
            clear_clipboard();
        }

        SDL_Window *_sdl_window(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            return slot ? slot->sdl : nullptr;
        }

    } // namespace application
} // namespace pyco
