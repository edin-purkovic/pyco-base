// menu.cpp - the app's own menu bar: its description taken, compared with the last and kept as the table
// the OS's bar is made from and its keys are held by. The bar itself is the platform's (apple.mm); off macOS nothing
// is shown and no key is held.
#include "internal.h"

#include <string.h>

namespace pyco
{
    namespace application
    {
        // **The shape**: what the OS's bar is made of - every menu's title and role, and every item's id, label,
        // shortcut, role and place, submenus included. A change here makes the bar again.
        static uint64_t _menu_items_shape(uint64_t key, const menu_item_t *items, uint32_t count)
        {
            key = hash_combine(key, count);
            for (uint32_t index = 0; items && index < count; index++)
            {
                const menu_item_t &item = items[index];
                key = hash_combine(key, item.separator ? 1u : 0u);
                if (item.separator)
                {
                    continue;
                }
                key = hash_combine(key, item.id);
                key = hash_combine(key, item.label ? hash_fnv1a_64(item.label, strlen(item.label)) : 0);
                key = hash_combine(key, ((uint64_t)item.key << 32) | item.modifiers);
                key = hash_combine(key, (uint64_t)item.role);
                key = _menu_items_shape(key, item.items, item.items ? item.item_count : 0);
            }
            return key;
        }

        // **The state**: what an item shows of the moment - enabled, checked. A change here alone moves the items it
        // touches, where they stand.
        static uint64_t _menu_items_state(uint64_t key, const menu_item_t *items, uint32_t count)
        {
            for (uint32_t index = 0; items && index < count; index++)
            {
                const menu_item_t &item = items[index];
                if (item.separator)
                {
                    continue;
                }
                key = hash_combine(key, (item.disabled ? 1u : 0u) | (item.checked ? 2u : 0u));
                key = _menu_items_state(key, item.items, item.items ? item.item_count : 0);
            }
            return key;
        }

        // How many items the walk meets, submenus' and separators included: the table's length.
        static uint32_t _menu_items_count(const menu_item_t *items, uint32_t count)
        {
            uint32_t total = 0;
            for (uint32_t index = 0; items && index < count; index++)
            {
                total += 1 + (items[index].separator ? 0 : _menu_items_count(items[index].items, items[index].items ? items[index].item_count : 0));
            }
            return total;
        }

        // The table, in the bar's own walk: each item, then its submenu's. `at` walks the table where it is only
        // brought up to date.
        static void _menu_items_entries(const menu_item_t *items, uint32_t count, bool fill, uint32_t *at)
        {
            for (uint32_t index = 0; items && index < count; index++)
            {
                const menu_item_t &item = items[index];
                if (fill)
                {
                    _menu_entry_t entry = {};
                    entry.separator = item.separator;
                    entry.id = item.separator ? 0 : item.id;
                    entry.key = item.separator ? key_t::none : item.key;
                    entry.modifiers = item.separator ? 0 : item.modifiers;
                    entry.role = item.separator ? menu_role_t::none : item.role;
                    list_push(&state.menu_entries, entry);
                }
                _menu_entry_t &entry = state.menu_entries.data[(*at)++];
                entry.disabled = !item.separator && item.disabled;
                entry.checked = !item.separator && item.checked;
                if (!item.separator)
                {
                    _menu_items_entries(item.items, item.items ? item.item_count : 0, fill, at);
                }
            }
        }

        // The ui's answer for Edit's roles: the process's, set once by the ui and asked by the bar (apple.mm).
        static menu_role_hook_t _role_hook = nullptr;

        void _menu_role_hook_set(menu_role_hook_t hook) { _role_hook = hook; }

        bool _menu_role_enabled(menu_role_t role, window_t window)
        {
            switch (role)
            {
            case menu_role_t::undo:
            case menu_role_t::redo:
            case menu_role_t::cut:
            case menu_role_t::copy:
            case menu_role_t::paste:
            case menu_role_t::select_all:
                return !_role_hook || _role_hook(role, window);
            case menu_role_t::none:
            case menu_role_t::about:
            case menu_role_t::settings:
            case menu_role_t::quit:
            case menu_role_t::window:
            case menu_role_t::help:
                return true; // the app's word alone
            }
            return true;
        }

        // **The SDL event a chosen item comes back as**: one type for the process, registered
        // through SDL_RegisterEvents at its first bar that names menus - never at init. A process's first registration is
        // handed exactly SDL_EVENT_USER, and SDL never takes a type back (its count is never reset), so one taken at init
        // took that for every program, and a program's own SDL_EVENT_USER - a library's or a test's - was told as a menu
        // choice. A program with no bar of its own takes no type at all. 0 where SDL has none left: no item is told.
        static uint32_t _menu_event_type()
        {
            static uint32_t registered = 0;
            registered = registered ? registered : SDL_RegisterEvents(1);
            return registered;
        }

        void set_menu_bar(const menu_bar_t &bar)
        {
            PYCO_ASSERT(state.initialized);
            uint32_t menu_count = bar.menus ? bar.menu_count : 0;
            if (menu_count > 0 && !state.menu_event)
            {
                state.menu_event = _menu_event_type(); // the process's, kept past shutdown: its next init's first bar has it again
            }
            uint64_t shape = hash_combine(0x6d656e7573686170ull, menu_count); // "menushap"
            uint64_t now = 0x6d656e7573746174ull;                             // "menustat"
            for (uint32_t index = 0; index < menu_count; index++)
            {
                const menu_t &menu = bar.menus[index];
                shape = hash_combine(shape, menu.title ? hash_fnv1a_64(menu.title, strlen(menu.title)) : 0);
                shape = hash_combine(shape, (uint64_t)menu.role);
                shape = _menu_items_shape(shape, menu.items, menu.items ? menu.item_count : 0);
                now = _menu_items_state(now, menu.items, menu.items ? menu.item_count : 0);
            }
            bool shaped = shape != state.menu_shape || state.menu_set != (menu_count > 0);
            if (!shaped && now == state.menu_state)
            {
                return; // the bar as it stands: nothing touched
            }
            if (shaped)
            {
                // the table's room asked first - the app's items and the platform's own - so a refusal leaves the bar
                // and its table as they were, and the shape untaken: the next call tries again
                uint32_t count = MENU_PLATFORM_ITEMS;
                for (uint32_t index = 0; index < menu_count; index++)
                {
                    count += _menu_items_count(bar.menus[index].items, bar.menus[index].items ? bar.menus[index].item_count : 0);
                }
                if (!state.menu_entries.allocator)
                {
                    list_init(&state.menu_entries, state.allocator);
                }
                if (!list_reserve(&state.menu_entries, count))
                {
                    set_error("application: the menu bar was not made: no room for its %u items", count);
                    return;
                }
                list_clear(&state.menu_entries);
            }
            uint32_t at = 0;
            for (uint32_t index = 0; index < menu_count; index++)
            {
                _menu_items_entries(bar.menus[index].items, bar.menus[index].items ? bar.menus[index].item_count : 0, shaped, &at);
            }
            state.menu_shape = shape;
            state.menu_state = now;
#if defined(__APPLE__)
            if (shaped && menu_count == 0)
            {
                _apple_menu_bar_restore(); // the platform's default, as an app that describes none has
            }
            else if (shaped)
            {
                _apple_menu_bar_build(bar, &state.menu_entries); // the platform's own items appended
            }
            else
            {
                _apple_menu_bar_state(state.menu_entries);
            }
#endif
            state.menu_set = menu_count > 0;
        }

        bool _menu_holds(key_t key, uint32_t modifiers)
        {
#if defined(__APPLE__)
            for (uint32_t index = 0; state.menu_set && key != key_t::none && index < state.menu_entries.length; index++)
            {
                const _menu_entry_t &entry = state.menu_entries.data[index];
                if (entry.key == key && entry.modifiers == modifiers && !entry.separator)
                {
                    return true;
                }
            }
#else
            PYCO_UNUSED(key);       // no bar is shown off macOS: nothing is held from the app
            PYCO_UNUSED(modifiers); // ... with any modifiers
#endif
            return false;
        }

        void _menu_shutdown()
        {
#if defined(__APPLE__)
            if (state.menu_set)
            {
                _apple_menu_bar_restore(); // the bar is the process's and outlives shutdown: the next init finds SDL's
            }
#endif
            state.menu_set = false;
            list_free(&state.menu_entries);
        }
    } // namespace application
} // namespace pyco
