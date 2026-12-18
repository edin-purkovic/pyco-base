// input.cpp - keyboard and mouse state, the controllers, and the OS text input session.

#include "internal.h"
#include <math.h>   // floorf: the text input area in whole pixels
#include <string.h> // strlen, memcpy: a chord's label

namespace pyco
{
    namespace application
    {
        // ---- controllers -----------------------------------------------------------------
        // SDL numbers its buttons and axes from 0 and pyco base reserves 0 for "none", so the two
        // tables are the whole of the translation. Written as tables rather than arithmetic
        // because SDL's paddle order is right, left, right, left - the one place a +1 would be
        // silently wrong.
        static const SDL_GamepadButton _GAMEPAD_BUTTONS[GAMEPAD_BUTTON_COUNT] = {
            SDL_GAMEPAD_BUTTON_INVALID, SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST,
            SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_GUIDE, SDL_GAMEPAD_BUTTON_START,
            SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,
            SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_DOWN,
            SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_MISC1,
            SDL_GAMEPAD_BUTTON_LEFT_PADDLE1, SDL_GAMEPAD_BUTTON_LEFT_PADDLE2, SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1,
            SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2, SDL_GAMEPAD_BUTTON_TOUCHPAD};

        static const SDL_GamepadAxis _GAMEPAD_AXES[GAMEPAD_AXIS_COUNT] = {
            SDL_GAMEPAD_AXIS_INVALID, SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, SDL_GAMEPAD_AXIS_RIGHTX,
            SDL_GAMEPAD_AXIS_RIGHTY, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER};

        static SDL_GamepadButton _sdl_button(gamepad_button_t button)
        {
            uint32_t index = (uint32_t)button;
            return index < GAMEPAD_BUTTON_COUNT ? _GAMEPAD_BUTTONS[index] : SDL_GAMEPAD_BUTTON_INVALID;
        }

        gamepad_button_t _button_from_sdl(SDL_GamepadButton button)
        {
            for (uint32_t index = 1; index < GAMEPAD_BUTTON_COUNT; index++)
            {
                if (_GAMEPAD_BUTTONS[index] == button)
                {
                    return (gamepad_button_t)index;
                }
            }
            return gamepad_button_t::none; // a button pyco base does not name (SDL's misc2..6)
        }

        static SDL_GamepadAxis _sdl_axis(gamepad_axis_t axis)
        {
            uint32_t index = (uint32_t)axis;
            return index < GAMEPAD_AXIS_COUNT ? _GAMEPAD_AXES[index] : SDL_GAMEPAD_AXIS_INVALID;
        }

        gamepad_t _gamepad_by_id(SDL_JoystickID id)
        {
            for (uint32_t position = 0; position < state.gamepad_count; position++)
            {
                uint32_t slot_index = state.gamepad_order[position];
                if (state.gamepads.items[slot_index].id == id)
                {
                    return {handle_make(slot_index, handle_type_t::gamepad, (uint32_t)atomic_load(&state.gamepads.generations[slot_index]))};
                }
            }
            return {};
        }

        gamepad_t _gamepad_add(SDL_JoystickID id)
        {
            if (handle_is_valid(_gamepad_by_id(id).handle))
            {
                return _gamepad_by_id(id); // SDL re-reports a pad it has already added
            }
            if (state.gamepad_count >= MAXIMUM_GAMEPADS)
            {
                log_warn("application: ignoring a controller: already at MAXIMUM_GAMEPADS (%u)", MAXIMUM_GAMEPADS);
                return {};
            }
            SDL_Gamepad *sdl = SDL_OpenGamepad(id);
            if (!sdl)
            {
                log_warn("application: could not open controller %u: %s", (uint32_t)id, SDL_GetError());
                return {};
            }
            handle_t handle = pool_alloc(&state.gamepads);
            gamepad_slot_t *slot = pool_get(&state.gamepads, handle);
            if (!slot)
            {
                SDL_CloseGamepad(sdl);
                return {};
            }
            slot->sdl = sdl;
            slot->id = id;
            state.gamepad_order[state.gamepad_count++] = handle_index(handle);
            log_info("application: controller %u connected: %s", (uint32_t)id, SDL_GetGamepadName(sdl) ? SDL_GetGamepadName(sdl) : "unnamed");
            return {handle};
        }

        void _gamepad_remove(SDL_JoystickID id)
        {
            gamepad_t gamepad = _gamepad_by_id(id);
            gamepad_slot_t *slot = _gamepad_slot(gamepad);
            if (!slot)
            {
                return;
            }
            uint32_t slot_index = handle_index(gamepad.handle);
            log_info("application: controller %u disconnected", (uint32_t)id);
            SDL_CloseGamepad(slot->sdl);
            // The order is a list, not a map: closing the gap keeps gamepad_at contiguous.
            uint32_t position = 0;
            while (position < state.gamepad_count && state.gamepad_order[position] != slot_index)
            {
                position++;
            }
            for (uint32_t move = position; move + 1 < state.gamepad_count; move++)
            {
                state.gamepad_order[move] = state.gamepad_order[move + 1];
            }
            if (state.gamepad_count > 0)
            {
                state.gamepad_count--;
            }
            pool_release(&state.gamepads, gamepad.handle); // the generation goes with it: a kept handle is now stale
        }

        void _gamepads_scan()
        {
            int count = 0;
            SDL_JoystickID *ids = SDL_GetGamepads(&count);
            if (!ids)
            {
                return;
            }
            for (int index = 0; index < count; index++)
            {
                _gamepad_add(ids[index]);
            }
            SDL_free(ids);
        }

        void _gamepads_shutdown()
        {
            for (uint32_t position = 0; position < state.gamepad_count; position++)
            {
                gamepad_slot_t *slot = &state.gamepads.items[state.gamepad_order[position]];
                if (slot->sdl)
                {
                    SDL_CloseGamepad(slot->sdl);
                    slot->sdl = nullptr;
                }
            }
            state.gamepad_count = 0;
        }
        bool key_down(window_t window, key_t key)
        {
            window_slot_t *slot = _window_slot(window);
            return slot && (uint32_t)key < KEY_COUNT && slot->key_down[(uint32_t)key];
        }
        bool key_pressed(window_t window, key_t key)
        {
            window_slot_t *slot = _window_slot(window);
            return slot && (uint32_t)key < KEY_COUNT && slot->key_pressed[(uint32_t)key];
        }
        bool key_released(window_t window, key_t key)
        {
            window_slot_t *slot = _window_slot(window);
            return slot && (uint32_t)key < KEY_COUNT && slot->key_released[(uint32_t)key];
        }
        uint32_t modifiers() { return _modifiers_from_sdl(SDL_GetModState()); }

        // ---- chords: the letter, not the position ---------------------------------

        bool chord_pressed(window_t window, key_t key)
        {
            window_slot_t *slot = _window_slot(window);
            return slot && key != key_t::none && (uint32_t)key < KEY_COUNT && slot->chord_pressed[(uint32_t)key];
        }

        key_t _letter_key(uint32_t character)
        {
            uint32_t lower = character >= 'A' && character <= 'Z' ? character + ('a' - 'A') : character;
            return lower >= 'a' && lower <= 'z' ? (key_t)((uint32_t)key_t::a + (lower - 'a')) : key_t::none;
        }

        // The character the layout types at `key`'s position for a chord: macOS's Command layer, else SDL's keycode
        // with `latin_letters` (`key_event` true: the option is applied). 0 for a key that types none; false where no
        // layout could be read, and the position is all there is.
        static bool _chord_character(key_t key, const char *layout, uint32_t *character)
        {
#if defined(__APPLE__)
            bool read = false;
            *character = _apple_command_character(key, layout, &read);
            return read;
#else
            PYCO_UNUSED(layout); // only macOS names a layout: elsewhere SDL's keymap is the platform's rule
            SDL_Keycode code = SDL_GetKeyFromScancode((SDL_Scancode)key, SDL_KMOD_NONE, true);
            *character = (code & SDLK_SCANCODE_MASK) ? 0 : (uint32_t)code;
            return true;
#endif
        }

        static bool _letter_position(key_t key) { return key >= key_t::a && key <= key_t::z; }

        key_t _chord_key(key_t key, const char *layout)
        {
            if (key == key_t::none || (uint32_t)key >= KEY_COUNT)
            {
                return key_t::none;
            }
            uint32_t character = 0;
            if (!_chord_character(key, layout, &character))
            {
                return key; // no layout to read: the position
            }
            key_t letter = _letter_key(character);
            if (letter != key_t::none)
            {
                return letter;
            }
            // A letter's position whose layout types no letter there - AZERTY's key that types "," where US has M - matches
            // no chord: its letter is elsewhere, on the key that types it, and the menu bar matches none on it either.
            // Every other key matches by its position (digits and punctuation).
            return _letter_position(key) ? key_t::none : key;
        }

        // Appends `text` whole where it fits with its 0, and answers false, appending nothing, where it does not: a label
        // never shows a piece cut, nor what comes after a piece left out - "Z" without its "⌘" would name another chord.
        static bool _label_append(char *buffer, size_t size, size_t *length, const char *text)
        {
            size_t bytes = strlen(text);
            if (*length + bytes + 1 > size)
            {
                return false;
            }
            memcpy(buffer + *length, text, bytes);
            *length += bytes;
            buffer[*length] = 0;
            return true;
        }

        // A key with no character, by its name: the platform's glyph on macOS, SDL's name elsewhere. Null for a key with one.
        static const char *_chord_key_name(key_t key)
        {
#if defined(__APPLE__)
            switch (key)
            {
            case key_t::enter:
                return "\u21a9"; // ↩
            case key_t::keypad_enter:
                return "\u2324"; // ⌤
            case key_t::tab:
                return "\u21e5"; // ⇥
            case key_t::space:
                return "Space";
            case key_t::backspace:
                return "\u232b"; // ⌫
            case key_t::delete_key:
                return "\u2326"; // ⌦
            case key_t::escape:
                return "\u238b"; // ⎋
            case key_t::left:
                return "\u2190";
            case key_t::right:
                return "\u2192";
            case key_t::up:
                return "\u2191";
            case key_t::down:
                return "\u2193";
            case key_t::home:
                return "\u2196"; // ↖
            case key_t::end:
                return "\u2198"; // ↘
            case key_t::page_up:
                return "\u21de"; // ⇞
            case key_t::page_down:
                return "\u21df"; // ⇟
            default:
                break;
            }
#endif
            if (key == key_t::space)
            {
                return "Space";
            }
            return nullptr;
        }

        // The label made whole in `whole`, its length answered: 0 where a piece did not fit there.
        static size_t _chord_label_made(key_t key, uint32_t modifiers, const char *layout, char *buffer, size_t size)
        {
            buffer[0] = 0;
            size_t length = 0;
#if defined(__APPLE__)
            const char *control = "\u2303", *alt = "\u2325", *shift = "\u21e7", *super = "\u2318"; // ⌃ ⌥ ⇧ ⌘, the platform's order
#else
            const char *control = "Ctrl+", *alt = "Alt+", *shift = "Shift+", *super = "Super+";
#endif
            if (!_label_append(buffer, size, &length, modifiers & MODIFIER_CONTROL ? control : "") || !_label_append(buffer, size, &length, modifiers & MODIFIER_ALT ? alt : "") ||
                !_label_append(buffer, size, &length, modifiers & MODIFIER_SHIFT ? shift : "") || !_label_append(buffer, size, &length, modifiers & MODIFIER_SUPER ? super : ""))
            {
                return 0;
            }
            if (_letter_position(key))
            {
                char letter[2] = {(char)('A' + ((uint32_t)key - (uint32_t)key_t::a)), 0}; // a chord's letter is its letter, on any layout
                return _label_append(buffer, size, &length, letter) ? length : 0;
            }
            if (const char *name = _chord_key_name(key))
            {
                return _label_append(buffer, size, &length, name) ? length : 0;
            }
            uint32_t character = 0;
            if (key != key_t::none && (uint32_t)key < KEY_COUNT && _chord_character(key, layout, &character) && character >= 0x20 && character != 0x7f)
            {
                char typed[5] = {};
                uint32_t upper = character >= 'a' && character <= 'z' ? character - ('a' - 'A') : character;
                size_t width = pyco::text::encode(upper, typed); // what the layout types at the position: AZERTY's 1 key is "&"
                typed[width] = 0;
                return _label_append(buffer, size, &length, typed) ? length : 0;
            }
            const char *name = SDL_GetScancodeName((SDL_Scancode)key); // F1, Insert, a keypad key
            return _label_append(buffer, size, &length, name && name[0] ? name : "?") ? length : 0;
        }

        size_t _chord_label(key_t key, uint32_t modifiers, const char *layout, char *buffer, size_t size)
        {
            if (!buffer || size == 0)
            {
                return 0;
            }
            // **The whole label or none**: one cut short names another chord, or none - "⌘" alone, "Z" without its "⌘".
            char whole[64];
            size_t length = _chord_label_made(key, modifiers, layout, whole, sizeof(whole));
            if (length + 1 > size)
            {
                buffer[0] = 0;
                return 0;
            }
            memcpy(buffer, whole, length + 1);
            return length;
        }

        size_t chord_label(key_t key, uint32_t modifiers, char *buffer, size_t size) { return _chord_label(key, modifiers, nullptr, buffer, size); }

        vector2_t mouse_position(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            return slot ? slot->mouse_position : vector2_t{};
        }
        vector2_t mouse_delta(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            return slot ? slot->mouse_delta : vector2_t{};
        }
        vector2_t mouse_wheel(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            return slot ? slot->mouse_wheel : vector2_t{};
        }
        bool mouse_down(window_t window, mouse_button_t button)
        {
            window_slot_t *slot = _window_slot(window);
            return slot && (uint32_t)button < MOUSE_BUTTON_COUNT && slot->mouse_down[(uint32_t)button];
        }
        bool mouse_button_held(mouse_button_t button)
        {
            // The OS's live state, not the queue's: a window hit test runs before the queued
            // events are delivered, so this is the only answer that is about *now*.
            uint32_t mask = button == mouse_button_t::left     ? SDL_BUTTON_LMASK
                            : button == mouse_button_t::right  ? SDL_BUTTON_RMASK
                            : button == mouse_button_t::middle ? SDL_BUTTON_MMASK
                            : button == mouse_button_t::x1     ? SDL_BUTTON_X1MASK
                                                               : SDL_BUTTON_X2MASK;
            return (SDL_GetGlobalMouseState(nullptr, nullptr) & mask) != 0;
        }
        bool mouse_pressed(window_t window, mouse_button_t button)
        {
            window_slot_t *slot = _window_slot(window);
            return slot && (uint32_t)button < MOUSE_BUTTON_COUNT && slot->mouse_pressed[(uint32_t)button];
        }
        bool mouse_released(window_t window, mouse_button_t button)
        {
            window_slot_t *slot = _window_slot(window);
            return slot && (uint32_t)button < MOUSE_BUTTON_COUNT && slot->mouse_released[(uint32_t)button];
        }

        void set_mouse_relative(window_t window, bool enabled)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_SetWindowRelativeMouseMode(slot->sdl, enabled);
            }
        }

        void set_mouse_position(window_t window, vector2_t position)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_WarpMouseInWindow(slot->sdl, position.x, position.y);
            }
        }

        void capture_mouse(window_t window, bool captured)
        {
            if (_window_slot(window)) // SDL captures for the process; the window names the owner
            {
                if (!SDL_CaptureMouse(captured))
                {
                    set_error("capture_mouse: %s", SDL_GetError()); // a refused capture is a drag that stops at the window's edge: say so
                }
            }
        }

        // ---- touch and gestures ----------------------------------------------------------
        // SDL keeps the fingers, so nothing here does. A list of its own would be a second copy
        // to keep in step with the event stream, and an event dropped by a full queue or lost to
        // a focus change would leave it wrong for as long as the process ran.

        static uint32_t _finger_count(bool by_kind, touch_device_t kind)
        {
            int32_t device_count = 0;
            SDL_TouchID *devices = SDL_GetTouchDevices(&device_count);
            if (!devices)
            {
                return 0;
            }
            uint32_t fingers = 0;
            for (int32_t device_index = 0; device_index < device_count; device_index++)
            {
                if (by_kind && _touch_device_from_sdl(devices[device_index]) != kind)
                {
                    continue;
                }
                int32_t count = 0;
                SDL_Finger **down = SDL_GetTouchFingers(devices[device_index], &count);
                if (down)
                {
                    fingers += (uint32_t)count;
                    SDL_free(down);
                }
            }
            SDL_free(devices);
            return fingers;
        }

        uint32_t finger_count()
        {
            return _finger_count(false, touch_device_t::none);
        }
        uint32_t finger_count(touch_device_t device)
        {
            return _finger_count(true, device);
        }

        wheel_gesture_t wheel_gesture()
        {
            const wheel_gesture_state_t &now = state.wheel_gesture;
            return {now.serial, now.touching ? wheel_phase_t::fingers : now.gliding ? wheel_phase_t::glide
                                                                                    : wheel_phase_t::unknown};
        }

        float32_t pinch_scale(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            // A scale is never 0, so a slot no poll has reached yet - and a window that is not
            // one - answers "no pinch" rather than a factor that would collapse whatever it
            // multiplied.
            return slot && slot->pinch_scale > 0.0f ? slot->pinch_scale : 1.0f;
        }
        bool pinching(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            return slot && slot->pinching;
        }

        // ---- text input ----------------------------------------------------------------

        static SDL_Rect _text_input_rect(rectangle_t area)
        {
            SDL_Rect rectangle = {};
            rectangle.x = (int32_t)floorf(area.x);
            rectangle.y = (int32_t)floorf(area.y);
            rectangle.w = (int32_t)floorf(area.width + 0.5f);
            rectangle.h = (int32_t)floorf(area.height + 0.5f);
            return rectangle;
        }

        void start_text_input(window_t window, rectangle_t area)
        {
            window_slot_t *slot = _window_slot(window);
            if (!slot)
            {
                return;
            }
            SDL_Rect rectangle = _text_input_rect(area);
            SDL_SetTextInputArea(slot->sdl, &rectangle, 0);
            if (!SDL_StartTextInput(slot->sdl))
            {
                set_error("start_text_input: %s", SDL_GetError());
            }
        }

        void stop_text_input(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_StopTextInput(slot->sdl);
            }
        }

        void set_text_input_area(window_t window, rectangle_t area)
        {
            window_slot_t *slot = _window_slot(window);
            if (slot)
            {
                SDL_Rect rectangle = _text_input_rect(area);
                SDL_SetTextInputArea(slot->sdl, &rectangle, 0);
            }
        }

        bool text_input_active(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            return slot && SDL_TextInputActive(slot->sdl);
        }

        uint32_t gamepad_count() { return state.gamepad_count; }

        gamepad_t gamepad_at(uint32_t index)
        {
            if (index >= state.gamepad_count)
            {
                return {};
            }
            uint32_t slot_index = state.gamepad_order[index];
            return {handle_make(slot_index, handle_type_t::gamepad, (uint32_t)atomic_load(&state.gamepads.generations[slot_index]))};
        }

        bool gamepad_connected(gamepad_t gamepad) { return _gamepad_slot(gamepad) != nullptr; }

        const char *gamepad_name(gamepad_t gamepad)
        {
            gamepad_slot_t *slot = _gamepad_slot(gamepad);
            const char *name = slot ? SDL_GetGamepadName(slot->sdl) : nullptr;
            return name ? name : "";
        }

        bool gamepad_has_axis(gamepad_t gamepad, gamepad_axis_t axis)
        {
            gamepad_slot_t *slot = _gamepad_slot(gamepad);
            SDL_GamepadAxis which = _sdl_axis(axis);
            return slot && which != SDL_GAMEPAD_AXIS_INVALID && SDL_GamepadHasAxis(slot->sdl, which);
        }

        bool gamepad_has_button(gamepad_t gamepad, gamepad_button_t button)
        {
            gamepad_slot_t *slot = _gamepad_slot(gamepad);
            SDL_GamepadButton which = _sdl_button(button);
            return slot && which != SDL_GAMEPAD_BUTTON_INVALID && SDL_GamepadHasButton(slot->sdl, which);
        }

        float32_t gamepad_axis(gamepad_t gamepad, gamepad_axis_t axis)
        {
            gamepad_slot_t *slot = _gamepad_slot(gamepad);
            SDL_GamepadAxis which = _sdl_axis(axis);
            if (!slot || which == SDL_GAMEPAD_AXIS_INVALID)
            {
                return 0.0f;
            }
            // SDL reports a signed 16-bit value, whose negative end reaches one further from
            // zero than its positive end: dividing by 32767 and clamping is what makes a stick
            // pushed fully left report exactly -1 rather than -1.00003.
            float32_t value = (float32_t)SDL_GetGamepadAxis(slot->sdl, which) / 32767.0f;
            return value < -1.0f ? -1.0f : (value > 1.0f ? 1.0f : value);
        }

        bool gamepad_button_down(gamepad_t gamepad, gamepad_button_t button)
        {
            gamepad_slot_t *slot = _gamepad_slot(gamepad);
            uint32_t index = (uint32_t)button;
            return slot && index < GAMEPAD_BUTTON_COUNT && slot->button_down[index];
        }

        bool gamepad_button_pressed(gamepad_t gamepad, gamepad_button_t button)
        {
            gamepad_slot_t *slot = _gamepad_slot(gamepad);
            uint32_t index = (uint32_t)button;
            return slot && index < GAMEPAD_BUTTON_COUNT && slot->button_pressed[index];
        }

        bool gamepad_button_released(gamepad_t gamepad, gamepad_button_t button)
        {
            gamepad_slot_t *slot = _gamepad_slot(gamepad);
            uint32_t index = (uint32_t)button;
            return slot && index < GAMEPAD_BUTTON_COUNT && slot->button_released[index];
        }

        const char *gamepad_button_label(gamepad_t gamepad, gamepad_button_t button)
        {
            static const char *_POSITIONAL[GAMEPAD_BUTTON_COUNT] = {
                "none", "south", "east", "west", "north", "back", "guide", "start", "left stick", "right stick",
                "left shoulder", "right shoulder", "dpad up", "dpad down", "dpad left", "dpad right", "misc",
                "left paddle 1", "left paddle 2", "right paddle 1", "right paddle 2", "touchpad"};
            uint32_t index = (uint32_t)button;
            if (index >= GAMEPAD_BUTTON_COUNT)
            {
                return "none";
            }
            gamepad_slot_t *slot = _gamepad_slot(gamepad);
            SDL_GamepadButton which = _sdl_button(button);
            if (slot && which != SDL_GAMEPAD_BUTTON_INVALID)
            {
                // What is printed on this pad: "Cross" where another says "A". SDL only has a
                // label for the four face buttons, so everything else falls through to the
                // positional name - which is the right answer for a shoulder or a d-pad anyway.
                switch (SDL_GetGamepadButtonLabel(slot->sdl, which))
                {
                case SDL_GAMEPAD_BUTTON_LABEL_A:
                    return "A";
                case SDL_GAMEPAD_BUTTON_LABEL_B:
                    return "B";
                case SDL_GAMEPAD_BUTTON_LABEL_X:
                    return "X";
                case SDL_GAMEPAD_BUTTON_LABEL_Y:
                    return "Y";
                case SDL_GAMEPAD_BUTTON_LABEL_CROSS:
                    return "Cross";
                case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE:
                    return "Circle";
                case SDL_GAMEPAD_BUTTON_LABEL_SQUARE:
                    return "Square";
                case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE:
                    return "Triangle";
                default:
                    break;
                }
            }
            return _POSITIONAL[index];
        }

        bool gamepad_rumble(gamepad_t gamepad, float32_t low_frequency, float32_t high_frequency, uint32_t milliseconds)
        {
            gamepad_slot_t *slot = _gamepad_slot(gamepad);
            if (!slot)
            {
                return false;
            }
            float32_t low = low_frequency < 0.0f ? 0.0f : (low_frequency > 1.0f ? 1.0f : low_frequency);
            float32_t high = high_frequency < 0.0f ? 0.0f : (high_frequency > 1.0f ? 1.0f : high_frequency);
            return SDL_RumbleGamepad(slot->sdl, (uint16_t)(low * 65535.0f), (uint16_t)(high * 65535.0f), milliseconds);
        }

    } // namespace application
} // namespace pyco
