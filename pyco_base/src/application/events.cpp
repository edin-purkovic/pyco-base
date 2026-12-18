// events.cpp - SDL's events translated into pyco base's, and the per-window state they write.

#include "internal.h"

namespace pyco
{
    namespace application
    {
        window_t _window_from_sdl_id(SDL_WindowID id)
        {
            for (uint32_t slot_index = 0; slot_index < state.windows.capacity; slot_index++)
            {
                window_slot_t *slot = &state.windows.items[slot_index];
                if (slot->sdl && slot->id == id)
                {
                    return {handle_make(slot_index, handle_type_t::window, (uint32_t)atomic_load(&state.windows.generations[slot_index]))};
                }
            }
            return {};
        }

        // The window a gesture happened in. A finger on a trackpad is on the pad and not on
        // anything drawn, so the OS names no window for it - and macOS names none for a pinch
        // either (Cocoa_HandleMagnify passes null). An event carrying no window is an event no
        // ui context takes, since every one of them filters its own out, so the pointer's window
        // stands in for it: that is where the person is looking and where the wheel from the same
        // pad would have gone. The keyboard's window is the fallback for a pointer over none.
        window_t _gesture_window(SDL_WindowID id)
        {
            if (id)
            {
                return _window_from_sdl_id(id);
            }
            SDL_Window *sdl = SDL_GetMouseFocus();
            if (!sdl)
            {
                sdl = SDL_GetKeyboardFocus();
            }
            return sdl ? _window_from_sdl_id(SDL_GetWindowID(sdl)) : window_t{};
        }

        touch_device_t _touch_device_from_sdl(SDL_TouchID id)
        {
            switch (SDL_GetTouchDeviceType(id))
            {
            case SDL_TOUCH_DEVICE_DIRECT:
                return touch_device_t::direct;
            case SDL_TOUCH_DEVICE_INDIRECT_ABSOLUTE:
                return touch_device_t::indirect_absolute;
            case SDL_TOUCH_DEVICE_INDIRECT_RELATIVE:
                return touch_device_t::indirect_relative;
            default:
                return touch_device_t::none;
            }
        }

        uint32_t _modifiers_from_sdl(SDL_Keymod modifier_state)
        {
            uint32_t modifiers = 0;
            if (modifier_state & SDL_KMOD_SHIFT)
            {
                modifiers |= MODIFIER_SHIFT;
            }
            if (modifier_state & SDL_KMOD_CTRL)
            {
                modifiers |= MODIFIER_CONTROL;
            }
            if (modifier_state & SDL_KMOD_ALT)
            {
                modifiers |= MODIFIER_ALT;
            }
            if (modifier_state & SDL_KMOD_GUI)
            {
                modifiers |= MODIFIER_SUPER;
            }
            return modifiers;
        }

        // **Which kinds end something a consumer is holding**: a key, a button, a finger, a
        // gesture, a pad's button, the pointer in a window, a window's focus and the window itself,
        // a drag from another application. Every kind is said, with no default: the next one added
        // has to be put on one side or the other.
        bool _event_ends(event_type_t type)
        {
            switch (type)
            {
            case event_type_t::key_up:
            case event_type_t::mouse_up:
            case event_type_t::finger_up:
            case event_type_t::finger_canceled:
            case event_type_t::pinch_end:
            case event_type_t::window_focus_lost:
            case event_type_t::window_mouse_left:
            case event_type_t::window_close_requested:
            case event_type_t::quit_requested:
            case event_type_t::gamepad_removed:
            case event_type_t::gamepad_button_up:
            case event_type_t::drop_complete:
            case event_type_t::activity_changed: // what pauses on it holds "we are in front" on its strength, and it is pushed after the drain: at a low cap it can be the event past the cap
                return true;
            case event_type_t::menu_chosen:
            case event_type_t::none:
            case event_type_t::key_down:
            case event_type_t::text_input:
            case event_type_t::text_editing:
            case event_type_t::mouse_move:
            case event_type_t::mouse_down:
            case event_type_t::mouse_wheel:
            case event_type_t::finger_down:
            case event_type_t::finger_move:
            case event_type_t::pinch_begin:
            case event_type_t::pinch_update:
            case event_type_t::window_resized:
            case event_type_t::window_focus_gained:
            case event_type_t::file_dropped:
            case event_type_t::clipboard_updated:
            case event_type_t::window_moved:
            case event_type_t::window_pixel_size_changed:
            case event_type_t::window_scale_changed:
            case event_type_t::window_shown:
            case event_type_t::window_hidden:
            case event_type_t::window_minimized:
            case event_type_t::window_maximized:
            case event_type_t::window_restored:
            case event_type_t::window_mouse_entered:
            case event_type_t::window_fullscreen_entered:
            case event_type_t::window_fullscreen_left:
            case event_type_t::window_display_changed:
            case event_type_t::window_exposed:
            case event_type_t::window_occluded: // nobody can see the window, and everything it holds it holds still: its focus and its buttons are told by their own events
            case event_type_t::display_changed:
            case event_type_t::gamepad_added:
            case event_type_t::gamepad_button_down:
            case event_type_t::drop_begin:
            case event_type_t::drop_position:
            case event_type_t::text_dropped:
                return false;
            }
            return false;
        }

        // **The cap is on what a poll may begin or continue; an event that ends something is
        // always told.** A stalled frame, or six hundred files dropped at once, hands one poll
        // more events than it keeps - and what is given up is a motion, a key going down, a file's
        // name, never the release, the key coming up or the drop being over: a consumer holding
        // something on the strength of an end still to come would hold it for good, its own queue
        // never having filled. So an end goes in past the cap, the list growing for it; SDL's own
        // queue is what bounds that. What follows is that **an end may arrive whose beginning was
        // dropped** - a key_up with no key_down - which a consumer already bears, a key being
        // down before the window had the focus.
        // An SDL event's stamp (SDL_GetTicksNS's clock) moved onto now()'s: its age now, taken from now(). Never after
        // now(), whatever the two clocks' grain.
        static float64_t _event_time(uint64_t stamp)
        {
            float64_t current = now();
            uint64_t ticks = SDL_GetTicksNS();
            if (stamp == 0 || stamp >= ticks)
            {
                return current;
            }
            float64_t age = (float64_t)(ticks - stamp) / 1e9;
            return age < current ? current - age : 0.0;
        }

        void _push_event(const event_t &given)
        {
            event_t event = given;
            if (event.time == 0.0)
            {
                event.time = now(); // one made without a stamp: a program's, the menu bar's, a drop's end
            }
            state.events_told++;
            if (state.events.length >= MAXIMUM_EVENTS_PER_FRAME && !_event_ends(event.type))
            {
                if (!state.events_overflow_warned)
                {
                    log_warn("application: more than %u events in one frame, dropping", MAXIMUM_EVENTS_PER_FRAME);
                    state.events_overflow_warned = true;
                }
                return;
            }
            list_push(&state.events, event);
        }

        // **A window's origin, in the order its moves are queued**: what a point
        // of its later events is added to, to be a desktop point.
        static void _window_moved(const event_t &event)
        {
            if (window_slot_t *slot = _window_slot(event.window))
            {
                slot->origin_x = (int32_t)event.x;
                slot->origin_y = (int32_t)event.y;
            }
        }

        // A pointer event: pushed, and noted for a held drag that crosses windows - before the
        // event's own index where it was kept, before the next one's where the cap gave it up.
        static void _push_pointer_event(const event_t &event)
        {
            uint32_t before = state.events.length;
            _push_event(event);
            _drag_note_pointer(event, state.events.length > before ? before : state.events.length);
        }

        void _post_event(const event_t &event)
        {
            if (event.type == event_type_t::window_moved)
            {
                _window_moved(event);
            }
            bool pointer = event.type == event_type_t::mouse_move || event.type == event_type_t::mouse_down || event.type == event_type_t::mouse_up;
            if (pointer)
            {
                _push_pointer_event(event);
            }
            else
            {
                _push_event(event);
            }
        }

        // ---- the wheel's source ----------------------------------------------------
        // apple.mm's watch hands every wheel event SDL pushes to `_wheel_source_observe`, beside
        // the scroll AppKit is dispatching, and the translation of that event takes what was
        // recorded. A wheel event nothing was recorded for - one a program pushed, one pushed on
        // another thread, every one on a platform with no watch - takes nothing and is unknown.
        //
        // **And how far, where the platform says so in points**. SDL makes
        // a precise scroll's deltas of AppKit's own travel times a tenth, so that ten points of a
        // swipe read as one notch - and a consumer that scrolls a notch's forty-eight points for
        // each scrolled 4.8 points of content for every point the OS asked for. The record
        // carries the travel as AppKit said it, beside the source, and the event hands it on
        // (`event_t::wheel_points_x`, `_y`, and `wheel_has_points`, which says they are there:
        // zero is a distance like any other). Nothing above `application` knows SDL's scale.

        wheel_source_t _wheel_source_from_appkit(bool precise, bool phase, bool momentum_phase)
        {
            // A wheel that clicks reports none of the three. A trackpad reports precise deltas
            // inside a gesture's phases, a Magic Mouse the same, and momentum is the glide after
            // either: anything carrying one of them is travel, never a step.
            return precise || phase || momentum_phase ? wheel_source_t::continuous : wheel_source_t::notched;
        }

        // ---- a swipe's number ---------------------------------
        // What a wheel event cannot say: which swipe it is part of, and whether the fingers are
        // on the pad or AppKit glides on after them. A swipe's phases are AppKit's, and SDL
        // drops every scroll that travels nowhere - the fingers' touch (`may begin`), their lift
        // (`ended`), a cancel and the glide's end - so they are kept from apple.mm's monitor of
        // every scroll AppKit dispatches, which runs before SDL makes its wheel event of the
        // scroll (apple.mm says the order), and the watch puts the number in hand on the wheel
        // event SDL then makes.

        wheel_gesture_state_t _wheel_gesture_step(wheel_gesture_state_t now, uint32_t phase, uint32_t momentum_phase)
        {
            const uint32_t touching = APPKIT_PHASE_MAY_BEGIN | APPKIT_PHASE_BEGAN | APPKIT_PHASE_CHANGED | APPKIT_PHASE_STATIONARY;
            const uint32_t lifted = APPKIT_PHASE_ENDED | APPKIT_PHASE_CANCELLED;
            const uint32_t gliding = APPKIT_PHASE_BEGAN | APPKIT_PHASE_CHANGED | APPKIT_PHASE_STATIONARY;
            // Fingers come down: a new swipe, wherever they were not down before. A `changed`
            // with no touch before it is a swipe whose beginning was not seen - begun before the
            // monitor was, or in a window of another application - and is a swipe all the same.
            if (phase & touching)
            {
                if (!now.touching)
                {
                    now.serial++;
                }
                now.touching = true;
                now.gliding = false;
            }
            if (phase & lifted)
            {
                now.touching = false;
            }
            // A glide follows the swipe it is the glide of and keeps its number. One with none
            // before it - its swipe's lift seen and nothing else - is still that swipe's: the
            // number stands, and 0 is made 1 so that a glide is never "no swipe".
            if (momentum_phase & gliding)
            {
                now.gliding = true;
                if (now.serial == 0)
                {
                    now.serial = 1;
                }
            }
            if (momentum_phase & lifted)
            {
                now.gliding = false;
            }
            return now;
        }

        void _wheel_gesture_note(uint32_t phase, uint32_t momentum_phase)
        {
            PYCO_ASSERT(is_main_thread());
            state.wheel_gesture = _wheel_gesture_step(state.wheel_gesture, phase, momentum_phase);
        }

        // **SDL 3.4.20's Cocoa_HandleMouseWheel**, mirrored expression for expression and in the
        // same types (CGFloat is a double on every Mac SDL builds for), so the floats are bit for
        // bit the ones on the event: a precise device's points times 0.1f, a wheel's deltas
        // rounded away from zero to whole notches, x negated in both. An SDL bump that changes that
        // function makes every real wheel event miss here and read `unknown` - which looks exactly
        // like the inference this replaced, so nothing fails on its own: examples/input's log is
        // the check, a mouse's wheel logging notched and a trackpad's swipe continuous.
        vector2_t _sdl_wheel_deltas(const appkit_scroll_t &scroll)
        {
            float64_t x = 0.0;
            float64_t y = 0.0;
            if (scroll.precise)
            {
                x = -scroll.scrolling_delta_x * 0.1f;
                y = scroll.scrolling_delta_y * 0.1f;
            }
            else
            {
                x = -scroll.delta_x;
                y = scroll.delta_y;
                if (x > 0)
                {
                    x = ceil(x);
                }
                else if (x < 0)
                {
                    x = floor(x);
                }
                if (y > 0)
                {
                    y = ceil(y);
                }
                else if (y < 0)
                {
                    y = floor(y);
                }
            }
            return {(float32_t)x, (float32_t)y};
        }

        // Bit for bit, and not `==`: a zero's sign is part of what SDL computed, and a program
        // pushing +0 where SDL makes -0 is not SDL.
        static bool _same_bits(float32_t first, float32_t second)
        {
            uint32_t first_bits = 0;
            uint32_t second_bits = 0;
            memcpy(&first_bits, &first, sizeof(first_bits));
            memcpy(&second_bits, &second, sizeof(second_bits));
            return first_bits == second_bits;
        }

        bool _wheel_source_observe(const appkit_scroll_t &scroll, uint64_t timestamp, float32_t x, float32_t y)
        {
            PYCO_ASSERT(is_main_thread() && scroll.identity);
            // **[NSApp currentEvent] is the last event AppKit dequeued, not the one being
            // dispatched**: it stays set after the dispatch is over. So the scroll in hand is the
            // one this wheel event was made from only if SDL has made nothing of it yet - it makes
            // one event of a scroll, at most - and if what SDL makes of it is exactly this event.
            // Without both, a wheel event a program pushes would take the source of whatever
            // scroll came last, and the last scroll of every trackpad gesture is its zero-delta
            // `ended`, which SDL drops and nothing claims.
            if (scroll.identity == state.wheel_scroll_claimed)
            {
                return false;
            }
            vector2_t made = _sdl_wheel_deltas(scroll);
            if (!_same_bits(made.x, x) || !_same_bits(made.y, y))
            {
                return false;
            }
            state.wheel_scroll_claimed = scroll.identity;
            wheel_source_record_t *record = &state.wheel_sources[state.wheel_source_next];
            record->timestamp = timestamp;
            record->source = _wheel_source_from_appkit(scroll.precise, scroll.phase, scroll.momentum_phase);
            // The points are the scroll's own doubles - x negated as SDL negates it, so they are
            // in the deltas' signs - each narrowed once: never the event's deltas times ten,
            // `0.1f` not being a tenth. **And the bit is `hasPreciseScrollingDeltas`, never the
            // source**: a scroll with a phase or a momentum phase and no precise deltas is
            // continuous, and what SDL made of it is `deltaX` / `deltaY` rounded to whole
            // notches, its scrolling delta then being in lines - it carries no points.
            record->has_points = scroll.precise;
            record->points_x = scroll.precise ? (float32_t)-scroll.scrolling_delta_x : 0.0f;
            record->points_y = scroll.precise ? (float32_t)scroll.scrolling_delta_y : 0.0f;
            // Where in a swipe, and which: the scroll's own phases say the first, and the number
            // is the one the monitor has already stepped for this very scroll - the local monitors
            // run in -[NSApplication sendEvent:], and SDL makes the wheel event only after, in the
            // window's dispatch (apple.mm says the order). A scroll with neither phase is no
            // swipe's: a mouse's notch, or a device that says none.
            record->phase = scroll.phase ? wheel_phase_t::fingers : scroll.momentum_phase ? wheel_phase_t::glide
                                                                                          : wheel_phase_t::unknown;
            record->gesture = record->phase != wheel_phase_t::unknown ? state.wheel_gesture.serial : 0;
            state.wheel_source_next = (state.wheel_source_next + 1) % WHEEL_SOURCE_RECORDS;
            return true;
        }

        wheel_source_record_t _wheel_source_take(uint64_t timestamp)
        {
            for (uint32_t record_index = 0; record_index < WHEEL_SOURCE_RECORDS; record_index++)
            {
                wheel_source_record_t *record = &state.wheel_sources[record_index];
                if (record->source != wheel_source_t::unknown && record->timestamp == timestamp)
                {
                    wheel_source_record_t taken = *record; // whole: the source, and the points said with it
                    *record = {};
                    return taken;
                }
            }
            return {}; // nothing recorded: unknown, and no points
        }

        // ---- a drag from another application --------------------
        // SDL's drop events into drag.cpp's calls and application's own events. What SDL 3.4
        // sends (read off its source; `examples/input` logs it for the hand): a begin, which names
        // a window and no position, ahead of the first event of a drag over that window; a
        // position a movement, none while the drag rests; at the drop one more position, then a
        // file an event or the string cut at every carriage return and line feed, a line an
        // event, then a complete; a complete alone where the drag leaves. And **no complete at
        // all for a drop it refuses** - nor a begin for the drag after it, its own "is dropping"
        // still set - which is what the two rules below are for: an event with no begin behind it
        // begins one, and a mouse event that says the drag is over ends it (`_drop_fallback`).

        // The OS drag in hand is over: its text told once, the read and the drop compared
        // (`_drop_end`), and `drop_complete`.
        static void _drop_close()
        {
            drop_state_t *drop = &state.drop;
            if (!drop->in_flight)
            {
                return;
            }
            event_t event = {};
            event.window = drop->window;
            bool text = drop->sent && !drop->late.files && drop->late.size != 0;
            _drop_end();
            log_debug("application: the drag over window %u is over: %s", handle_index(drop->window.handle),
                      !drop->dropped ? "gone" : (drop->agrees ? "dropped, as it was read" : (drop->ahead_applies ? "dropped, and not as it was read" : "dropped")));
            if (text)
            {
                // **Once a drop**, on every platform: the lines SDL sent, joined with a line feed -
                // and the dragged string itself, blank lines and all, where it was read ahead and
                // its lines are those lines.
                event.type = event_type_t::text_dropped;
                event.text = string_duplicate(allocator_temporary(), drop->late.bytes.data);
                _push_event(event);
                event.text = nullptr;
            }
            event.type = event_type_t::drop_complete;
            _push_event(event);
        }

        static void _drop_open(window_t window)
        {
            window_slot_t *slot = _window_slot(window);
            bool gathers = slot && slot->drop_takers != 0; // only for a window some context takes drops on: six hundred paths are not gathered for nobody
            bool applies = false;
#if defined(__APPLE__)
            // **The drag pasteboard outlives the drag that wrote it**, readable by name by a
            // process that was no party to it: read at every begin it hands a pushed begin - a
            // selftest's, at its hidden window - the last thing the person dragged anywhere. So
            // it is read only for a window that is on screen, a hidden one being over no drag,
            // and by its change count (`_drop_board_decide`). Neither is what the drop stands on:
            // the drop is SDL's, always, and what is read here only says early what is coming.
            drop_board_t *board = &state.drop.board;
            board->counted = false;
            if (slot && !(SDL_GetWindowFlags(slot->sdl) & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)))
            {
                board->count = _apple_drag_change_count();
                board->counted = true;
                const char *made = "not read: nothing takes drops on the window";
                if (gathers)
                {
                    switch (_drop_board_decide(*board, board->count))
                    {
                    case drop_read_t::nothing:
                        made = "not read: no drag has written it since the process began, or the one that did was dropped here";
                        break;
                    case drop_read_t::reuse:
                        applies = true;
                        made = "read before at this count: a drag that left and is back";
                        break;
                    case drop_read_t::read:
                        applies = _apple_pasteboard_read(nullptr, &state.drop.ahead);
                        board->read = board->count;
                        board->known = applies;
                        made = applies ? (state.drop.ahead.files ? "read: files" : "read: text") : "read: neither files nor text on it";
                        break;
                    }
                }
                // For the hand, in a debug build: two drags in a row must show two counts, and a
                // drag that leaves the window and comes back one.
                log_debug("application: a drag over window %u, the drag pasteboard at change count %lld - %s", handle_index(window.handle), (long long)board->count, made);
            }
#endif
            _drop_begin_kept(window, gathers, applies);
            event_t event = {};
            event.window = window;
            event.type = event_type_t::drop_begin;
            _push_event(event);
        }

        static void _handle_drop(const SDL_Event &sdl_event)
        {
            window_t window = _window_from_sdl_id(sdl_event.drop.windowID);
            const drop_state_t *drop = &state.drop;
            // SDL's own begin, an event with none behind it, or one for another window than the
            // drag in hand is over: a drag begins, and the one before it - if the OS never said
            // so - is over.
            if (sdl_event.type == SDL_EVENT_DROP_BEGIN || !drop->in_flight || !handle_equals(drop->window.handle, window.handle))
            {
                _drop_close();
                _drop_open(window);
            }
            event_t event = {};
            event.window = window;
            switch (sdl_event.type)
            {
            case SDL_EVENT_DROP_POSITION:
                _drop_move(sdl_event.drop.x, sdl_event.drop.y);
                event.type = event_type_t::drop_position;
                event.x = sdl_event.drop.x;
                event.y = sdl_event.drop.y;
                _push_event(event);
                break;
            case SDL_EVENT_DROP_FILE:
                if (!sdl_event.drop.data)
                {
                    break;
                }
                _drop_file(sdl_event.drop.data);
                event.type = event_type_t::file_dropped;
                event.text = string_duplicate(allocator_temporary(), sdl_event.drop.data);
                event.x = sdl_event.drop.x; // SDL's: the last position it sent, which it keeps for the whole process and not for a window
                event.y = sdl_event.drop.y;
                _push_event(event);
                break;
            case SDL_EVENT_DROP_TEXT:
                if (sdl_event.drop.data)
                {
                    _drop_text(sdl_event.drop.data);
                }
                break;
            case SDL_EVENT_DROP_COMPLETE:
                _drop_close();
                break;
            default:
                break; // the begin: opened above
            }
        }

        // A mouse event for a window an OS drag is over: where it says the drag is over, the drag
        // ends first. The buttons are the OS's own answer, as `titlebar_drag_at` reads it - SDL's
        // queue runs behind it.
        static void _drop_mouse(window_t window, drop_mouse_t kind)
        {
            if (!state.drop.in_flight || !handle_is_valid(window.handle) || !handle_equals(state.drop.window.handle, window.handle))
            {
                return;
            }
            if (_drop_fallback(kind, (uint32_t)SDL_GetGlobalMouseState(nullptr, nullptr)))
            {
                _drop_close();
            }
        }

        // ---- events ----------------------------------------------------------------

        void _handle_event(const SDL_Event &sdl_event)
        {
            event_t event = {};
            event.time = _event_time(sdl_event.common.timestamp);
            // An item of the app's menu bar chosen: pushed from AppKit's action as SDL's own
            // event, so it is told in its place among the keys and clicks around it.
            if (state.menu_event && sdl_event.type == state.menu_event)
            {
                event.type = event_type_t::menu_chosen;
                event.menu_item = (uint64_t)(uintptr_t)sdl_event.user.data1 | ((uint64_t)(uintptr_t)sdl_event.user.data2 << 32);
                event.menu_role = (menu_role_t)sdl_event.user.code;
                event.window = sdl_event.user.windowID ? _window_from_sdl_id(sdl_event.user.windowID) : window_t{};
                _push_event(event);
                return;
            }
            switch (sdl_event.type)
            {
            case SDL_EVENT_CLIPBOARD_UPDATE:
                event.type = event_type_t::clipboard_updated;
                _push_event(event);
                break;

            case SDL_EVENT_QUIT:
                log_debug("application: quit event");
                state.quit_requested = state.quit_requested || !state.app_answers_quit; // the app's to answer, under its flag
                event.type = event_type_t::quit_requested;
                _push_event(event);
                break;

            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            {
                event.window = _window_from_sdl_id(sdl_event.window.windowID);
                window_slot_t *slot = _window_slot(event.window);
                log_debug("application: window close requested (sdl id %u, slot %s)", sdl_event.window.windowID, slot ? "found" : "unknown");
                if (!slot)
                {
                    break;
                }
                slot->close_requested = true;
                event.type = event_type_t::window_close_requested;
                _push_event(event);
                if (!slot->no_quit_on_close)
                {
                    // A close that quits: the loop's end, or under `app_answers_quit` a quit told as
                    // the OS's is - one door for "the person asked to go", whichever way they asked.
                    state.quit_requested = state.quit_requested || !state.app_answers_quit;
                    if (state.app_answers_quit)
                    {
                        event = {};
                        event.type = event_type_t::quit_requested;
                        _push_event(event);
                    }
                }
                break;
            }

            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP:
            {
                uint32_t scancode = (uint32_t)sdl_event.key.scancode;
                event.window = _window_from_sdl_id(sdl_event.key.windowID);
                window_slot_t *slot = _window_slot(event.window);
                if (scancode >= KEY_COUNT || !slot)
                {
                    break;
                }
                bool down = sdl_event.type == SDL_EVENT_KEY_DOWN;
                // **The key a chord matches**: read at the press, from the layout as it then is, and kept to the
                // release - the repeats and the up are the down's, whatever the layout does meanwhile. A repeat or an up of
                // a press this window never saw reads it now.
                key_t chord = slot->chord_key[scancode];
                if ((down && !sdl_event.key.repeat) || !slot->key_down[scancode])
                {
                    chord = _chord_key((key_t)scancode, nullptr);
                    slot->chord_key[scancode] = chord;
                }
                // **A key the menu bar holds is answered once**: SDL is handed every key before
                // AppKit's bar is (SDL_cocoaevents.m, Cocoa_DispatchEvent before -[NSApplication
                // sendEvent:]), and the bar then performs the item itself - so its key down, the repeats
                // and the key up that ends it are told to nobody here. A fresh press is judged by the bar
                // alone, and says so for its repeats and its up (`menu_barred`); a key already down, which
                // the app has been told of, is the app's to its up.
                if (down && !sdl_event.key.repeat)
                {
                    state.menu_barred[scancode] = !slot->key_down[scancode] && _menu_holds(chord, _modifiers_from_sdl(sdl_event.key.mod)); // by the letter, as AppKit matches it
                }
                if (state.menu_barred[scancode])
                {
                    break;
                }
                if (down)
                {
                    if (!slot->key_down[scancode])
                    {
                        slot->key_pressed[scancode] = true;
                        if (chord != key_t::none)
                        {
                            slot->chord_pressed[(uint32_t)chord] = true;
                        }
                    }
                }
                else
                {
                    slot->key_released[scancode] = true;
                }
                slot->key_down[scancode] = down;
                event.type = down ? event_type_t::key_down : event_type_t::key_up;
                event.key = (key_t)scancode;
                event.chord_key = chord;
                event.modifiers = _modifiers_from_sdl(sdl_event.key.mod);
                event.repeat = sdl_event.key.repeat;
                _push_event(event);
                break;
            }

            case SDL_EVENT_KEYMAP_CHANGED:
#if defined(__APPLE__)
                _apple_keymap_changed(); // the next chord reads the layout as it is now
                if (state.menu_set)
                {
                    _apple_menu_bar_keys(state.menu_entries); // a shortcut drawn as the layout's character for its key now
                }
#endif
                break;

            case SDL_EVENT_TEXT_INPUT:
                event.window = _window_from_sdl_id(sdl_event.text.windowID);
                event.type = event_type_t::text_input;
                event.text = string_duplicate(allocator_temporary(), sdl_event.text.text);
                _push_event(event);
                break;

            case SDL_EVENT_TEXT_EDITING:
                event.window = _window_from_sdl_id(sdl_event.edit.windowID);
                event.type = event_type_t::text_editing;
                event.text = string_duplicate(allocator_temporary(), sdl_event.edit.text ? sdl_event.edit.text : "");
                event.start = sdl_event.edit.start;
                event.length = sdl_event.edit.length;
                _push_event(event);
                break;

            case SDL_EVENT_MOUSE_MOTION:
            {
                event.window = _window_from_sdl_id(sdl_event.motion.windowID);
                window_slot_t *slot = _window_slot(event.window);
                if (!slot)
                {
                    break;
                }
                _drop_mouse(event.window, drop_mouse_t::motion);
                slot->mouse_position = {sdl_event.motion.x, sdl_event.motion.y};
                slot->mouse_delta.x += sdl_event.motion.xrel;
                slot->mouse_delta.y += sdl_event.motion.yrel;
                event.type = event_type_t::mouse_move;
                event.x = sdl_event.motion.x;
                event.y = sdl_event.motion.y;
                event.delta_x = sdl_event.motion.xrel;
                event.delta_y = sdl_event.motion.yrel;
                event.modifiers = _modifiers_from_sdl(SDL_GetModState());
                _push_pointer_event(event);
                break;
            }

            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP:
            {
                uint32_t button = sdl_event.button.button;
                event.window = _window_from_sdl_id(sdl_event.button.windowID);
                window_slot_t *slot = _window_slot(event.window);
                if (button >= MOUSE_BUTTON_COUNT || !slot)
                {
                    break;
                }
                bool down = sdl_event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
                _drop_mouse(event.window, down ? drop_mouse_t::press : drop_mouse_t::release);
                if (down)
                {
                    slot->mouse_pressed[button] = true;
                }
                else
                {
                    slot->mouse_released[button] = true;
                }
                slot->mouse_down[button] = down;
                event.type = down ? event_type_t::mouse_down : event_type_t::mouse_up;
                event.button = (mouse_button_t)button;
                event.clicks = sdl_event.button.clicks;
                event.x = sdl_event.button.x;
                event.y = sdl_event.button.y;
                event.modifiers = _modifiers_from_sdl(SDL_GetModState());
                _push_pointer_event(event);
                break;
            }

            case SDL_EVENT_MOUSE_WHEEL:
            {
                wheel_source_record_t made = _wheel_source_take(sdl_event.wheel.timestamp); // taken whatever follows, so the ring holds only events still to come
                event.wheel_source = made.source;
                event.wheel_has_points = made.has_points;
                event.wheel_points_x = made.points_x;
                event.wheel_points_y = made.points_y;
                event.wheel_phase = made.phase;
                event.wheel_gesture = made.gesture;
                event.window = _window_from_sdl_id(sdl_event.wheel.windowID);
                window_slot_t *slot = _window_slot(event.window);
                if (!slot)
                {
                    break;
                }
                _drop_mouse(event.window, drop_mouse_t::wheel);
                slot->mouse_wheel.x += sdl_event.wheel.x;
                slot->mouse_wheel.y += sdl_event.wheel.y;
                event.type = event_type_t::mouse_wheel;
                event.delta_x = sdl_event.wheel.x;
                event.delta_y = sdl_event.wheel.y;
                event.x = sdl_event.wheel.mouse_x;
                event.y = sdl_event.wheel.mouse_y;
                event.modifiers = _modifiers_from_sdl(SDL_GetModState());
                _push_event(event);
                break;
            }

            case SDL_EVENT_FINGER_DOWN:
            case SDL_EVENT_FINGER_UP:
            case SDL_EVENT_FINGER_MOTION:
            case SDL_EVENT_FINGER_CANCELED:
            {
                event.window = _gesture_window(sdl_event.tfinger.windowID);
                switch (sdl_event.type)
                {
                case SDL_EVENT_FINGER_DOWN:
                    event.type = event_type_t::finger_down;
                    break;
                case SDL_EVENT_FINGER_UP:
                    event.type = event_type_t::finger_up;
                    break;
                case SDL_EVENT_FINGER_MOTION:
                    event.type = event_type_t::finger_move;
                    break;
                default:
                    event.type = event_type_t::finger_canceled;
                    break;
                }
                event.touch_device_id = (uint64_t)sdl_event.tfinger.touchID;
                event.finger_id = (uint64_t)sdl_event.tfinger.fingerID;
                event.touch_device = _touch_device_from_sdl(sdl_event.tfinger.touchID);
                event.pressure = sdl_event.tfinger.pressure;
                event.modifiers = _modifiers_from_sdl(SDL_GetModState());
                // SDL normalises both kinds of device to [0, 1]. On a `direct` one that is a
                // place on the screen, so it becomes window points like every other position
                // here; on a trackpad it is a place on the **pad**, which no window measures and
                // which is handed over as it came.
                event.x = sdl_event.tfinger.x;
                event.y = sdl_event.tfinger.y;
                event.delta_x = sdl_event.tfinger.dx;
                event.delta_y = sdl_event.tfinger.dy;
                if (event.touch_device == touch_device_t::direct)
                {
                    int32_t width = 0, height = 0;
                    window_size(event.window, &width, &height);
                    // Only a window that resolved can place it. Multiplying by the 0 an unknown
                    // window answers would report every touch at the origin, which is a lie in
                    // the units the rule promises rather than the normalised truth it started as.
                    if (width > 0 && height > 0)
                    {
                        event.x *= (float32_t)width;
                        event.y *= (float32_t)height;
                        event.delta_x *= (float32_t)width;
                        event.delta_y *= (float32_t)height;
                    }
                }
                _push_event(event);
                break;
            }

            case SDL_EVENT_PINCH_BEGIN:
            case SDL_EVENT_PINCH_UPDATE:
            case SDL_EVENT_PINCH_END:
            {
                // Only the begin asks where the gesture is: it belongs to that window until it
                // ends, so its updates cannot be split across two and its end cannot land
                // somewhere else and leave the first window pinching for good.
                if (sdl_event.type == SDL_EVENT_PINCH_BEGIN)
                {
                    // A second begin with no end between is not something the OS does, but a
                    // gesture left in flight is a window that answers `pinching` for good - the
                    // one failure this whole rule exists to prevent - so the previous one is
                    // closed rather than abandoned.
                    window_slot_t *previous = state.pinch_in_flight ? _window_slot(state.pinch_window) : nullptr;
                    if (previous)
                    {
                        previous->pinching = false;
                    }
                    state.pinch_window = _gesture_window(sdl_event.pinch.windowID);
                    state.pinch_in_flight = true;
                }
                // An update or an end with no begin behind it - a gesture already running when
                // the process started, or a replayed event - has nothing to inherit, so it asks.
                event.window = state.pinch_in_flight ? state.pinch_window : _gesture_window(sdl_event.pinch.windowID);
                window_slot_t *slot = _window_slot(event.window);
                // SDL sends 0 on begin and end, which is not a scale at all - anything reading
                // one blindly would collapse. A gesture that has not moved has not scaled, so
                // both say 1, and so does an update the driver hands over as nonsense.
                float32_t scale = sdl_event.type == SDL_EVENT_PINCH_UPDATE && sdl_event.pinch.scale > 0.0f ? sdl_event.pinch.scale : 1.0f;
                if (sdl_event.type == SDL_EVENT_PINCH_BEGIN)
                {
                    event.type = event_type_t::pinch_begin;
                }
                else if (sdl_event.type == SDL_EVENT_PINCH_UPDATE)
                {
                    event.type = event_type_t::pinch_update;
                }
                else
                {
                    event.type = event_type_t::pinch_end;
                }
                event.pinch_scale = scale;
                event.modifiers = _modifiers_from_sdl(SDL_GetModState());
                if (slot)
                {
                    if (event.type == event_type_t::pinch_begin)
                    {
                        slot->pinching = true;
                    }
                    else if (event.type == event_type_t::pinch_end)
                    {
                        slot->pinching = false;
                    }
                    slot->pinch_scale = (slot->pinch_scale > 0.0f ? slot->pinch_scale : 1.0f) * scale;
                }
                if (event.type == event_type_t::pinch_end)
                {
                    state.pinch_window = {};
                    state.pinch_in_flight = false;
                }
                _push_event(event);
                break;
            }

            // Controllers. `gamepad_added` is reported for a pad pyco base managed to open and
            // for no other: a device it could not open is one the app cannot read, so saying it
            // arrived would be a lie the app has no way to check.
            case SDL_EVENT_GAMEPAD_ADDED:
            {
                gamepad_t added = _gamepad_add(sdl_event.gdevice.which);
                if (!handle_is_valid(added.handle))
                {
                    break;
                }
                event.type = event_type_t::gamepad_added;
                event.gamepad = added;
                _push_event(event);
                break;
            }

            case SDL_EVENT_GAMEPAD_REMOVED:
            {
                gamepad_t going = _gamepad_by_id(sdl_event.gdevice.which);
                if (!handle_is_valid(going.handle))
                {
                    break;
                }
                // Reported before the slot is released, so a handler can still ask its name -
                // and the handle in the event is stale by the time the frame's events are read,
                // which is the point: it names which pad went, not one to go on using.
                event.type = event_type_t::gamepad_removed;
                event.gamepad = going;
                _push_event(event);
                _gamepad_remove(sdl_event.gdevice.which);
                break;
            }

            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            case SDL_EVENT_GAMEPAD_BUTTON_UP:
            {
                gamepad_t pad = _gamepad_by_id(sdl_event.gbutton.which);
                gamepad_slot_t *slot = _gamepad_slot(pad);
                gamepad_button_t button = _button_from_sdl((SDL_GamepadButton)sdl_event.gbutton.button);
                if (!slot || button == gamepad_button_t::none)
                {
                    break;
                }
                bool down = sdl_event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                uint32_t index = (uint32_t)button;
                slot->button_down[index] = down;
                (down ? slot->button_pressed : slot->button_released)[index] = true;
                event.type = down ? event_type_t::gamepad_button_down : event_type_t::gamepad_button_up;
                event.gamepad = pad;
                event.gamepad_button = button;
                _push_event(event);
                break;
            }

            case SDL_EVENT_WINDOW_RESIZED:
            {
                event.window = _window_from_sdl_id(sdl_event.window.windowID);
                window_slot_t *slot = _window_slot(event.window);
                if (slot && !slot->in_fullscreen && !slot->in_maximized)
                {
                    slot->windowed_width = sdl_event.window.data1;
                    slot->windowed_height = sdl_event.window.data2;
                }
                event.type = event_type_t::window_resized;
                event.width = sdl_event.window.data1;
                event.height = sdl_event.window.data2;
                _push_event(event);
                break;
            }

            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                event.window = _window_from_sdl_id(sdl_event.window.windowID);
                event.type = event_type_t::window_pixel_size_changed;
                event.width = sdl_event.window.data1;
                event.height = sdl_event.window.data2;
                _push_event(event);
                break;

            case SDL_EVENT_WINDOW_MOVED:
                event.window = _window_from_sdl_id(sdl_event.window.windowID);
                event.type = event_type_t::window_moved;
                event.x = (float32_t)sdl_event.window.data1;
                event.y = (float32_t)sdl_event.window.data2;
                _window_moved(event);
                _push_event(event);
                break;

            case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
                event.window = _window_from_sdl_id(sdl_event.window.windowID);
                event.type = event_type_t::window_scale_changed;
                event.scale = content_scale(event.window);
                _push_event(event);
                break;

            case SDL_EVENT_WINDOW_SHOWN:
            case SDL_EVENT_WINDOW_HIDDEN:
            case SDL_EVENT_WINDOW_MINIMIZED:
            case SDL_EVENT_WINDOW_MAXIMIZED:
            case SDL_EVENT_WINDOW_RESTORED:
            case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
            case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
                event.window = _window_from_sdl_id(sdl_event.window.windowID);
                if (window_slot_t *slot = _window_slot(event.window))
                {
                    if (sdl_event.type == SDL_EVENT_WINDOW_MAXIMIZED)
                    {
                        slot->in_maximized = true;
                    }
                    if (sdl_event.type == SDL_EVENT_WINDOW_RESTORED)
                    {
                        slot->in_maximized = false;
                    }
                    if (sdl_event.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN)
                    {
                        slot->in_fullscreen = true;
                    }
                }
                event.type = sdl_event.type == SDL_EVENT_WINDOW_SHOWN ? event_type_t::window_shown : sdl_event.type == SDL_EVENT_WINDOW_HIDDEN         ? event_type_t::window_hidden
                                                                                                 : sdl_event.type == SDL_EVENT_WINDOW_MINIMIZED        ? event_type_t::window_minimized
                                                                                                 : sdl_event.type == SDL_EVENT_WINDOW_MAXIMIZED        ? event_type_t::window_maximized
                                                                                                 : sdl_event.type == SDL_EVENT_WINDOW_RESTORED         ? event_type_t::window_restored
                                                                                                 : sdl_event.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN ? event_type_t::window_fullscreen_entered
                                                                                                                                                       : event_type_t::window_display_changed;
                _push_event(event);
                break;

            // Whether anybody can see the window, as the OS says it and unfiltered: an event is
            // the OS's word, and the question - `is_occluded` - is pyco base's. An expose is told
            // whatever its data1: a live tick's (application.cpp) was a frame where `run` could
            // call one, and is this where it could not.
            case SDL_EVENT_WINDOW_EXPOSED:
            case SDL_EVENT_WINDOW_OCCLUDED:
                event.window = _window_from_sdl_id(sdl_event.window.windowID);
                event.type = sdl_event.type == SDL_EVENT_WINDOW_EXPOSED ? event_type_t::window_exposed : event_type_t::window_occluded;
                _push_event(event);
                break;

            case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
            {
                event.window = _window_from_sdl_id(sdl_event.window.windowID);
                window_slot_t *slot = _window_slot(event.window);
                if (slot)
                {
                    slot->in_fullscreen = false;
                }
                if (slot && slot->custom_titlebar)
                {
                    _apply_custom_titlebar(slot); // SDL restored the windowed style mask
                }
                event.type = event_type_t::window_fullscreen_left;
                _push_event(event);
                break;
            }

            case SDL_EVENT_WINDOW_MOUSE_ENTER:
            case SDL_EVENT_WINDOW_MOUSE_LEAVE:
            {
                event.window = _window_from_sdl_id(sdl_event.window.windowID);
                window_slot_t *slot = _window_slot(event.window);
                if (!slot)
                {
                    break;
                }
                slot->mouse_inside = sdl_event.type == SDL_EVENT_WINDOW_MOUSE_ENTER;
                event.type = slot->mouse_inside ? event_type_t::window_mouse_entered : event_type_t::window_mouse_left;
                _push_event(event);
                break;
            }

            case SDL_EVENT_DISPLAY_ADDED:
            case SDL_EVENT_DISPLAY_REMOVED:
            case SDL_EVENT_DISPLAY_MOVED:
            case SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED:
            case SDL_EVENT_DISPLAY_CONTENT_SCALE_CHANGED:
            case SDL_EVENT_DISPLAY_USABLE_BOUNDS_CHANGED:
                event.type = event_type_t::display_changed;
                _push_event(event);
                break;

            case SDL_EVENT_WINDOW_FOCUS_GAINED:
            case SDL_EVENT_WINDOW_FOCUS_LOST:
            {
                event.window = _window_from_sdl_id(sdl_event.window.windowID);
                window_slot_t *slot = _window_slot(event.window);
                if (!slot)
                {
                    break;
                }
                bool gained = sdl_event.type == SDL_EVENT_WINDOW_FOCUS_GAINED;
                slot->has_focus = gained;
                if (!gained)
                {
                    memset(slot->key_down, 0, sizeof(slot->key_down)); // no stuck keys
                    memset(slot->mouse_down, 0, sizeof(slot->mouse_down));
                }
                event.type = gained ? event_type_t::window_focus_gained : event_type_t::window_focus_lost;
                _push_event(event);
                break;
            }

            case SDL_EVENT_DROP_BEGIN:
            case SDL_EVENT_DROP_POSITION:
            case SDL_EVENT_DROP_FILE:
            case SDL_EVENT_DROP_TEXT:
            case SDL_EVENT_DROP_COMPLETE:
                _handle_drop(sdl_event);
                break;

            default:
                break;
            }
        }

        uint32_t event_count() { return state.events.length; }
        const event_t *events() { return state.events.data; }

    } // namespace application
} // namespace pyco
