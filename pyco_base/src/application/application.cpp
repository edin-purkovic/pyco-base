// application.cpp - the process: SDL, the hooks systems register, the loop - its pump, its
// iteration, `poll` and `run`, and a frame while the OS holds the pump - and its time.

#include "internal.h"

#include <stdio.h> // snprintf: rest_describe's list of what a frame had

namespace pyco
{
    namespace application
    {
        // key_t values are USB HID usage IDs, which is exactly what SDL scancodes are.
        static_assert((uint32_t)key_t::a == SDL_SCANCODE_A, "key_t must mirror SDL scancodes");
        static_assert((uint32_t)key_t::z == SDL_SCANCODE_Z, "key_t must mirror SDL scancodes");
        static_assert((uint32_t)key_t::digit_0 == SDL_SCANCODE_0, "key_t must mirror SDL scancodes");
        static_assert((uint32_t)key_t::escape == SDL_SCANCODE_ESCAPE, "key_t must mirror SDL scancodes");
        static_assert((uint32_t)key_t::slash == SDL_SCANCODE_SLASH, "key_t must mirror SDL scancodes");
        static_assert((uint32_t)key_t::f12 == SDL_SCANCODE_F12, "key_t must mirror SDL scancodes");
        static_assert((uint32_t)key_t::page_down == SDL_SCANCODE_PAGEDOWN, "key_t must mirror SDL scancodes");
        static_assert((uint32_t)key_t::up == SDL_SCANCODE_UP, "key_t must mirror SDL scancodes");
        static_assert((uint32_t)key_t::keypad_period == SDL_SCANCODE_KP_PERIOD, "key_t must mirror SDL scancodes");
        static_assert((uint32_t)key_t::left_control == SDL_SCANCODE_LCTRL, "key_t must mirror SDL scancodes");
        static_assert((uint32_t)key_t::right_super == SDL_SCANCODE_RGUI, "key_t must mirror SDL scancodes");
        static_assert((uint32_t)mouse_button_t::left == SDL_BUTTON_LEFT && (uint32_t)mouse_button_t::right == SDL_BUTTON_RIGHT, "mouse buttons must mirror SDL");
        static_assert((uint32_t)cursor_t::arrow == SDL_SYSTEM_CURSOR_DEFAULT && (uint32_t)cursor_t::pointer == SDL_SYSTEM_CURSOR_POINTER && (uint32_t)cursor_t::resize_w == SDL_SYSTEM_CURSOR_W_RESIZE && CURSOR_COUNT == SDL_SYSTEM_CURSOR_COUNT, "cursor_t must mirror SDL_SystemCursor");
        static_assert((uint32_t)hit_test_t::draggable == SDL_HITTEST_DRAGGABLE && (uint32_t)hit_test_t::resize_left == SDL_HITTEST_RESIZE_LEFT, "hit_test_t must mirror SDL_HitTestResult");

        application_state_t state;

        // The wake's two words (`_wake`). They are read and written on any thread at any time -
        // before init, while shutdown runs - so they are not in `state`, which init and shutdown
        // write whole. Armed between the two: with no application up a wake touches nothing of
        // the platform's - a jobs context in a console tool hands its main thread a job with no
        // AppKit under it. Asked from when a thread wants a turn until a turn takes it; init
        // does not put it down, an application's first turn being owed and taking it.
        //
        // **What is asked is two facts in the one word**: a turn, and whether a frame is to
        // follow it. Raised together where both are asked and taken together by the turn's one
        // exchange. In two words set one after the other, a turn that came between the two
        // stores would take the first and not the second - a frame asked for, and a turn that
        // drew nothing - and that it cannot happen would be an argument about which store is
        // first, where this is a word that is read whole or not at all.
        static atomic_int32_t g_wake_armed;
        static atomic_int32_t g_wake_asked;
        constexpr int32_t WAKE_TURN = 1;
        constexpr int32_t WAKE_FRAME = 2;

        window_slot_t *_window_slot(window_t window) { return pool_get(&state.windows, window.handle); }
        gamepad_slot_t *_gamepad_slot(gamepad_t gamepad) { return pool_get(&state.gamepads, gamepad.handle); }
        // ---- lifecycle -------------------------------------------------------------

        bool init(const description_t &description)
        {
            PYCO_ASSERT(!state.initialized);
            _sdl_assertions_install(); // before any SDL call: an SDL assertion is said, never SDL's box
            // The drag session is the one part of this module a process uses without init - a
            // headless ui begins it on the default allocator - so one still held is given back to
            // that allocator before the state it lives in is reset. Its serials are the process's
            // and are never handed out twice, so the count survives the reset.
            _drag_shutdown();
            _drop_shutdown(); // ... and what a case that never called init kept of a drag from outside
            uint64_t drag_serial = state.drag_serial;
            bool mismatch_warned = state.drop.mismatch_warned;
            state = {};
            state.drag_serial = drag_serial;
            state.drop.mismatch_warned = mismatch_warned;
            state.allocator = description.allocator ? description.allocator : allocator_default();
            state.app_answers_quit = description.app_answers_quit;
#if defined(__APPLE__)
            // What is on the drag pasteboard now was put there by a drag this process never saw
            // begin: its count is the one a begin reads nothing at (`_drop_board_decide`).
            state.drop.board.start = _apple_drag_change_count();
            state.drop.board.started = true;
#endif
            _set_main_thread();

            // Without this, the macOS backend labels every trackpad touch SDL_MOUSE_TOUCHID and
            // SDL_SendTouch drops it outright (it is gated on the mouse-touch-events hint), so no
            // finger event ever reaches the queue and finger_count() would answer 0 forever. With
            // it the touches carry a real indirect touch device and arrive as SDL_EVENT_FINGER_*.
            // Labelling is its only effect: the cursor and the clicks are the mouse path's, which
            // Cocoa drives from separate events, and the backend sends touches with a **null
            // window**, which is what the synthetic-mouse path is gated on - so nothing is
            // duplicated. It has to be set before the video subsystem starts; the backend reads
            // it once, at init.
            SDL_SetHint(SDL_HINT_TRACKPAD_IS_TOUCH_ONLY, "1");
            // A swipe on macOS glides on after the fingers lift, as it does in every application
            // of the platform's, and the glide is labelled as one (`wheel_phase_t::glide`). SDL
            // turns the glide off - "most things using SDL are games", where a wheel that coasts
            // is a camera that drifts - by registering a user default AppKit reads, once, when the
            // application finishes launching: so it is said before SDL_Init, and what the first
            // application of a process said is what every later one has.
            SDL_SetHint(SDL_HINT_MAC_SCROLL_MOMENTUM, "1");
            // The display may sleep where nothing is said (`keep_display_awake`). SDL keeps it awake
            // from its video subsystem's start unless this says otherwise - "most things using SDL
            // are games" - and reads it there once; SDL_Quit clears every hint, so it is said at
            // every init. Said as a hint and not undone after SDL_Init, which would take the
            // assertion and give it back a moment later. An environment variable of the name
            // outranks it and the set says so by returning false: the person's word, kept.
            SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
            // What a window's close means is pyco base's to say (`no_quit_on_close`), and nobody
            // else's: SDL sends a quit of its own on the close of the last visible top-level window
            // unless this says otherwise (SDL_windowevents.c), which overruled `no_quit_on_close`
            // whenever its window stood alone and told a quitting window's close as two quits.
            SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0");
#if defined(__APPLE__)
            _apple_signal_note(); // what SIGINT and SIGTERM are before SDL takes them: read to know afterwards that it did
#endif
            // A process that takes no gamepad starts no gamepad subsystem: none is opened, none is
            // polled - with it started SDL has a pad to poll every millisecond of any wait - and the
            // gamepad calls answer from the empty pool, as they do with no pad on the desk.
            if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | (description.no_gamepads ? 0 : SDL_INIT_GAMEPAD)))
            {
                set_error("SDL_Init failed: %s", SDL_GetError());
                return false;
            }
#ifndef NDEBUG
            SDL_SetLogPriorities(SDL_LOG_PRIORITY_DEBUG); // debug builds show log_debug() (SDL drops it by default)
#endif
#if defined(__APPLE__)
            // The application's icon is the process's until the process ends, and an init starts from
            // the platform's own: AppKit keeps an icon set past shutdown - taking it
            // away there would show the platform's for the Dock's last frames of every quit - so a
            // second init in a process (the suite's) would start with the first one's. Nil puts the
            // platform's own back, a bundle's where there is one: in a fresh process a no-op. NSApp
            // is there by now, made inside SDL_Init (SDL's Cocoa_CreateDevice, Cocoa_RegisterApp).
            _apple_set_application_icon(nullptr, 0);
            // The close key is the app's, or the Window menu's Close: settled at every
            // init, either way, since SDL makes its bar once a process and it outlives shutdown.
            _apple_close_key_answered(description.app_answers_close_key);
            _apple_wheel_watch_install(); // what made each wheel event, which AppKit says and SDL drops
            _apple_signal_install();      // a signal that asks for quit has to wake a loop that is asleep
#endif
            // Three kinds of event SDL makes at a pad's own rate and pyco base tells nobody of: a
            // stick is read, never told (there is no axis event on purpose). Off, they do not
            // fill the queue of a loop that turns for what the queue holds. The joystick's own
            // axis events stay: SDL's gamepad layer is made of them, a d-pad on a hat among them.
            SDL_SetEventEnabled(SDL_EVENT_GAMEPAD_AXIS_MOTION, false);
            SDL_SetEventEnabled(SDL_EVENT_GAMEPAD_UPDATE_COMPLETE, false);
            SDL_SetEventEnabled(SDL_EVENT_JOYSTICK_UPDATE_COMPLETE, false);
            if (!SDL_AddEventWatch(_event_watch, nullptr))
            {
                // The loop stands on this watch, so there is no application without it: beside
                // the frames of a resize it is what returns the wait for an event SDL makes on
                // this thread inside it - a loop that waits for a reason could stay asleep with
                // one queued - and the one thing that says a window is on show again. It fails
                // only where SDL cannot allocate an entry of its list.
                set_error("application::init: SDL_AddEventWatch failed: %s", SDL_GetError());
#if defined(__APPLE__)
                _apple_wheel_watch_remove();
                _apple_signal_remove();
#endif
                SDL_Quit();
#ifndef NDEBUG
                SDL_SetLogPriorities(SDL_LOG_PRIORITY_DEBUG); // SDL_Quit resets priorities, as at shutdown
#endif
                return false;
            }
            pool_init(&state.windows, state.allocator, handle_type_t::window, MAXIMUM_WINDOWS);
            pool_init(&state.gamepads, state.allocator, handle_type_t::gamepad, MAXIMUM_GAMEPADS);
            if (!description.no_gamepads)
            {
                _gamepads_scan(); // the pads already plugged in when the process started
            }
            list_init(&state.events, state.allocator, MAXIMUM_EVENTS_PER_FRAME);

            state.perf_freq = SDL_GetPerformanceFrequency();
            state.start_ticks = SDL_GetPerformanceCounter();
            state.last_ticks = state.start_ticks;
            state.frame_ticks = state.start_ticks;
            state.initialized = true;
            state.activity = _activity_of(_activity_inputs()); // before the first iteration: a process with no window yet is in the background - and has none on show, which is what `state = {}` left `on_show` saying
            state.gamepads_started = !description.no_gamepads;
            state.turn_owed = true; // the first turn is owed whatever the pacing says
            state.last_pump = state.start_ticks;
            atomic_store(&g_wake_armed, 1);
            return true;
        }

        void shutdown()
        {
            if (!state.initialized)
            {
                return;
            }
            // Not from inside a frame. Beside the obvious - the loop would go on over a process
            // that is gone - a frame may be running inside SDL's dispatch of its event watches
            // (a live tick's), and a watch removed there is removed from under that walk: a
            // dispatch nested in it has already told SDL's list that nothing is walking it
            // (SDL_eventwatch.c, `dispatching` put down as the inner dispatch ends).
            if (state.run_frame)
            {
                PYCO_ASSERT(!"application::shutdown() while application::run() is in progress");
                return;
            }
            atomic_store(&g_wake_armed, 0); // a wake from here on is nothing
            log_debug("application: shutdown begin (%u hook(s), %u window(s))", state.hook_count, state.windows.count);
            filesystem::_shutdown();
            _gamepads_shutdown();
            _clipboard_shutdown();
            clear_clipboard();
            _drag_shutdown(); // a ui context ends its own drag when it is destroyed, so this is one whose context never was
            _drop_shutdown(); // ... and what is kept of a drag from another application
            _menu_shutdown(); // the platform's own bar given back: the bar is the process's, and the next init finds it
#if !defined(__APPLE__)
            _icon_shutdown(); // the application's icon, which every window held; on macOS AppKit's is the process's until it ends
#endif
            if (state.hook_count)
            {
                log_warn("application: %u system(s) still registered at shutdown (destroy ui / audio contexts first)", state.hook_count);
            }
            for (uint32_t slot_index = 0; slot_index < state.windows.capacity; slot_index++)
            {
                if (state.windows.items[slot_index].sdl)
                {
                    log_warn("application: window %u still open at shutdown; destroying it", slot_index);
                    SDL_DestroyWindow(state.windows.items[slot_index].sdl);
                }
            }
            pool_free(&state.windows);
            pool_free(&state.gamepads);
            list_free(&state.events);
            list_free(&state.drag_windows);
            list_free(&state.drag_records);
            for (uint32_t cursor_index = 0; cursor_index < CURSOR_COUNT; cursor_index++)
            {
                if (state.cursors[cursor_index])
                {
                    SDL_DestroyCursor(state.cursors[cursor_index]);
                }
            }
            SDL_RemoveEventWatch(_event_watch, nullptr);
#if defined(__APPLE__)
            _apple_wheel_watch_remove();
            _apple_signal_remove(); // SDL's own handlers back, for SDL_Quit to find and take away
#endif
            log_debug("application: shutdown SDL_Quit");
            SDL_Quit();
#ifndef NDEBUG
            SDL_SetLogPriorities(SDL_LOG_PRIORITY_DEBUG); // SDL_Quit resets priorities; keep post-shutdown log_debug() visible
#endif
            uint64_t drag_serial = state.drag_serial; // never handed out twice in a process, as init says
            state = {};
            state.drag_serial = drag_serial;
            log_debug("application: shutdown done");
        }

        static bool _hook_is_live(const hook_t &hook) { return hook.update != nullptr; }

        static void _compact_hooks()
        {
            uint32_t live = 0;
            for (uint32_t hook_index = 0; hook_index < state.hook_count; hook_index++)
            {
                if (_hook_is_live(state.hooks[hook_index]))
                {
                    state.hooks[live++] = state.hooks[hook_index];
                }
            }
            state.hook_count = live;
        }

        bool _add_hook(update_hook_t update_hook, void *user_data)
        {
            if (!state.initialized)
            {
                return false; // headless use without application::init(): the system updates itself
            }
            if (!update_hook)
            {
                return false; // a hook with no callback is indistinguishable from a tombstone
            }
            if (state.hook_count >= MAXIMUM_HOOKS)
            {
                set_error("application: cannot register a system hook (%u / %u)", state.hook_count, MAXIMUM_HOOKS);
                return false;
            }
            state.hooks[state.hook_count++] = {update_hook, user_data};
            return true;
        }

        void _remove_hook(void *user_data)
        {
            for (uint32_t hook_index = 0; hook_index < state.hook_count; hook_index++)
            {
                if (_hook_is_live(state.hooks[hook_index]) && state.hooks[hook_index].user_data == user_data)
                {
                    state.hooks[hook_index] = {};
                    if (!state.dispatching_hooks)
                    {
                        _compact_hooks();
                    }
                    return;
                }
            }
        }

        // ---- the loop -----------------------------------------------------------------
        // One **iteration** is one turn of it: the temporary allocator and what the last turn
        // told put back, the OS pumped, the clock moved on, the events the pump left told once,
        // the hooks' updates run. **A frame follows an iteration where one is due**
        // (`_frame_due`) - every iteration, but under a row of the pacing that waits for a
        // reason, where a turn that served a system and had nothing for the app is no frame.
        // `run()` is iterations, each followed by the app's frame where one is due, until quit
        // is requested; `poll()` is iterations until one a frame is due after, and the caller's
        // code after it is that frame. Neither holds anything the other lacks.
        //
        // **The pump is the one place the OS can hold the main thread** - on macOS for as long
        // as a window's edge is dragged, on Windows while one is resized or moved and while a
        // menu is open - and SDL keeps a program alive there one way only, for an app that
        // gave it no main callbacks: a timer of its own inside the OS's loop, sending
        // SDL_EVENT_WINDOW_EXPOSED with data1 == 1 (SDL_OnWindowLiveResizeUpdate, SDL_video.c).
        // That is a **live tick**, and `_live_tick` answers each with an iteration that does not
        // pump - it is inside one - and then the frame. Nothing nests anywhere else: pyco base is
        // at rest inside its own pump and nowhere else, and `state.pumping` says so.

        // What an iteration owns, put back: the calling thread's temporary allocator, each
        // window's and each pad's edges, the events and the drop records, and the word a hook
        // says a frame is wanted with. **Where the pump runs is where this has left things**,
        // so it is asked at the top of every iteration, before its pump, and once more when a
        // live tick's iteration and frame have returned into the pump they were called from -
        // what that tick's iteration told is that tick's frame's, and the iteration the pump
        // returns to finds what it would have found had no tick come.
        static void _iteration_reset()
        {
            allocator_temporary_reset();
            state.frame_wanted = false; // an iteration's own hooks say it, or nobody did: said from anywhere else it is put down here before it is read
            for (uint32_t slot_index = 0; slot_index < state.windows.capacity; slot_index++)
            {
                window_slot_t *slot = &state.windows.items[slot_index];
                if (!slot->sdl)
                {
                    continue;
                }
                memset(slot->key_pressed, 0, sizeof(slot->key_pressed));
                memset(slot->chord_pressed, 0, sizeof(slot->chord_pressed));
                memset(slot->key_released, 0, sizeof(slot->key_released));
                memset(slot->mouse_pressed, 0, sizeof(slot->mouse_pressed));
                memset(slot->mouse_released, 0, sizeof(slot->mouse_released));
                slot->mouse_delta = {};
                slot->mouse_wheel = {};
                slot->pinch_scale = 1.0f; // the net accumulates within a frame; `pinching` persists across them, as a held button does
                slot->close_requested = false;
            }
            for (uint32_t position = 0; position < state.gamepad_count; position++)
            {
                gamepad_slot_t *pad = &state.gamepads.items[state.gamepad_order[position]];
                memset(pad->button_pressed, 0, sizeof(pad->button_pressed));
                memset(pad->button_released, 0, sizeof(pad->button_released));
            }
            list_clear(&state.events);
            _drop_records_clear();         // this iteration's, as the events are: a hook reads both before the next
            state.drag_records.length = 0; // ... and a crossing drag's, the same
            state.iteration++;
        }

        void _events_reset()
        {
            list_clear(&state.events);
            _drop_records_clear();
            state.drag_records.length = 0;
            state.iteration++;
        }

        uint64_t _iteration() { return state.iteration; }

        // ---- pacing ---------------------------------------------------------------------
        // **Activity is a pure function of three things, and `unseen` is decided first**: a
        // window minimized with its application still the one in front is seen by nobody, its
        // swapchain is not acquired, and read as `foreground` nothing would pace it.
        activity_t _activity_of(const activity_inputs_t &inputs)
        {
            if (inputs.on_show != 0 && inputs.unseen == inputs.on_show)
            {
                return activity_t::unseen;
            }
            return inputs.active ? activity_t::foreground : activity_t::background;
        }

        // The one place the three are read - a state asked where it is wanted, after the drain
        // and at every slice of a wait, and never tracked: a copy of what the platform answers
        // is the thing that drifts. The windows' flags are SDL's own, written as it sends each
        // window event, inside the pump; "in front" is the platform's word where it has one,
        // and a window having the keyboard where it has none.
        activity_inputs_t _activity_inputs()
        {
            if (state.activity_inputs)
            {
                return state.activity_inputs(state.activity_inputs_user_data);
            }
            activity_inputs_t inputs = {};
#if defined(__APPLE__)
            inputs.active = _apple_application_active();
#endif
            for (uint32_t slot_index = 0; slot_index < state.windows.capacity; slot_index++)
            {
                const window_slot_t *slot = &state.windows.items[slot_index];
                if (!slot->sdl)
                {
                    continue;
                }
                SDL_WindowFlags flags = _window_flags(slot);
                bool hidden_by_app = _hidden_by_app(slot);
                inputs.on_show += hidden_by_app ? 0 : 1; // the app's word, not SDL's flag: an application the OS hid has its windows on show, and nobody can see them
                inputs.unseen += _flags_unseen(hidden_by_app, flags) ? 1 : 0;
#if !defined(__APPLE__)
                inputs.active = inputs.active || (flags & SDL_WINDOW_INPUT_FOCUS) != 0;
#endif
            }
            return inputs;
        }

        void _set_activity_inputs(activity_inputs_function_t inputs, window_unseen_function_t window_unseen, void *user_data)
        {
            state.activity_inputs = inputs;
            state.window_unseen = window_unseen;
            state.activity_inputs_user_data = user_data;
        }

        // **The rate a level is held to - a pure function of the level, its row, and whether the
        // process has a window on show.** 0 = not held. The app's own word first: `uncapped` is
        // no ceiling at all, asked for by name, and wins over a rate said beside it - a settings
        // screen's check box, unchecked, wants its number back, so both are kept as given; and a
        // rate said is that rate, above the level's own or below it, with a window on show or
        // without. Where the row says neither, the level's own, the configuration's:
        //   - `unseen`: it presents nothing, so nothing of the OS's paces it, and it would spin;
        //   - `background` **with a window on show**: somebody can see the picture and is looking
        //     somewhere else - and where the display does not hold such a window the loop ran as
        //     fast as the machine made it. A process whose only windows the app hid is behind
        //     another too, by the same rule, and is not held: a headless tool, a selftest and a
        //     benchmark turn as fast as they did;
        //   - `foreground`: none. The display holds a program somebody is looking at.
        // The default lives here and never in the row: left in the row by `init`, the library's
        // thirty and an app's own thirty would be one row, and the second holds with no window
        // on show where the first must not.
        float32_t _rate_of(activity_t activity, const pacing_t &row, bool on_show)
        {
            if (row.uncapped)
            {
                return 0.0f;
            }
            if (row.maximum_rate > 0.0f)
            {
                return row.maximum_rate;
            }
            if (activity == activity_t::unseen)
            {
                return UNSEEN_RATE;
            }
            return activity == activity_t::background && on_show ? BACKGROUND_RATE : 0.0f;
        }

        // **Is this a rate at all - a pure function of the number and the clock's frequency.**
        // A cap is a period counted on the performance counter, the frequency over the rate in
        // whole ticks. So a rate is one where it is above nothing and its period is at least one
        // tick - a rate above the clock's own frequency, an infinite one among them, is a period
        // of no ticks: a cap that walks the cap's path and holds nothing - and under 2^63 of
        // them: past the counter's range the conversion is undefined, and a time and a period
        // added have to stay inside it. A number that is none of that - negative, not a number,
        // too great, too small - is no rate, and a row that says it has said nothing.
        bool _rate_counted(float32_t rate, uint64_t frequency)
        {
            // Asked first, so that nothing is divided by nothing: a row that says no rate is the
            // commonest row there is. The two bounds below would refuse nothing, a negative
            // number and one that is no number as well - a period that is infinite, negative, no
            // number - by what a machine's arithmetic makes of each, which is a thing to know and
            // not a thing to stand on.
            if (!(rate > 0.0f))
            {
                return false;
            }
            float64_t period = (float64_t)frequency / (float64_t)rate;
            return period >= 1.0 && period < 9223372036854775808.0;
        }

        // The rate the loop is held to at a level as things stand: its row, and whether the
        // process has a window on show as the last iteration decided it.
        float32_t maximum_rate(activity_t activity)
        {
            return (uint32_t)activity < ACTIVITY_COUNT ? _rate_of(activity, state.pacing[(uint32_t)activity], state.on_show) : 0.0f;
        }

        // ... and now: of the level the last iteration decided.
        static float32_t _rate_in_force() { return maximum_rate(state.activity); }

        static uint64_t _period_ticks(float32_t rate) { return (uint64_t)((float64_t)state.perf_freq / (float64_t)rate); } // of a rate that is one (`_rate_counted`): at least a tick, and inside the counter's range

        // "At its slot": within this of it, a share of the period (the configuration's).
        static uint64_t _tolerance_ticks(float32_t rate) { return (uint64_t)(PACING_SLOT_TOLERANCE * (float64_t)_period_ticks(rate)); }

        // **Whether the loop may turn now, for the cap - asked by the pump's wait and by a live
        // tick alike.** True where nothing holds the loop. **The grid is of turns**: every
        // iteration waits for its slot and takes the next, whether a frame follows it or not -
        // one wait and one grid, and a turn nothing held would be a loop that a thousand wakes a
        // second spin, cap or no cap. The wait asks the slot itself, having slept to it. A tick
        // cannot be asked that - it comes when the OS's timer says, a little either side of a
        // period after the last - so it is asked what the slot stands for: a tick is a turn once
        // a period less the tolerance has passed since the last turn began. From the last
        // *begin* and not from the slot: a begin that kept the grid may have been the tolerance
        // late, and a tick asked of that slot would come two tolerances short of a period after
        // it. So two turns - and so two frames - are never nearer than a period less the
        // tolerance, whichever of the two each was - and a cap of 30 on sixty ticks a second is
        // thirty, not thirty or twenty by the timer's jitter.
        static bool _slot_reached(uint64_t now, bool tick)
        {
            float32_t rate = _rate_in_force();
            if (rate <= 0.0f || !state.slot_set)
            {
                return true;
            }
            if (tick)
            {
                return now - state.last_ticks >= _period_ticks(rate) - _tolerance_ticks(rate);
            }
            return now >= state.slot;
        }

        // An iteration begins at `now`: the next slot. **A grid, not a distance from this
        // begin**: a begin the pump slept to is its sleep's lateness after its slot, and measured
        // from the begin that lateness would be added to every period - a cap of 60 that is 56.
        // So a begin of the pump's lays the next slot a period after the *slot* - and where it
        // was later after its slot than the tolerance, as though it had been that late and no
        // later. **One expression, with no cliff in it**: a begin a hair inside the tolerance
        // and one a hair outside lose the same. With a rule that kept the grid inside the
        // tolerance and took it up afresh from the begin outside it, the second lost the whole
        // of its lateness - and at a cap whose tolerance is shorter than a wake is late, every
        // begin was the second. So a hitch is made up for by the tolerance and no more: the
        // frame after it is a period less the tolerance on, and the grid stands from there,
        // which is not a burst. Any other begin takes the grid up afresh from itself, a period
        // on: a live tick's, which comes when the OS's timer says; the first - and the first by
        // another rate, which is why the slot is laid again wherever the rate in force is not
        // what it was (`_slot_follow`); and **one before its slot**. A wait is slept to its
        // slot, so a begin before it is a wait that was ended - by a change of activity, in a
        // loop that goes on - and the grid's expression is not for it: asked of an early begin
        // it answers a period after a slot nobody waited to, and the frame after the click
        // that brought a program forward would be two periods on. Until the slot was laid
        // again only where the rate moved, an edge laid it afresh itself and no early begin
        // came this far; between two rows of one rate it does. Said of the begin and not of
        // the edge: an edge that an iteration at its slot finds keeps the grid, the arithmetic
        // being the same either side of it.
        static void _slot_take(uint64_t now, bool on_grid)
        {
            float32_t rate = _rate_in_force();
            if (rate <= 0.0f)
            {
                state.slot_set = false;
                return;
            }
            uint64_t period = _period_ticks(rate);
            if (on_grid && state.slot_set && now >= state.slot)
            {
                state.slot = maximum(state.slot + period, now + period - _tolerance_ticks(rate));
            }
            else
            {
                state.slot = now + period;
            }
            state.slot_set = true;
        }

        // **The slot laid again where the rate in force is not what it was, and only there** -
        // said once, for the three things that move it: an edge of activity, a row said
        // (`set_pacing`), and a window the app shows or hides while the level stands, which is
        // no edge and no event. `held` is the rate as it was before whatever may have moved it.
        // Where the rate is what it was nothing is laid here: a row said again unchanged keeps
        // the grid, and between two rows of one rate what an edge's frame lays is its begin's
        // to say (`_slot_take`: on the grid at its slot, afresh before it). Laid at every call,
        // a table said every frame - as a settings screen declared every frame says it - put
        // each slot a period after the last *begin*, the very distance the grid is there not
        // to be.
        static void _slot_follow(float32_t held, uint64_t from)
        {
            if (_rate_in_force() != held)
            {
                _slot_take(from, false);
            }
        }

        // What the wait under a cap sleeps next, with `remaining` seconds to its slot: a slice at
        // most, so that the OS is pumped that often; and while more than the last step is left,
        // short of the slot by it - the rest is then a sleep of its own, a short one and the last,
        // a sleep landing later the longer it is. A pure function, which is how a case asks the
        // wait's shape: as arithmetic, where "how near its slot did a frame begin" is how late
        // the machine woke.
        float64_t _wait_step(float64_t remaining)
        {
            float64_t step = remaining > PACING_LAST_STEP ? remaining - PACING_LAST_STEP : remaining;
            return minimum(step, PACING_SLICE);
        }

        float64_t _seconds_until(uint64_t now, uint64_t time, uint64_t frequency) { return time > now ? (float64_t)(time - now) / (float64_t)frequency : 0.0; }

        // What one turn of the wait does - the whole of it, so that a case asks it as
        // arithmetic: a sleep, the platform's own wait for a time, or that wait with no end,
        // and for how long. Every time it is handed is `_seconds_until`'s, so a time already
        // past came in as nothing and no number here is below it. Where there is a reason to
        // turn the cap is all that holds the loop, and nothing is owed until the slot: the
        // platform's wait is asked to the last step short of it, and the last step is a sleep -
        // **no wait of the platform's is asked for the last step or for less**, a timer landing
        // later the longer it is and a wait asked for nothing being a spin of pumps. Where there
        // is none, nothing is owed until the nearer of two times, where either was asked: the
        // turn a system asked by, and the frame the app did; and with the gamepad subsystem
        // started and no pad open, no longer than SDL goes without looking for one. The wait is
        // sleep in slices where the platform's own is not built, where a case says so - and
        // **while a pad is open**: nothing of the platform's wakes for a button, SDL reads a pad
        // when it is pumped.
        wait_plan_t _wait_plan(const wait_inputs_t &inputs)
        {
            wait_plan_t plan = {};
            bool sliced = !inputs.platform || inputs.forced_sliced || inputs.gamepads_open > 0;
            if (inputs.reason)
            {
                plan.exact = true;
                if (sliced)
                {
                    plan.seconds = _wait_step(inputs.to_slot);
                }
                else if (inputs.to_slot > PACING_LAST_STEP)
                {
                    plan.kind = wait_kind_t::until;
                    plan.seconds = inputs.to_slot - PACING_LAST_STEP;
                }
                else
                {
                    plan.seconds = inputs.to_slot; // the last step
                }
                return plan;
            }
            bool owed = inputs.deadline_asked; // something is owed at a time; else nothing is, however long
            float64_t to_owed = inputs.to_deadline;
            if (inputs.frame_asked && (!owed || inputs.to_frame < to_owed))
            {
                owed = true;
                to_owed = inputs.to_frame;
            }
            if (inputs.gamepads_started && inputs.gamepads_open == 0 && (!owed || to_owed > GAMEPAD_ENUMERATION_INTERVAL))
            {
                owed = true;
                to_owed = GAMEPAD_ENUMERATION_INTERVAL;
            }
            if (sliced)
            {
                plan.seconds = owed ? minimum(to_owed, PACING_SLICE) : PACING_SLICE;
                return plan;
            }
            plan.kind = owed ? wait_kind_t::until : wait_kind_t::endless;
            plan.seconds = owed ? to_owed : 0.0;
            return plan;
        }

        // The platform's wait returned because the OS has something. **A return is not a
        // pump**: pumps are a slice apart while the loop waits for its slot, as the sliced wait
        // makes them - or a mouse that reports a thousand times a second in front of a capped
        // game is a thousand pumps where there were 125. How long the pump is held off: what is
        // left of a slice since the last one, and never into the wait's last step.
        float64_t _wait_hold(float64_t since_pump, float64_t to_slot)
        {
            float64_t hold = minimum(PACING_SLICE - since_pump, to_slot - PACING_LAST_STEP);
            return hold > 0.0 ? hold : 0.0;
        }

        static bool _activity_moved() { return _activity_of(_activity_inputs()) != state.activity; }

        static bool _due(const asked_by_t &by, uint64_t now) { return by.asked && now >= by.ticks; }

        // **What an iteration had for the app**, once its hooks have run: `_frame_due`'s question as
        // `on_demand` asks it, whatever row is in force - so a walk held to a cap reads what a loop at rest would
        // have done - but for one difference: a wake is counted whichever half it asked for, since a system's
        // `_wake()` that found nothing for the app was still a turn of the process.
        static uint32_t _iteration_reasons()
        {
            uint32_t reasons = 0;
            reasons |= state.frame_first ? DEMAND_FIRST : 0u;
            reasons |= event_count() != 0 ? DEMAND_EVENT : 0u;
            reasons |= state.woke ? DEMAND_WAKE : 0u;
            reasons |= _due(state.frame_by, state.last_ticks) ? DEMAND_ASKED : 0u;
            reasons |= state.frame_wanted ? DEMAND_DELIVERED : 0u;
            return reasons;
        }

        // **Whether there is a reason to turn - asked by the pump's wait and by a live tick
        // alike**, one question with two askers as the slot's is. Always, where the row in
        // force does not wait for one. Where it does (`on_demand`): the first turn; a wake; the
        // turn a system asked by, come due, and the frame the app asked by; an event in SDL's
        // queue; the activity having moved, which is told as an event by the turn that finds
        // it. **A reason to turn is not a reason for a frame**: what the turn then found is
        // asked once its hooks have run (`_frame_due`).
        //
        // **Any event SDL's queue holds, of whatever kind**: what the loop is not to turn for
        // is turned off at its source (the three kinds `init` disables), never passed over
        // here, so there is one thing to know of a loop asleep with no end to its wait - SDL's
        // queue is empty. A live tick's own expose is one of them. It costs a tick nothing:
        // SDL takes the expose before it out of the queue as it sends the next
        // (SDL_windowevents.c, the superseded events removed before the push) and the watch
        // runs inside that push, so a tick finds neither the last one's nor its own, and under
        // a held button with the mouse still nothing is a reason. The one the last tick leaves
        // is a turn when the pump returns, with whatever ended the hold.
        static bool _turn_reason(uint64_t now)
        {
            if (!state.pacing[(uint32_t)state.activity].on_demand)
            {
                return true;
            }
            return state.turn_owed || atomic_load(&g_wake_asked) != 0 || _due(state.turn_by, now) || _due(state.frame_by, now) || SDL_HasEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST) || _activity_moved();
        }

        static void _pump_once()
        {
            SDL_PumpEvents();
            state.last_pump = SDL_GetPerformanceCounter();
        }

        // One turn of the wait: until something is owed, or the OS has something. **One wait,
        // capped or not** - the platform's own where it is built, a peek of the application's
        // queue that dequeues nothing (apple.mm), so the process is asleep in the OS and SDL's
        // pump stays the one place an event is handled; and sleep in slices elsewhere. What a
        // turn of it does is `_wait_plan`'s to say, and this carries it out.
        static void _wait(uint64_t now, bool reason)
        {
            wait_inputs_t inputs = {};
            inputs.reason = reason;
            inputs.to_slot = reason ? _seconds_until(now, state.slot, state.perf_freq) : 0.0;
            inputs.deadline_asked = state.turn_by.asked;
            inputs.to_deadline = state.turn_by.asked ? _seconds_until(now, state.turn_by.ticks, state.perf_freq) : 0.0;
            inputs.frame_asked = state.frame_by.asked;
            inputs.to_frame = state.frame_by.asked ? _seconds_until(now, state.frame_by.ticks, state.perf_freq) : 0.0;
            inputs.gamepads_started = state.gamepads_started;
            inputs.gamepads_open = state.gamepad_count;
#if defined(__APPLE__)
            inputs.platform = true;
#endif
            inputs.forced_sliced = state.wait_sliced;
            wait_plan_t plan = _wait_plan(inputs);
            // Between the question and the block: the window a wake must not fall through. It
            // does not - a wake's post is made whatever the loop is doing, and the block finds
            // it; a slice reads the word again when it ends - and a case stands here to say so.
            if (state.wait_before_block)
            {
                state.wait_before_block(state.wait_user_data);
            }
            if (plan.kind == wait_kind_t::sleep)
            {
                SDL_DelayNS((uint64_t)(plan.seconds * 1.0e9));
                return;
            }
#if defined(__APPLE__)
            state.waiting = true;
            bool event = plan.kind == wait_kind_t::endless ? _apple_wait_endless() : _apple_wait(plan.seconds);
            state.waiting = false;
            if (event && plan.exact)
            {
                uint64_t returned = SDL_GetPerformanceCounter();
                float64_t hold = _wait_hold((float64_t)(returned - state.last_pump) / (float64_t)state.perf_freq, _seconds_until(returned, state.slot, state.perf_freq));
                if (hold > 0.0)
                {
                    SDL_DelayNS((uint64_t)(hold * 1.0e9));
                }
            }
#endif
        }

        // **The pump: SDL talking to the OS, in this one function, and the flag is this
        // function's.** Whatever of the loop waits on the OS waits in here, so that "pyco base is
        // inside its own pump" stays one fact with one writer. SDL_PumpEvents and never
        // SDL_PollEvent: that one pumps as well, wherever it finds no sentinel of its own
        // queued, and an iteration run from inside the pump would pump again inside the OS's
        // loop.
        //
        // **And the wait is here**, the flag up throughout: a hit test is answered, a resize
        // begins, a live tick is a frame where it may be one, a clipboard provider is asked -
        // all inside a pump or inside the wait - while the events stay in SDL's queue to be told
        // by the turn. The loop turns when there is a reason to and the cap allows it. No wait
        // of SDL's is used: it returns at once while an event is queued, so a capped wait could
        // not be made of it; it arms its wake only once it has looked for an event and found
        // none, and a wake that comes between the two is lost; and it polls a pad every
        // millisecond. Two things end the wait whatever it waits for: **a change of activity** -
        // the live answer against the one the last iteration decided - so a game held to two
        // frames a second behind another window answers the click that brings it forward at
        // once; and a quit already asked for, which is not held to a slot.
        static void _pump()
        {
            state.pumping = true;
            _pump_once();
            for (;;)
            {
                uint64_t now = SDL_GetPerformanceCounter();
                if (state.quit_requested)
                {
                    break;
                }
                bool reason = _turn_reason(now);
                if (reason && (_slot_reached(now, false) || _activity_moved()))
                {
                    break;
                }
                if (!reason)
                {
                    _temporary_idle(); // nothing owed: an idle edge, once for all the wait's slices
                }
                _wait(now, reason);
                _pump_once();
            }
            state.pumping = false;
        }

        static void _iterate(bool pumps)
        {
            _iteration_reset();
            if (pumps)
            {
                _pump();
            }
            // The turn takes what asked for it: a wake that comes from here on is the next
            // turn's, and its post is still to be found by the wait that follows. One exchange
            // takes the word whole - that a turn was asked, and whether a frame was asked with
            // it - and what it took is this iteration's to answer the frame's question with.
            int32_t took = atomic_exchange(&g_wake_asked, 0);
            state.frame_woken = (took & WAKE_FRAME) != 0;
            state.woke = took != 0;
            state.frame_first = state.turn_owed;
            state.turn_owed = false;

            // The clock is read after the pump: an iteration's time is when its events are told.
            // The counter and the delta are not moved here - they are a frame's (`_frame_begin`).
            uint64_t now = SDL_GetPerformanceCounter();
            state.time = (float64_t)(now - state.start_ticks) / (float64_t)state.perf_freq;
            state.last_ticks = now;
            _slot_take(now, pumps);

            // **What SDL has queued, told once: as many events as were there when the drain
            // began, and no more.** SDL_PeepEvents takes from the queue and never pumps. The
            // count is the bound SDL's own poll puts on a drain - an event a handler pushes
            // while it runs is the next iteration's, and a thread that pushes faster than this
            // translates cannot keep an iteration from ending. One corner is not that bound: a
            // window event pushed mid-drain that supersedes one still queued (SDL cuts the old
            // one and appends the new) is told by this iteration, the queue having shrunk under
            // the count - the newer word of something this iteration was about to tell.
            int32_t count = SDL_PeepEvents(nullptr, 0, SDL_PEEKEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST);
            SDL_Event sdl_event;
            for (int32_t taken = 0; taken < count && SDL_PeepEvents(&sdl_event, 1, SDL_GETEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) > 0; taken++)
            {
                _handle_event(sdl_event);
            }

            // Activity, decided once an iteration and here: after the whole batch is told, so
            // that what one window lost and another gained inside it is no change, and before
            // the hooks, which read this iteration's events. **And with it whether the process
            // has a window on show, from the same reading of the windows**: the level's own
            // rate behind another application stands on it, and it moves with no edge - the
            // app shows or hides a window while the level stands. At an edge the event is told;
            // and where the rate in force is then another, edge or none, the slot is laid again
            // by it: the table switches in the iteration the change is in.
            activity_inputs_t inputs = _activity_inputs();
            activity_t decided = _activity_of(inputs);
            float32_t held = _rate_in_force();
            state.on_show = inputs.on_show != 0;
            if (decided != state.activity)
            {
                state.activity = decided;
                event_t changed = {};
                changed.type = event_type_t::activity_changed;
                changed.activity = decided;
                _push_event(changed);
            }
            _slot_follow(held, now);

            // hook_count is read fresh each time round: a callback may tombstone a later hook,
            // and that hook must not run. A hook registered from inside a callback lands past
            // the snapshot taken at the top of the loop, so it first runs next iteration.
            state.turn_by.asked = false; // the turn a system asked by is this one, or was overtaken by it: whoever still wants one asks again in its update
            state.dispatching_hooks = true;
            uint32_t registered = state.hook_count;
            for (uint32_t hook_index = 0; hook_index < registered && hook_index < state.hook_count; hook_index++)
            {
                if (state.hooks[hook_index].update)
                {
                    state.hooks[hook_index].update(state.hooks[hook_index].user_data);
                }
            }
            state.dispatching_hooks = false;
            _compact_hooks();
            state.demand_reasons = _iteration_reasons();
        }

        // **Whether a frame follows this iteration - asked by `run`, by `poll()` and by a live
        // tick alike, once the iteration's hooks have run**, and of the row in force as this
        // iteration decided the activity. None follows the iteration that found quit. Under a
        // row that does not wait for a reason, one follows every iteration. Under one that does
        // (`on_demand`), one follows an iteration that has something for the app, or was asked
        // for one:
        //   - it told an event - what it told, counted after the activity's own is pushed, and
        //     never "SDL's queue held one": an event pyco base tells nobody of is no reason to
        //     draw. An edge of activity is an event told, so the iteration an edge is in is a
        //     frame whichever row it leaves;
        //   - it took a `wake()`, which asks for a frame where `_wake()` asks for a turn;
        //   - a frame was asked by a time, and the time has come (`request_frame`);
        //   - one of its hooks said so (`_frame_wanted`): a job run on the main thread, a
        //     dialog's answer delivered, a watched file found changed;
        //   - it took the turn that was owed, an application's first and `run`'s.
        // **So an iteration that handed the app anything is followed by a frame** - an event,
        // a job run, an answer, a change - and nothing an app put in the temporary allocator
        // from a callback dies before the frame that reads it. What is left, a turn that served
        // a system and had nothing for the app, is no frame: a watcher's look that saw no
        // change, a pump made to look for a pad, a signal that asks for quit.
        static bool _frame_due()
        {
            if (state.quit_requested)
            {
                return false;
            }
            if (!state.pacing[(uint32_t)state.activity].on_demand)
            {
                return true;
            }
            return state.frame_first || state.frame_woken || state.frame_wanted || event_count() != 0 || _due(state.frame_by, state.last_ticks);
        }

        // **A frame begins - called as one is about to be: by `run` and by a live tick before
        // the app's function, by `poll()` as it returns true, and from nowhere else.** The
        // counter moves here and not with the iteration: it counts frames, and the iteration
        // that found quit moves nothing. `delta_time` is taken here, from this iteration's clock
        // back to that of the last iteration a frame followed: across turns that were no frame
        // it is the whole of the time since the last frame, which is what a simulation stepped a
        // frame at a time has to be handed. And the time a frame was asked by is put down - this
        // is that frame, or one that overtook it - so a request made from inside a frame is the
        // next frame's, and one made by anything the iteration before it delivered was this
        // frame's. A hook has run by now: what it read of the counter and the delta was the last
        // frame's, in every turn.
        static void _frame_begin()
        {
            state.frame_index++;
            state.delta_time = (float32_t)((float64_t)(state.last_ticks - state.frame_ticks) / (float64_t)state.perf_freq);
            state.frame_ticks = state.last_ticks;
            state.frame_by.asked = false;
        }

        // **A live tick: the OS is holding the pump and has granted a turn.** Where **all** of
        // these hold it is an iteration that does not pump - it is inside one - and then the
        // frame, where that iteration is one a frame follows; where any does not it is nothing
        // at all:
        //   - on the main thread - asked first, since nothing after it may be read on another;
        //   - `run` is in progress: a program on poll() has no frame to call;
        //   - pyco base is inside its own pump - not inside a frame, where SDL pumps for itself
        //     (a window operation waited for) and a modal message box runs the OS's loop; and
        //     not inside another tick's iteration or frame, the flag being down for both;
        //   - quit has not been requested: no frame follows the iteration that found it;
        //   - the cap allows a turn now, where the pacing in force holds turns apart;
        //   - there is a reason to turn, where the pacing in force waits for one: under a
        //     held button with the mouse still an `on_demand` program draws nothing, and a
        //     worker's result is delivered within a tick, the wake having raised its word.
        // The conditions are here and not in what calls it, so that whatever comes to tell
        // pyco base of a tick is one more caller of this and holds no rule of its own. **And a
        // tick's iteration is asked the frame's question like any other**: one that served a
        // system and had nothing for the app is the iteration, no frame, and the reset a tick
        // makes as it returns.
        void _live_tick()
        {
            if (!is_main_thread())
            {
                return;
            }
            if (!state.run_frame || !state.pumping || state.quit_requested)
            {
                return;
            }
            uint64_t now = SDL_GetPerformanceCounter();
            if (!_slot_reached(now, true))
            {
                return; // under a cap, a tick too soon after the last turn: nothing at all - not an iteration without a frame, which would tell events, and what tells an event owes a frame
            }
            if (!_turn_reason(now))
            {
                return; // waiting for a reason, and there is none: nothing at all
            }
            state.pumping = false;
            _iterate(false);
            if (_frame_due())
            {
                _frame_begin();
                state.run_frame(state.run_user_data);
            }
            _iteration_reset();
            state.pumping = true;
        }

        // **pyco base's one SDL event watch.** SDL calls a watch for every event, **before** it
        // queues the event, on the thread that pushes it and with the watch list's lock held -
        // a recursive one, so what a tick's frame pushes on this thread comes back through here.
        // Three readings, each of something that has to be heard as it happens.
        //
        // The first, SDL's word for a live tick: an expose with data1 == 1, answered by
        // `_live_tick`'s conditions. Whether the tick was a frame or not, the event is queued by
        // SDL when this returns, as it always was, and told as `window_exposed` by the iteration
        // that drains it. SDL has by then cut the tick's before it, so a resize leaves one
        // behind - but nothing here stands on that: an iteration that meets an expose tells it,
        // and that is all.
        bool SDLCALL _event_watch(void *user_data, SDL_Event *event)
        {
            PYCO_UNUSED(user_data);
            if (event->type == SDL_EVENT_WINDOW_EXPOSED && event->window.data1 == 1)
            {
                _live_tick();
            }
            // The watch's third reading: SDL says a window is shown, **as it says it**. The
            // window is then on show whoever asked - `show()`, which writes no word of its own,
            // or the app through SDL itself - and the app's word is written here, inside SDL's
            // own send, and not where the event is told: `show()` and then `hide()` in one frame
            // leave "shown" and "hidden" in the queue with the word at "hidden", and a "shown"
            // told later would write over it. A window still being made has no slot yet and its
            // creation's own "shown" finds none.
            if (event->type == SDL_EVENT_WINDOW_SHOWN && is_main_thread())
            {
                if (window_slot_t *slot = _window_slot(_window_from_sdl_id(event->window.windowID)))
                {
                    slot->hidden_by_app = false;
                }
            }
#if defined(__APPLE__)
            // The watch's second reading. An event SDL makes on the main thread **inside the
            // platform's wait** - a window's occlusion, a pad connected, a display reconfigured,
            // each told to SDL from inside the run loop with no event of the OS's behind it -
            // would leave the wait asleep with the event in SDL's queue: nothing of the OS's
            // returns it. SDL's own wait is woken by SDL's own push; pyco base's is told here.
            // The same thread, so there is no order to get wrong: the event is queued before
            // the run loop can hand the post back. And only this thread: a push from another
            // runs this before the event is queued, and a wake from here could be answered by a
            // pump that finds nothing - right nearly always, which is worse than late every
            // time. A thread that pushes calls `application::wake()` after its push.
            if (is_main_thread() && state.waiting)
            {
                state.waiting = false; // once a wait: the post below is what returns it
                _apple_wake_post();
            }
#endif
            return true; // a watch's answer is ignored
        }

        bool poll()
        {
            if (!state.initialized)
            {
                return false;
            }
            if (state.run_frame)
            {
                PYCO_ASSERT(!"application::poll() inside application::run(): the loop is pyco base's there");
                return !state.quit_requested;
            }
            // Iterations until one a frame is due after, or quit: the caller's code after a
            // `true` is that frame. The turns before it served a system and told nothing, so
            // `events()` after it are the last iteration's and nobody's were passed over. Quit
            // is asked first and by itself: what ends the loop does not hang on the frame's
            // question being answered right.
            for (;;)
            {
                _iterate(true);
                if (state.quit_requested)
                {
                    return false;
                }
                if (_frame_due())
                {
                    _frame_begin();
                    return true;
                }
            }
        }

        void run(frame_callback_t frame, void *user_data)
        {
            if (!state.initialized)
            {
                return;
            }
            if (!frame)
            {
                set_error("application::run: a frame function is required");
                return;
            }
            if (state.run_frame)
            {
                PYCO_ASSERT(!"application::run() inside application::run()");
                return;
            }
            state.run_frame = frame;
            state.run_user_data = user_data;
            state.turn_owed = true; // `run`'s first turn, whatever the pacing says
            for (;;)
            {
                _iterate(true);
                if (state.quit_requested)
                {
                    break; // as `while (poll())` runs no body after the poll that found it
                }
                if (_frame_due())
                {
                    _frame_begin();
                    frame(user_data);
                }
            }
            state.run_frame = nullptr;
            state.run_user_data = nullptr;
        }

        void request_quit() { state.quit_requested = true; }

        // A row as it is kept: what the app said, but for a rate that is no rate
        // (`_rate_counted`), which is nothing said - and nothing said reads the level's own.
        static pacing_t _row_said(const pacing_t &pacing)
        {
            pacing_t row = pacing;
            if (!_rate_counted(row.maximum_rate, state.perf_freq))
            {
                row.maximum_rate = 0.0f;
            }
            return row;
        }

        void set_pacing(activity_t activity, const pacing_t &pacing)
        {
            if (!state.initialized)
            {
                // A row is a row of the process: said before init it would be kept until init
                // put the whole state back to nothing, and the app told nothing of it.
                set_error("application::set_pacing: before application::init");
                return;
            }
            if ((uint32_t)activity >= ACTIVITY_COUNT)
            {
                set_error("application::set_pacing: no such level of activity (%u)", (uint32_t)activity);
                return;
            }
            float32_t held = _rate_in_force();
            state.pacing[(uint32_t)activity] = _row_said(pacing);
            _slot_follow(held, state.last_ticks); // where the rate in force moved: the next slot by it, from this iteration's begin
        }

        void set_pacing(const pacing_table_t &table)
        {
            if (!state.initialized)
            {
                set_error("application::set_pacing: before application::init");
                return;
            }
            float32_t held = _rate_in_force();
            state.pacing[(uint32_t)activity_t::foreground] = _row_said(table.foreground);
            state.pacing[(uint32_t)activity_t::background] = _row_said(table.background);
            state.pacing[(uint32_t)activity_t::unseen] = _row_said(table.unseen);
            _slot_follow(held, state.last_ticks);
        }

        pacing_t pacing(activity_t activity) { return (uint32_t)activity < ACTIVITY_COUNT ? state.pacing[(uint32_t)activity] : pacing_t{}; }
        activity_t activity() { return state.activity; }

        // **A turn of the loop, asked from any thread - and with it, or not, a frame.** One word
        // and the platform's post - made whenever the turn's half of the word goes up,
        // **whatever the loop is doing**: SDL posts its own wake only while it believes the loop
        // is waiting, which is the window it loses a wake in. The wait asks the word before it
        // blocks and its block finds the post; a turn takes the word at its top. Any number of
        // wakes before a turn are one exchange that posts and loads that do not - and one more
        // exchange, with no post, where a frame is asked of a turn already asked without one.
        // Its caller takes no lock the main thread can hold - not SDL's queue, and not the lock
        // SDL holds around its event watches, inside which a live tick's whole frame runs and
        // may be waiting on the very thread that wakes. Not for a signal handler: the post
        // allocates and locks. Where the wait is sliced there is no post to make, the word being
        // read every slice.
        static void _wake_ask(int32_t halves)
        {
            if (atomic_load(&g_wake_armed) == 0)
            {
                return;
            }
            for (;;)
            {
                int32_t asked = atomic_load(&g_wake_asked);
                if ((asked & halves) == halves)
                {
                    return; // asked already, the whole of it: a load, and nothing written or posted
                }
                if (atomic_compare_exchange(&g_wake_asked, asked, asked | halves))
                {
                    if ((asked & WAKE_TURN) == 0)
                    {
#if defined(__APPLE__)
                        _apple_wake_post();
#endif
                    }
                    return;
                }
            }
        }

        // What hands the main thread something asks for the turn that will find it, and the
        // hook that turn runs says whether a frame follows (`_frame_wanted`). What an app asks
        // from a thread of its own is for the app's sake by definition: a frame.
        void _wake() { _wake_ask(WAKE_TURN); }
        void wake() { _wake_ask(WAKE_TURN | WAKE_FRAME); }

        // **A number of seconds from now as a time on the counter, or no time at all** (internal.h).
        // The product is asked before it is narrowed: past 2^63
        // the conversion to ticks is undefined - it saturates here - and the sum with now wraps
        // to a time already past, so that a frame asked for "never", or a thousand centuries on,
        // was a frame at once; and asked again from that frame, a loop that never slept.
        bool _ticks_after(uint64_t now, uint64_t frequency, float64_t seconds, uint64_t *ticks)
        {
            float64_t ahead = (seconds > 0.0 ? seconds : 0.0) * (float64_t)frequency; // a time past, and no number at all, are now
            if (!(ahead < 9223372036854775808.0) || now >= (1ull << 63))
            {
                return false; // no end, or past what the counter holds: no time at all
            }
            // **Rounded up**: a wait that ends a fraction of a tick short of the
            // time asked wakes for a frame that finds nothing changed and asks again for the hair.
            uint64_t whole = (uint64_t)ahead;
            *ticks = now + ((float64_t)whole < ahead ? whole + 1 : whole);
            return true;
        }

        // A time asked by, in seconds from now: one already past is now, and **the nearer of
        // several wins**. One arithmetic for both that are asked so - the turn a system asks
        // for, which is put down as the next turn's hooks begin, and the frame an app does,
        // which is put down as a frame is about to be called. Neither is a timer: nothing is
        // owed at a time by something that may no longer want it, and whoever still wants one
        // asks again. **A time of no end is nothing asked**: what was asked before it stands.
        static void _ask_by(asked_by_t *by, float64_t seconds)
        {
            uint64_t ticks = 0;
            if (!_ticks_after(SDL_GetPerformanceCounter(), state.perf_freq, seconds, &ticks))
            {
                return; // a time of no end is nothing asked: what was asked before it stands, and a later asking is taken
            }
            if (!by->asked || ticks < by->ticks)
            {
                by->ticks = ticks;
                by->asked = true;
            }
        }

        void _iteration_by(float64_t seconds) { _ask_by(&state.turn_by, seconds); }

        void request_frame(float64_t seconds)
        {
            if (!state.initialized)
            {
                // `init` begins with the state put back to nothing: a request kept until then
                // would be thrown away with nobody told, as a row of the pacing was.
                set_error("application::request_frame: before application::init");
                return;
            }
            _ask_by(&state.frame_by, seconds);
        }

        // ---- what the loop owes, and one verdict of rest ------------------------------

        // Read at a frame's end: the frame asked by stands from inside this frame (`_frame_begin` put the last one
        // down), and the turn a system asked by is what this iteration's hooks asked again (`_iterate` put the last
        // one down before them).
        demand_t demand()
        {
            demand_t answer = {INFINITY, INFINITY, INFINITY, false, 0};
            if (!state.initialized)
            {
                return answer;
            }
            uint64_t now = SDL_GetPerformanceCounter();
            if (state.frame_by.asked)
            {
                answer.frame = _seconds_until(now, state.frame_by.ticks, state.perf_freq);
            }
            if (state.turn_by.asked)
            {
                answer.turn = _seconds_until(now, state.turn_by.ticks, state.perf_freq);
            }
            if (state.gamepads_started)
            {
                answer.gamepad = state.gamepad_count ? PACING_SLICE : GAMEPAD_ENUMERATION_INTERVAL; // as `_wait_plan` asks it
            }
            answer.woken = atomic_load(&g_wake_asked) != 0 || state.turn_owed;
            answer.reasons = state.demand_reasons;
            return answer;
        }

        float64_t next_turn(const demand_t &demand)
        {
            if (demand.woken)
            {
                return 0.0;
            }
            return minimum(demand.frame, minimum(demand.turn, demand.gamepad));
        }

        // Not begun until its first frame is judged: what an app does between this and that frame is its setup.
        void rest_begin(rest_t *rest)
        {
            *rest = {};
            rest->next = INFINITY;
        }

        rest_verdict_t rest_judge(rest_t *rest, float32_t next_ui)
        {
            demand_t asked = demand();
            float64_t next = INFINITY;
            rest_asker_t asker = rest_asker_t::none;
            const float64_t times[] = {(float64_t)next_ui, asked.frame, asked.turn, asked.gamepad, asked.woken ? 0.0 : (float64_t)INFINITY};
            const rest_asker_t askers[] = {rest_asker_t::ui, rest_asker_t::frame, rest_asker_t::turn, rest_asker_t::gamepad, rest_asker_t::woken};
            for (uint32_t index = 0; index < PYCO_COUNT_OF(times); index++)
            {
                if (times[index] < next)
                {
                    next = times[index];
                    asker = askers[index];
                }
            }
            if (!rest->begun)
            {
                rest->begun = true;
                rest->began = state.time; // the state's first frame: its window starts here
            }
            float64_t held = state.time - rest->began;
            rest->reasons = asked.reasons;
            if (asked.reasons == 0 && next > REST_WINDOW)
            {
                rest->held = held;
                rest->next = next;
                rest->asker = asker; // none, or what a deadline past the window was
                return rest_verdict_t::at_rest;
            }
            if (held > REST_WINDOW)
            {
                rest->held = held;
                rest->next = next;
                rest->asker = asker;
                return rest_verdict_t::not_at_rest;
            }
            return rest_verdict_t::waiting;
        }

        static const char *_asker_words(rest_asker_t asker)
        {
            switch (asker)
            {
            case rest_asker_t::none:
                return "nothing";
            case rest_asker_t::ui:
                return "a ui context's next frame";
            case rest_asker_t::frame:
                return "a frame the app asked for";
            case rest_asker_t::turn:
                return "a turn a system asked for";
            case rest_asker_t::gamepad:
                return "the gamepad search";
            case rest_asker_t::woken:
                return "a wake waiting";
            }
            return "nothing";
        }

        const char *rest_describe(const rest_t &rest, allocator_t *allocator)
        {
            if (rest.asker == rest_asker_t::none && rest.reasons == 0)
            {
                return string_format(allocator, "nothing asked");
            }
            if (rest.reasons == 0 && rest.next > REST_WINDOW)
            {
                uint64_t on = rest.next > 359999.0 ? 359999u : (uint64_t)rest.next;
                return string_format(allocator, "a deadline in %u:%02u:%02u (%s)", (uint32_t)(on / 3600), (uint32_t)(on / 60 % 60), (uint32_t)(on % 60), _asker_words(rest.asker));
            }
            char had[160] = {};
            if (rest.reasons)
            {
                static const char *const NAMES[] = {"the first turn", "an event told", "a wake taken", "a frame asked come due", "something delivered"};
                uint32_t length = (uint32_t)snprintf(had, sizeof(had), "the frame had");
                const char *separator = " ";
                for (uint32_t bit = 0; bit < PYCO_COUNT_OF(NAMES) && length < sizeof(had); bit++)
                {
                    if (rest.reasons & (1u << bit))
                    {
                        length += (uint32_t)snprintf(had + length, sizeof(had) - length, "%s%s", separator, NAMES[bit]);
                        separator = ", ";
                    }
                }
            }
            if (rest.next == INFINITY)
            {
                return string_format(allocator, "%s", had);
            }
            const char *nearest = string_format(allocator, "%s in %.3f s", _asker_words(rest.asker), rest.next);
            return rest.reasons ? string_format(allocator, "%s; %s", had, nearest) : nearest;
        }

        // The display: SDL's word is the one kept, so there is nothing of it in `state` - the
        // getter reads SDL, and a program that called SDL itself is read as it left it.
        void keep_display_awake(bool keep)
        {
            if (!state.initialized)
            {
                // Said before init it would be lost there: init starts asleep-allowed, by its hint.
                set_error("application::keep_display_awake: before application::init");
                return;
            }
            if (!(keep ? SDL_DisableScreenSaver() : SDL_EnableScreenSaver()))
            {
                set_error("application::keep_display_awake: %s", SDL_GetError()); // a video driver with no screen saver of its own
            }
        }

        bool display_kept_awake() { return !SDL_ScreenSaverEnabled(); } // false before init and after shutdown: SDL answers "enabled" where video is not up

        void _frame_wanted() { state.frame_wanted = true; }

        float64_t _time_since()
        {
            if (!state.initialized)
            {
                return 0.0;
            }
            uint64_t ticks = SDL_GetPerformanceCounter();
            return ticks > state.last_ticks ? (float64_t)(ticks - state.last_ticks) / (float64_t)state.perf_freq : 0.0;
        }

        void _set_wait(bool sliced, void (*before_block)(void *user_data), void *user_data)
        {
            state.wait_sliced = sliced;
            state.wait_before_block = before_block;
            state.wait_user_data = user_data;
        }

        allocator_t *allocator() { return state.allocator ? state.allocator : allocator_default(); }

        float64_t time() { return state.time; }
        float32_t delta_time() { return state.delta_time; }
        uint64_t frame_index() { return state.frame_index; }

    } // namespace application
} // namespace pyco
