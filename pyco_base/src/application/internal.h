#pragma once
// pyco_base/src/application/internal.h - the module's private state, shared by the files in
// pyco_base/src/application/: application.cpp (the process - init, shutdown, hooks, the loop, time),
// window.cpp (displays, windows, their state, the custom titlebar and the hit test),
// events.cpp (the SDL event translation), input.cpp (keyboard, mouse, controllers, the text
// input session), surface.cpp (a CPU image presented on a window), system.cpp (cursors,
// message boxes, the clipboard, the application's icon) and drag.cpp (the drag in flight, one
// per process), plus apple.mm on macOS. Never public.
//
// What other modules reach for - _sdl_window, _add_hook, _hit_test_draggable, _key_name, the
// window surface, the drag session and the _apple_* calls - stays in ../internal.h, since ui and
// graphics are the ones asking. This header is the half nothing outside application may see.
//
// Unlike ui, whose state is per context and reached through a handle, application is the one
// process-wide module: there is exactly one `state`, and every file here works on it directly.
// An accessor per field would be a hundred functions saying nothing.

#include "../internal.h"

namespace pyco
{
    namespace application
    {

        struct window_slot_t
        {
            SDL_Window *sdl;
            SDL_WindowID id;
            bool has_focus;
            bool mouse_inside;
            bool close_requested;
            bool no_quit_on_close;
            // **What the app asked of the window**: made hidden, `hide()` - the one thing SDL
            // cannot say. SDL's hidden flag is one bit for two askers: the app that hid its
            // window, and the OS that hid the application (Command-H orders every window out,
            // and SDL reports each hidden). A window SDL reports *shown* is on show whoever
            // asked. Three writers, **each as the thing happens**, on the main thread and so in
            // order: made hidden; `hide()`, before it calls SDL; and SDL's own "shown", inside
            // SDL's send of it (the event watch) - which is what `show()` causes, and never
            // where that event is later told, by when a `hide()` that followed it would be
            // written over. SDL's "hidden" writes nothing: it cannot say who asked. This is the
            // window's own word; what is asked is `_hidden_by_app`, which asks its parents' too.
            bool hidden_by_app;
            bool custom_titlebar;
            float32_t titlebar_height;               // set_titlebar_height: 0 -> the system's
            bool in_fullscreen, in_maximized;        // tracked from the events, in queue order
            int32_t windowed_width, windowed_height; // last size seen outside fullscreen / maximized: what a re-applied custom titlebar restores
            // Its origin in desktop points **in the order its moves are queued**:
            // read at its making, and written as each move is translated - a move the app asks for
            // included, which SDL queues from inside its own call - so a point of one of its events,
            // added to the origin as it stood when that event was translated, is the desktop point
            // the event was at.
            int32_t origin_x, origin_y;
            // **What a case's stand-in did with the window**: under the stand-in
            // `show`, `hide` and `raise` are recorded here and not carried out, so a case that tears
            // a tab out on hidden windows puts nothing on the screen - whether it is on show, from
            // `!hidden` at its making, and when it was last raised, the latest being the key one.
            bool stood_shown;
            bool stood_activated; // ... and whether its last show took the keyboard: `show` does, `show_without_activating` not
            uint64_t stood_raised;
            uint32_t stood_titles; // ... and how many times it was titled (a long name retitles once)
            hit_test_callback_t hit_test;
            void *hit_test_user_data;

            bool key_down[KEY_COUNT];
            bool key_pressed[KEY_COUNT];
            bool key_released[KEY_COUNT];
            key_t chord_key[KEY_COUNT];    // by position: the key its chord matches, read at its press and kept to its release
            bool chord_pressed[KEY_COUNT]; // by the key a chord matches: pressed this frame (chord_pressed)

            bool mouse_down[MOUSE_BUTTON_COUNT];
            bool mouse_pressed[MOUSE_BUTTON_COUNT];
            bool mouse_released[MOUSE_BUTTON_COUNT];
            vector2_t mouse_position;
            vector2_t mouse_delta;
            vector2_t mouse_wheel;
            float32_t pinch_scale; // the net of this frame's pinch_updates; 0 in a slot no poll has reached yet, which pinch_scale() reads as 1
            bool pinching;         // a pinch is in flight: set at begin, cleared at end, and so not per frame
            uint32_t drop_takers;  // contexts that take drops on it (`_drop_taker`): a drag from another application over it is read ahead and gathered only while there is one
        };

        // A pad pyco base has opened. The slot lives as long as the device does; removal
        // invalidates the generation, so a handle kept by a player slot goes stale instead of
        // silently naming whatever was plugged in next.
        struct gamepad_slot_t
        {
            SDL_Gamepad *sdl;
            SDL_JoystickID id;
            bool button_down[GAMEPAD_BUTTON_COUNT];
            bool button_pressed[GAMEPAD_BUTTON_COUNT];
            bool button_released[GAMEPAD_BUTTON_COUNT];
        };

        struct hook_t
        {
            update_hook_t update; // null = a tombstone: removed while the hooks were being run
            void *user_data;
        };

        struct clipboard_flavor_slot_t // one mime type of a copy
        {
            char *mime_type; // ours, and the string `_clipboard_provide` matches the OS's ask against
            void *data;      // staged bytes the OS may read at any time, a zero byte past them (`_clipboard_terminated`); null until a lazy provider has produced them, and null forever for one that refused
            size_t size;     // the flavour's bytes; the block is one more, so the free is `size + 1`
            bool produced;   // the provider has been asked for this flavour, whatever it answered: once per flavour, not once per ask
        };

        // **One copy, and the callbacks belong to it rather than to the module.** SDL hands the
        // `userdata` it was registered with to both the provide and the cleanup callback, and
        // that is not a convenience: `SDL_SetClipboardData` calls the *previous* copy's cleanup
        // from inside itself, after the new one has been built. A cleanup that freed "whatever
        // the module currently holds" therefore frees the **new** copy, and SDL goes on to
        // duplicate the mime types out of memory it has just given back - which reads fine often
        // enough to survive one call and trap on the next. Each copy is heap-owned
        // and the cleanup frees the copy it was handed; `state.clipboard_copy` only says which
        // one is live, so `clear_clipboard` knows whether there is anything of ours to give up.
        struct clipboard_copy_t
        {
            clipboard_flavor_slot_t *flavors;
            uint32_t count;
            clipboard_provide_t provide; // null = the eager form: every slot's bytes are staged already
            void *user_data;             // the caller's, which must outlive the copy
        };

        // ---- the wheel's source ------------------------------------------------------
        // SDL 3.4's wheel event says nothing about what made it, and AppKit says it outright -
        // so on macOS an SDL event watch (apple.mm) reads the scroll AppKit is dispatching at the
        // moment SDL pushes the wheel event made from it, and records what made that event under
        // its own timestamp; the translation of the same event takes the record (events.cpp).
        // Everything here but the reading of [NSApp currentEvent] is plain data and pure
        // functions, so every rule of it is checked headlessly on any platform.

        // What AppKit says about the scroll it is dispatching, as apple.mm reads it off the NSEvent.
        // AppKit's NSEventPhase, a bit each, mirrored so that the pure half needs no AppKit
        // (apple.mm asserts the two agree). A scroll's `phase` is the fingers' and its
        // `momentumPhase` the glide's after them; 0 is none.
        constexpr uint32_t APPKIT_PHASE_BEGAN = 1;
        constexpr uint32_t APPKIT_PHASE_STATIONARY = 2;
        constexpr uint32_t APPKIT_PHASE_CHANGED = 4;
        constexpr uint32_t APPKIT_PHASE_ENDED = 8;
        constexpr uint32_t APPKIT_PHASE_CANCELLED = 16;
        constexpr uint32_t APPKIT_PHASE_MAY_BEGIN = 32;

        struct appkit_scroll_t
        {
            const void *identity;                           // the NSEvent: compared, never dereferenced
            bool precise;                                   // hasPreciseScrollingDeltas
            uint32_t phase;                                 // phase: the fingers' (APPKIT_PHASE_*); 0 = none
            uint32_t momentum_phase;                        // momentumPhase: the glide after them; 0 = none
            float64_t delta_x, delta_y;                     // deltaX / deltaY, what SDL reads from a wheel
            float64_t scrolling_delta_x, scrolling_delta_y; // scrollingDeltaX / Y, what SDL reads from a precise device
        };

        // **A swipe's number**, kept from every scroll AppKit dispatches -
        // the ones SDL drops for travelling nowhere included, which are a swipe's touch, its lift
        // and its glide's end. It goes up where fingers come down on the pad (`may begin`, or a
        // `began` or a `changed` with none before it); a glide keeps the number of the swipe it
        // follows, AppKit sending one only after a swipe.
        struct wheel_gesture_state_t
        {
            uint64_t serial; // the swipe's number; 0 = none seen
            bool touching;   // the fingers are on the pad
            bool gliding;    // AppKit glides on after them
        };

        struct wheel_source_record_t
        {
            uint64_t timestamp;    // the SDL event's own, in SDL's clock
            wheel_source_t source; // never unknown in a live record, so a zeroed one matches nothing
            // How far AppKit said the scroll goes, where it said so in points: the scrolling
            // deltas of a scroll that has precise ones, x negated as SDL negates it. `has_points`
            // is `hasPreciseScrollingDeltas` and nothing else - never read off the source, which
            // is continuous for a phase alone too.
            bool has_points;
            float32_t points_x, points_y;
            wheel_phase_t phase; // the fingers or the glide, of a scroll in a swipe; unknown of any other
            uint64_t gesture;    // the swipe it belongs to; 0 = none
        };

        // One per wheel event between the push and its translation - a pump's worth, which is a
        // handful a frame and a few hundred after a stall long enough to matter. A ring and not a
        // list, because nothing in it is released: a record whose event never reached the queue
        // (a full one refuses it after the watch has run) is written over when the ring comes
        // round, and an event whose record was written over reads as `unknown`, which is true.
        constexpr uint32_t WHEEL_SOURCE_RECORDS = 256;

        // The drag in flight (drag.cpp): its flavours, their mime types and their bytes in **one
        // block**, so the end is one free whatever the payload held. The block remembers the
        // allocator it came from, because the session is the one part of this module a process
        // uses without init - a headless ui begins it on the default allocator - and a later init
        // must still be able to give it back to the right one.
        struct drag_session_t
        {
            uint64_t serial; // its identity; 0 = no drag in flight
            void *block;
            size_t block_size;
            allocator_t *allocator;
            clipboard_flavor_t *flavors; // into the block, in the source's order
            uint32_t count;
            uint32_t operations; // what the source allows, never 0: an unsaid set is DROP_COPY
            bool carried;        // nothing holds it: it was picked up and is put down, where a held one ends with the button that holds it. Said at its begin and fixed for its length
            bool external;       // it was begun from a drag out of another application: said at its begin too
            // **Where a drag that crosses windows is** (`_drag_cross`): the
            // windows it may cross are `application_state_t::drag_windows`; and for a held one the
            // window and the button that hold it, the window of the set its desktop point was last
            // over - invalid where it is over none of them - and the point in that window, and
            // whether the holding button came up with it in another window than the holding one.
            bool crosses;
            window_t holder;
            mouse_button_t holder_button;
            window_t place_window;
            float32_t place_x, place_y;
            bool released;
            // **Where it is on the desktop, and the window it moves**: the point
            // as the holding window's events make it - a carried drag's as the window each event
            // is of - known from its begin (`located`), and the window a drag moves, which the
            // window under a point is asked below, and whether that window is the drag's picture.
            bool located;
            float32_t desktop_x, desktop_y;
            window_t moved;
            bool picture;
        };

        // ---- a drag from another application -----------------------
        // What one such drag carries, in one growing block: its files' paths, each ended by a
        // NUL, one after another - or its text, ended by one NUL that `size` does not count.
        struct drop_content_t
        {
            list_t<char> bytes; // on the application's allocator as it was when the first byte came
            size_t size;        // files: the paths with their NULs; text: the text without its NUL
            uint32_t count;     // files: how many
            bool files;         // files, and not text
            bool refused;       // a piece's room was refused: the content is lost whole, never handed on short
        };

        // What the drag pasteboard was last read at, and whether that read may be used again
        // (`_drop_board_decide`): the pasteboard outlives the drag that wrote it, so its change
        // count is what tells a drag that left and came back - the same count, read once - from
        // one that is over, and both from the drag the process began with on the board.
        struct drop_board_t
        {
            int64_t start;  // the count when the process began: what is on the board at that count was put there by no drag this process has seen begin
            bool started;   // ... and it was noted
            int64_t count;  // the count at the begin of the drag in hand
            bool counted;   // ... and it was asked
            int64_t read;   // the count `ahead` was read at
            bool known;     // ... and there is such a read
            int64_t spent;  // the count of the last drag that was dropped here: that drag is over, and the board is whatever it left
            bool has_spent; // ... and there is one
        };

        struct drop_state_t
        {
            uint64_t id;          // the OS drag last begun, out of the sessions' own counter; 0 = none yet
            bool in_flight;       // ... and it is over `window` still: between its begin and its end
            window_t window;      // invalid where the OS named none
            bool placed;          // it has been somewhere: `x`, `y` are its last position
            float32_t x, y;       // window points
            bool gathers;         // what it drops is kept for a session to be begun from
            bool sent;            // a file or a line of text has come since its begin: it is a drop
            bool dropped;         // it ended, as a drop
            bool agrees;          // ... and what was read ahead of it is what was dropped
            bool ahead_applies;   // `ahead` is this drag's: read at its begin, or read before at the count the board still has
            drop_content_t ahead; // what was read of the drag pasteboard, at the count `board.read`
            drop_content_t late;  // what SDL has sent of this drag's drop
            drop_board_t board;
            bool mismatch_warned;           // the read and a drop differed, and it was said: once a process
            list_t<_drop_record_t> records; // this poll's
        };

        // What activity is decided from, read in one place (`_activity_inputs`): whether the
        // application is the one in front, how many windows it has on show, and how many of those
        // nobody can see.
        struct activity_inputs_t
        {
            bool active;
            uint32_t on_show;
            uint32_t unseen;
        };
        using activity_inputs_function_t = activity_inputs_t (*)(void *user_data);
        using window_unseen_function_t = bool (*)(void *user_data, window_t window);

        // A time something is asked by, on the performance counter: the turn a system asks for
        // (`_iteration_by`) and the frame an app does (`request_frame`). The two differ in what
        // the time is for and in how long it stands, and in nothing else.
        struct asked_by_t
        {
            bool asked;
            uint64_t ticks;
        };

        // **The menu bar's table** (menu.cpp): one entry an item, in the order the bar is
        // walked - the menus in order, each item before its submenu's - and an entry's place is the
        // tag on the OS's item made of it. The platform appends the items it makes itself (Hide,
        // Minimize, Quit...), so every chord the bar holds is here: what `_menu_holds` reads.
        struct _menu_entry_t
        {
            uint64_t id; // 0 for the platform's own items
            key_t key;
            uint32_t modifiers;
            menu_role_t role;
            bool disabled;
            bool checked;
            bool separator;
        };

        struct application_state_t
        {
            bool initialized;
            allocator_t *allocator;
            bool quit_requested;
            bool app_answers_quit; // description_t's: the OS's quit and a quitting window's close told, ending nothing

            pool_t<window_slot_t> windows;
            pool_t<gamepad_slot_t> gamepads;
            uint32_t gamepad_order[MAXIMUM_GAMEPADS]; // slot indices in the order the OS reported them: what gamepad_at walks
            uint32_t gamepad_count;
            hook_t hooks[MAXIMUM_HOOKS];
            uint32_t hook_count;
            bool dispatching_hooks; // a hook's callback may unhook: remove tombstones, compact after

            // The loop (application.cpp). `run`'s frame, for as long as run is in progress - and
            // the one flag a live tick asks: **pyco base is inside its own pump**, the one place the
            // OS can hold the main thread, and where pyco base is at rest - no batch half drained,
            // no hook mid-dispatch, no frame open. `_pump` puts it up and takes it down, and it is
            // down for the length of a live tick's own iteration and frame, so a tick that arrives
            // inside them nests nothing. Main thread only.
            frame_callback_t run_frame; // null = run is not in progress
            void *run_user_data;
            bool pumping;

            // Pacing (application.cpp). One row a level; the level as the last iteration decided
            // it, and with it whether the process has a window on show - one reading of the
            // windows, one decision; and **the slot** - when the next iteration may begin, in the
            // performance counter's ticks, where the rate in force says a cap (`_rate_of`: the
            // row's, else the level's own). One slot and one function that says whether it is
            // reached, asked by the pump's wait and by a live tick alike; laid again wherever
            // the rate in force is not what it was.
            pacing_t pacing[ACTIVITY_COUNT];
            activity_t activity;
            bool on_show; // a window the app has on show, seen or not: what the level's own rate behind another application stands on
            bool slot_set;
            uint64_t slot;
            // A case's own answer to what activity is decided from, in the platform's stead: no
            // headless process can be made the one in front, and no hidden window covered.
            activity_inputs_function_t activity_inputs;
            window_unseen_function_t window_unseen; // ... and to whether one window is seen, which graphics and a software ui ask
            void *activity_inputs_user_data;

            // The wait (application.cpp). A turn that is owed whatever else is true - the first
            // after init, and `run`'s first; the nearest time a system asked a turn by, standing
            // until the next turn; when SDL was last pumped, which is what holds the pumps of a
            // wait a slice apart while the OS has something; and, for the event watch,
            // whether the main thread is inside the platform's wait with nothing yet posted to
            // return it - where an SDL event made on this thread has to, and puts the flag down
            // as it does, so it is once a wait. Main thread only: what another thread may touch
            // of the wait is not here (application.cpp, the wake's two words).
            bool turn_owed;
            asked_by_t turn_by;
            uint64_t last_pump;
            bool waiting;
            bool gamepads_started; // the subsystem is: a pad plugged in is found by looking, so a wait has an end
            // A case's own say over the wait: the sliced one on a machine that has the
            // platform's, and a function called between the wait's question and its block.
            bool wait_sliced;
            void (*wait_before_block)(void *user_data);
            void *wait_user_data;

            // The frame's question (application.cpp, `_frame_due`): what this iteration found
            // that makes it one a frame follows, under a row that waits for a reason. Three are
            // the iteration's own - two assigned as the turn takes what asked for it, the third
            // raised by its hooks and put down by `_iteration_reset` - and the fourth is the
            // time the app asked a frame by, which stands until a frame is about to be called.
            bool frame_first;  // it took the turn that was owed: an application's first, and `run`'s
            bool frame_woken;  // it took a wake that asked for a frame: `wake()`, and not `_wake()`
            bool frame_wanted; // one of its own hooks said so (`_frame_wanted`)
            asked_by_t frame_by;
            // What the iteration had for the app, as `demand()` says it: the frame's question
            // asked as `on_demand` asks it whatever row is in force, once the iteration's hooks have run -
            // with a wake counted whichever half it asked for, a system's turn being a turn of the process.
            bool woke;               // it took a wake: `wake()` or a system's `_wake()`
            uint32_t demand_reasons; // DEMAND_*

            // The clock. An iteration's time is read once, after its pump: `time` and
            // `last_ticks` are the last iteration's, whatever it was - and `last_ticks` is what a
            // live tick under a cap is asked of. `frame_ticks` is the last iteration a frame
            // followed, which is what `delta_time` is taken from: the two are one number only
            // where every iteration is a frame. The counter and the delta move as a frame is
            // about to be called (`_frame_begin`), and nowhere else.
            uint64_t perf_freq;
            uint64_t start_ticks;
            uint64_t last_ticks;
            uint64_t frame_ticks;
            float64_t time;
            float32_t delta_time;
            uint64_t frame_index;

            list_t<event_t> events;
            bool events_overflow_warned;
            uint64_t events_told; // every event a poll was handed, kept or not: what two drop positions with nothing told between them are folded by

            // The window a pinch in flight belongs to, decided at its begin and kept until its
            // end. The OS names no window on any of the three events, so each would otherwise be
            // stamped with wherever the pointer happens to be at the time - and an end that
            // landed on a different window than the begin would leave the first one `pinching`
            // for the rest of the process, with the net of a gesture split between the two.
            window_t pinch_window;
            bool pinch_in_flight; // ... and whether a begin was actually seen, which is what makes the begin's answer authoritative even when it named no window: a gesture that started over nothing is nobody's for its whole length, exactly as it is in the ui core

            // What the platform said made each wheel event not yet translated (the ring above),
            // and the scroll the last one recorded was made from. SDL makes at most one wheel
            // event of a scroll, so a scroll that has been claimed answers for nothing else - not
            // a wheel event a program pushes later while that scroll is still AppKit's current
            // event. Main thread only: the watch records nothing on any other.
            wheel_source_record_t wheel_sources[WHEEL_SOURCE_RECORDS];
            uint32_t wheel_source_next;          // where the next record goes: the oldest one, once the ring has come round
            const void *wheel_scroll_claimed;    // an identity, never dereferenced; apple.mm holds the NSEvent itself, so the address cannot be a newer scroll's while it is here
            wheel_gesture_state_t wheel_gesture; // the swipe as it is now: AppKit's report on every scroll, through apple.mm's monitor

            // The copy we have on the clipboard now, or null. One copy is several mime types -
            // tab-separated values *and* `text/html` is what every spreadsheet reads on a paste -
            // so a copy is an array of flavours and not one buffer. Which copy the OS is talking
            // to comes from the callback's `userdata` and never from here; this field is only
            // "is one of ours live", which is what `clear_clipboard` asks.
            clipboard_copy_t *clipboard_copy;

            drag_session_t drag;  // the drag in flight, or none
            uint64_t drag_serial; // the last serial a begin handed out: **never reset**, by init or shutdown either, so a serial is never handed out twice in a process
            drop_state_t drop;    // the drag from another application last over a window, and what is kept of it
            // A drag that crosses windows: the windows it may cross, and this
            // iteration's records of where it is, cleared with the events. And the case's
            // stand-in for the window under a point, and the iterations reset so far.
            list_t<window_t> drag_windows;
            list_t<_drag_place_record_t> drag_records;
            bool window_stand_in;
            uint64_t stood_raises;                            // ... the raises the stand-in recorded, the stack's order
            display_t stood_displays[MAXIMUM_STOOD_DISPLAYS]; // a case's displays in place of SDL's (`_set_display_stand_in`) ...
            uint32_t stood_display_count;                     // ... how many
            bool display_stand_in;                            // ... and whether they are answered
            uint64_t iteration;

            // The menu bar (menu.cpp): the table, the description's shape and state as
            // last given, whether a bar of the app's is up, and the SDL event a chosen item comes
            // back as - pushed from AppKit's action, so it is told in its place among SDL's own;
            // the process's one type, registered at its first bar (`set_menu_bar`), 0 until then.
            list_t<_menu_entry_t> menu_entries;
            uint64_t menu_shape;
            uint64_t menu_state;
            bool menu_set;
            // **A key the bar took**, by key for the process, never a window's: its repeats and its up are
            // told to nobody, wherever they arrive - ⌘N's New Window takes the focus while N is down, and its up is told
            // to the new window. A fresh press sets it or clears it, as the bar holds it or not.
            bool menu_barred[KEY_COUNT];
            uint32_t menu_event; // 0: none could be registered, and no item is told

            SDL_Cursor *cursors[CURSOR_COUNT]; // system cursors, created on first use
#if !defined(__APPLE__)
            // The application's icon, every window's here: its 1x image with the larger
            // and smaller ones as SDL's alternates, each owning its pixels - what a window made
            // later is handed. macOS keeps it in AppKit, the process's, and nothing of it is here.
            SDL_Surface *icon;
#endif
        };

        extern application_state_t state;

        window_slot_t *_window_slot(window_t window);
        gamepad_slot_t *_gamepad_slot(gamepad_t gamepad);

        // application.cpp
        // A live tick, whoever tells pyco base of one: an iteration that does not pump and then
        // `run`'s frame, where every condition for it holds - they are inside it - and nothing
        // where one does not. And pyco base's one SDL event watch, which SDL calls on whatever
        // thread pushes, for every event **before the event is queued** - so it is where
        // pyco base hears a thing as it happens and not as it is later told. Three readings of
        // it: SDL's expose that is a live tick; an event made on the main thread inside the
        // platform's wait, which has to return that wait; and SDL saying a window is shown.
        void _live_tick();
        bool SDLCALL _event_watch(void *user_data, SDL_Event *event);
        // Pacing. The level, of the three things it is decided from - a pure function, `unseen`
        // decided first; those three as the platform has them now, or as a case's function says
        // (`_set_activity_inputs`: **for a case, and for nothing else**, as the ui clock's
        // `_set_time` is; null puts the platform's answer back). The same call hands over the
        // answer to `_window_unseen` (../internal.h), which is that question of one window.
        activity_t _activity_of(const activity_inputs_t &inputs);
        activity_inputs_t _activity_inputs();
        float32_t _rate_of(activity_t activity, const pacing_t &row, bool on_show); // the rate a level is held to: the row's, else the level's own; 0 = not held. Pure
        // **A number of seconds from now as a time on the performance counter** - pure. A time
        // past and no number at all are now, the safe side: something asked, and at once. **A
        // time of no end is no time, and nothing is asked by it**:
        // infinite, or more ticks on than the counter and the arithmetic hold - 2^63 of them,
        // the bound a rate's period has, the counter itself being under it. The conversion of
        // such a number saturates and the sum wraps, to a time *before* now: "never" asked of
        // the loop was a frame at once, and asked from every frame a loop that never slept.
        bool _ticks_after(uint64_t now, uint64_t frequency, float64_t seconds, uint64_t *ticks);
        bool _rate_counted(float32_t rate, uint64_t frequency); // is this a rate at all: finite, above nothing, its period a whole number of the clock's ticks that can be counted. Pure
        void _set_activity_inputs(activity_inputs_function_t inputs, window_unseen_function_t window_unseen, void *user_data);
        // How long the wait under a cap sleeps next, of the seconds left to its slot - a pure
        // function, so that the wait's shape is asked as arithmetic and not as how late a machine
        // woke: a slice at most, short of the slot by the last step, and then the rest.
        float64_t _wait_step(float64_t remaining);
        // The seconds from one time on the clock to another, of the clock's ticks a second:
        // **nothing, where the second is not after the first**. The one place a difference of
        // two times is taken for the wait, so that a time already past is nothing to wait for
        // by the function that computes it - never a number below nothing handed on, and never
        // the difference of two unsigned times taken as it comes, which for a time past is
        // the clock's whole range less a little. Pure.
        float64_t _seconds_until(uint64_t now, uint64_t time, uint64_t frequency);
        // What one turn of the wait does, of what it knows - pure, and the whole of it, asked
        // as arithmetic for the same reason. **Which of three things it is is a word of its
        // own and never a number's sign**: a wait with no end said as a negative time was one
        // subtraction from a real one, and a plan a hair wrong was then a process asleep with
        // nothing owed - the one wrong answer nobody sees. Every time it is handed is seconds
        // from now as `_seconds_until` says them, so none is below nothing and `seconds` never
        // is. `exact` says the end is a slot: the platform's wait is asked to the last step
        // short of it, and the last step is a sleep.
        enum class wait_kind_t : uint32_t
        {
            sleep = 0, // `seconds` are slept
            until,     // the platform's own wait is asked, for `seconds`
            endless,   // ... or with no end
        };
        struct wait_plan_t
        {
            wait_kind_t kind;
            float64_t seconds;
            bool exact;
        };
        struct wait_inputs_t
        {
            bool reason;           // there is a reason to turn, and the slot is all that holds the loop
            float64_t to_slot;     // seconds to it, where there is a reason
            bool deadline_asked;   // a system asked for a turn by a time ...
            float64_t to_deadline; // ... this many seconds on
            bool frame_asked;      // the app asked for a frame by a time ...
            float64_t to_frame;    // ... this many seconds on: the wait ends at the nearer of the two
            bool gamepads_started;
            uint32_t gamepads_open;
            bool platform;      // the platform's own wait is built here
            bool forced_sliced; // a case's
        };
        wait_plan_t _wait_plan(const wait_inputs_t &inputs);
        // After the platform's wait returned for an event: how long the pump is held off, of the
        // seconds since the last pump and the seconds to the slot - so that pumps are a slice
        // apart while the OS has something, and the hold never reaches into the last step.
        float64_t _wait_hold(float64_t since_pump, float64_t to_slot);
        // A case's say over the wait (`_set_activity_inputs`'s kind: for a case, and nothing
        // else): the sliced wait where the platform's is built, and a function the wait calls
        // between its question and its block. `false, nullptr, nullptr` puts both back.
        void _set_wait(bool sliced, void (*before_block)(void *user_data), void *user_data);

        // events.cpp
        window_t _window_from_sdl_id(SDL_WindowID id);
        window_t _gesture_window(SDL_WindowID id); // ... or, for the window-less gesture events, the window the pointer is in
        touch_device_t _touch_device_from_sdl(SDL_TouchID id);
        uint32_t _modifiers_from_sdl(SDL_Keymod modifier_state);
        void _push_event(const event_t &event);
        void _handle_event(const SDL_Event &sdl_event);
        // The wheel's source. AppKit's report on a scroll as a source: notched when it has no
        // precise deltas, no phase and no momentum phase, continuous otherwise.
        wheel_source_t _wheel_source_from_appkit(bool precise, bool phase, bool momentum_phase);
        // The deltas SDL makes of an AppKit scroll (Cocoa_HandleMouseWheel), as the floats it puts
        // on the wheel event - which is how a watch knows the event in hand is the one SDL made of
        // the scroll AppKit is dispatching, and not one a program pushed while it was current.
        vector2_t _sdl_wheel_deltas(const appkit_scroll_t &scroll);
        // A wheel event SDL is pushing (its timestamp and deltas) beside the scroll AppKit is
        // dispatching: records the scroll's source - and its points, where it has them - under
        // the timestamp when the event is the one SDL made of that scroll, and answers whether it
        // did - the scroll is then claimed.
        bool _wheel_source_observe(const appkit_scroll_t &scroll, uint64_t timestamp, float32_t x, float32_t y);
        // The record made under that timestamp, taken and handed back whole: a second take, and
        // a take of a timestamp nothing was recorded under, answer a zeroed one - unknown, no points.
        wheel_source_record_t _wheel_source_take(uint64_t timestamp);
        // A swipe's number, a step at a time and pure: the state after one scroll AppKit
        // dispatched, of its fingers' phase and its glide's (APPKIT_PHASE_*). Every scroll, the
        // ones SDL drops for travelling nowhere among them - apple.mm's monitor sees them all.
        wheel_gesture_state_t _wheel_gesture_step(wheel_gesture_state_t now, uint32_t phase, uint32_t momentum_phase);
        // ... and taken into the state: what the monitor calls, on the main thread.
        void _wheel_gesture_note(uint32_t phase, uint32_t momentum_phase);

        // window.cpp
        void _apply_custom_titlebar(window_slot_t *slot);
        bool _flags_occluded(SDL_WindowFlags flags); // is_occluded, of a window's flags: the OS says nobody can see it, and the app did not hide it
        // _window_unseen, of the app's word and a window's flags: **on show** - the app has it so -
        // and SDL saying hidden, minimized or occluded: the OS's hide of the application reads
        // as one a window on show cannot be seen through, and the app's own hide as not on show.
        bool _flags_unseen(bool hidden_by_app, SDL_WindowFlags flags);
        // The app's word of a window: its own (`window_slot_t::hidden_by_app`), and that of every
        // window above it - a child goes with its parent.
        bool _hidden_by_app(const window_slot_t *slot);
        SDL_WindowFlags _window_flags(const window_slot_t *slot); // SDL's, hidden as a case's stand-in recorded it where one is on
        SDL_DisplayID _display_id(uint32_t display_index);
        uint32_t _display_index(SDL_DisplayID id);

        // system.cpp
        void _clipboard_shutdown(); // gives the copy on the clipboard back, before SDL_Quit tears the video device down under it
        // The application's icon: the sizes the platforms read, made from one square
        // source by image_thumbnail and never enlarged - every one of ICON_SIZES no larger than
        // the source, the 1x one (`ICON_BASE`) the base; a source smaller than that is the base
        // as it is, with a 16 made from it where it is larger. Ascending; `base` indexes the 1x
        // image. Pure: what set_icon hands the platform, asked of a case without one.
        constexpr uint32_t ICON_SIZES[] = {16, 32, 64, 128, 256, 512};
        constexpr uint32_t ICON_BASE = 32;
        constexpr uint32_t MAXIMUM_ICON_IMAGES = PYCO_COUNT_OF(ICON_SIZES);
        struct icon_images_t
        {
            image_t images[MAXIMUM_ICON_IMAGES];
            uint32_t count;
            uint32_t base;
        };
        bool _icon_make(icon_images_t *icon, const image_t &source, allocator_t *allocator); // false, with set_error and nothing kept, for an empty or a non-square source
        void _icon_free(icon_images_t *icon);
#if !defined(__APPLE__)
        void _icon_apply(SDL_Window *window); // the application's icon onto one window, where there is one
        void _icon_shutdown();                // the surface given back; the windows that held it are gone
#endif

        // drag.cpp
        void _drag_shutdown();                                               // frees a session still held: shutdown's, and init's before it resets the state a headless ui may have begun one in
        void _drag_note_pointer(const event_t &event, uint32_t event_index); // events.cpp: a pointer event of the window holding a drag that crosses windows, just pushed at that index
        void _drop_shutdown();                                               // ... and what is kept of a drag from another application, with this poll's records
        void _drop_forget(window_t window);                                  // that window is going: a drag over it is over, and what was kept of it is given back
        // `_drop_begin` for a begin whose read is already in `state.drop.ahead` or was not made:
        // events.cpp's, which decides by the board's count whether what is kept there applies.
        void _drop_begin_kept(window_t window, bool gathers, bool ahead_applies);
        // Whether `ended` ends something a consumer is holding: the kinds `_push_event` tells past
        // a poll's cap (events.cpp).
        bool _event_ends(event_type_t type);
        // What a begin does with the drag pasteboard, by its change count alone: nothing where the
        // count is the one the process began with or one a drop here retired, the read kept at
        // that count where it is known and not retired, and a new read otherwise.
        enum class drop_read_t : uint32_t
        {
            nothing = 0,
            reuse,
            read,
        };
        drop_read_t _drop_board_decide(const drop_board_t &board, int64_t count);
        // Whether a mouse event for a window an OS drag is over says that drag is over: SDL
        // refuses a drop it cannot take before it sends a complete, and an OS drag is held by a
        // button for its whole length - so a press says so outright, and anything else does once
        // no button is down. `buttons` is the OS's own answer, read beside the call.
        enum class drop_mouse_t : uint32_t
        {
            motion = 0,
            press,
            release,
            wheel,
        };
        bool _drop_fallback(drop_mouse_t kind, uint32_t buttons);
        // Appends to a drop's content: a path with its NUL, or text - a second piece of text
        // after a line feed. And empties one, keeping its block.
        void _drop_content_file(drop_content_t *content, const char *path);
        void _drop_content_text(drop_content_t *content, const char *text, size_t size);
        void _drop_content_clear(drop_content_t *content);

#if defined(__APPLE__)
        // apple.mm: the SDL event watch that reads what made a wheel event while AppKit is still
        // dispatching the scroll SDL made it from. Installed at init, removed before SDL_Quit.
        void _apple_wheel_watch_install();
        void _apple_wheel_watch_remove();
        // apple.mm: whether the application is the active one - the one in front, whose menu bar
        // is showing - as AppKit has it now. A state asked where it is wanted and never tracked.
        bool _apple_application_active();
        // The wait and its wake. `_apple_wait`: until an event is in the
        // application's queue or the seconds are up, true for an event - a time that is
        // nothing, or less, is a look and no wait. `_apple_wait_endless`: until an event is in
        // it, however long. **Nothing is dequeued** by either, so SDL's pump stays the one
        // place an event is handled. Main thread. `_apple_wake_post`: from any thread, an
        // application-defined event into that queue - the event SDL's own wake posts - which
        // a wait that begins after it still finds.
        bool _apple_wait(float64_t seconds);
        bool _apple_wait_endless();
        void _apple_wake_post();
        // A signal that asks the process to quit, heard by a loop that is asleep: SDL's handler
        // only raises a flag its next pump reads, and a blocked wait has no next pump. `note`
        // before SDL_Init reads what SIGINT and SIGTERM were; `install` after it puts a handler
        // in front of SDL's for each that SDL took - SDL's is called first - which writes a byte
        // to a pipe a dispatch source reads to call `_wake`; `remove` before SDL_Quit puts SDL's
        // own back. The pipe and its source are the process's and made once.
        void _apple_signal_note();
        void _apple_signal_install();
        void _apple_signal_remove();
        // apple.mm: a pasteboard as SDL takes one at a drop (Cocoa's performDragOperation) - its
        // files where it holds files, aliases resolved as SDL resolves them, else its string -
        // into `out`, emptied first. **By name**, null being the drag pasteboard: so the reader
        // is checked against a pasteboard a case makes for itself, never the clipboard and never
        // a drag's. False where it holds neither. And the drag pasteboard's change count.
        bool _apple_pasteboard_read(const char *name, drop_content_t *out);
        // apple.mm: the window the window server shows at a desktop point (SDL's coordinates:
        // points, the top left of the primary display the origin), looking below `below` (null:
        // from the front) - `windowNumberAtPoint:belowWindowWithWindowNumber:`, which a probe
        // found exact. Null over another application's window, over the desktop, and
        // wherever no window of the process is shown: a hidden window is under no point.
        SDL_Window *_apple_window_at(float32_t x, float32_t y, SDL_Window *below);
        int64_t _apple_drag_change_count();
        // ... and a pasteboard of a case's own: made under a unique name (written to `name`),
        // filled with files as a file manager writes them or with a string, and released.
        // **For a case, and for nothing else**: these five are how `pyco-base-tests` hands the
        // reader above a pasteboard it knows the contents of. No path of the library or of an
        // app reaches them, and they are no part of the reader.
        bool _apple_pasteboard_make(char *name, size_t capacity);
        void _apple_pasteboard_put_files(const char *name, const char *const *paths, uint32_t count);
        void _apple_pasteboard_put_text(const char *name, const char *text);
        void _apple_pasteboard_put_both(const char *name, const char *path, const char *text); // one item holding a file and a string beside it
        void _apple_pasteboard_release(const char *name);
        // apple.mm: the application's icon - AppKit's, the process's, which SDL's
        // per-window call sets whichever window it is asked of. One NSImage of APPLE_ICON_POINTS,
        // a bitmap of each size, premultiplied and tagged sRGB, handed to setApplicationIconImage;
        // none (`count` 0) hands it nil, which puts the platform's own back. False, with
        // set_error, where a bitmap could not be made.
        bool _apple_set_application_icon(const image_t *images, uint32_t count);
        // ... and read back, for a case: AppKit keeps no bitmap it was handed but one picture of
        // its own, drawn from the one that suits at the image's size in points times the
        // screen's scale. So the reading is that picture, drawn into `out` at its own size (from
        // `allocator`, straight alpha), and the size in points. False where AppKit has no icon.
        bool _apple_application_icon_read(allocator_t *allocator, image_t *out, float32_t *points);
        // ... and, since that picture does not say what it was handed, the bitmap set_icon hands
        // AppKit for `image`, asked whether it is tagged sRGB, which pyco base's pixels are.
        bool _apple_icon_bitmap_srgb(const image_t &image);
        // apple.mm: the close key. The menu bar's item whose action is `performClose:` -
        // SDL's Window > Close, or a bundle's own - gives up its key equivalent while `app_answers`,
        // keeping it on the item, and has it back when not: settled at every init, since the bar is
        // the process's and outlives shutdown. No such item is nothing to give up.
        void _apple_close_key_answered(bool app_answers);
        // ... and for a case, AppKit's bar itself: how many of its items, every submenu's included,
        // hold exactly `key` with exactly `modifiers` (MODIFIER_*, SUPER being Command) among the
        // device-independent modifiers.
        uint32_t _apple_menu_items_for_key(const char *key, uint32_t modifiers);
        // ... and a case's hand on the bar: every Close made to hold `key` and `modifiers`, as an SDL
        // that made another would, or a key come back while the app answers it.
        void _apple_close_key_set(const char *key, uint32_t modifiers);
        // ... how many items close the key window, given up or not: Close keeps its place.
        uint32_t _apple_close_items();
        // ... and the bar asked as a key press asks it: a made Command+`key` (`key_code` the
        // keyboard's) handed to [NSApp mainMenu]'s performKeyEquivalent:, true where an item took it.
        // AppKit says so of a disabled item too, sending it nothing - which is what lets a headless
        // case ask. Asked only while no window is key, `asked` false otherwise: an item that took
        // the key with a window key would close that window.
        bool _apple_menu_takes_command_key(const char *key, uint16_t key_code, bool *asked);
#endif

        // menu.cpp: whether the bar holds `key` with exactly `modifiers` - an item of the
        // app's, enabled or not, or one the platform made; false where no bar of the app's is up, and
        // off macOS, where no bar is shown. And the bar given back at shutdown.
        bool _menu_holds(key_t key, uint32_t modifiers);
        void _menu_shutdown();
        // input.cpp: **the key a chord matches** for the key at `key`'s position - the letter the layout
        // types there, else the position itself. macOS reads the layout's Command layer (apple.mm), with `layout` an
        // input source's id for a case and null for the current one; elsewhere SDL's keycode for the position, its
        // `latin_letters` option on, each the platform's own rule. And a keycode's letter, the half every platform
        // shares: `key_t::a` to `key_t::z` for 'a' to 'z' (either case), else none.
        key_t _chord_key(key_t key, const char *layout);
        key_t _letter_key(uint32_t character);
        size_t _chord_label(key_t key, uint32_t modifiers, const char *layout, char *buffer, size_t size);
        // The most items the platform makes of its own in a bar (macOS: About, Hide, Hide Others, Show All and Quit in
        // the app menu; Minimize, Zoom and Full Screen in the Window menu): what the table holds room for beside the app's,
        // reserved before it is made, so making it asks nothing more of the allocator.
        constexpr uint32_t MENU_PLATFORM_ITEMS = 8;
#if defined(__APPLE__)
        // apple.mm: the app's bar made from the description - every item tagged with its entry's
        // place, the app menu, Window, Help and Services as the system's, and the platform's own
        // items appended to `entries` - and set as the main menu, SDL's kept to be given back. Its
        // state where only the state moved; its key equivalents again where the layout changed; and
        // SDL's bar back.
        void _apple_menu_bar_build(const menu_bar_t &bar, list_t<_menu_entry_t> *entries);
        void _apple_menu_bar_state(const list_t<_menu_entry_t> &entries);
        void _apple_menu_bar_keys(const list_t<_menu_entry_t> &entries);
        void _apple_menu_bar_restore();
        // ... and for a case: the OS's item made of `id`, as an identity (null for none); whether it is
        // enabled, as AppKit asks it, and checked; it chosen as a click chooses it, through its
        // menu; whether the bar is the app's with its Window and Help menus the system's; and a
        // press of the key whose virtual key code is `key_code`, its characters what the layout
        // `layout` names types there with Command held (null: the current one), with
        // `modifiers`, handed to the main menu's performKeyEquivalent: - true where an item took
        // it. Asked only while no window is key, `asked` false otherwise.
        const void *_apple_menu_item(uint64_t id);
        bool _apple_menu_item_enabled(uint64_t id);
        bool _apple_menu_item_checked(uint64_t id);
        bool _apple_menu_choose(uint64_t id);
        bool _apple_menu_bar_is_app(bool *window_menu, bool *help_menu);
        bool _apple_menu_press(uint16_t key_code, uint32_t modifiers, const char *layout, bool *asked);
        // **The layout's Command layer**: the character the key at `key`'s position types with Command held,
        // in the input source `layout` names (its id, com.apple.keylayout.German) or the current one where null - 0
        // for a key that types none; `read` false where no such layout's table could be had. The current layout's
        // table is kept, and dropped where SDL says the keymap changed (`_apple_keymap_changed`), which comes before
        // the press it belongs to.
        uint32_t _apple_command_character(key_t key, const char *layout, bool *read);
        void _apple_keymap_changed();
        // ... and a case's: `layout` (an input source's id) answered wherever the current layout is read - the bar's
        // equivalents, the event's chord key, chord_label - until it is forced back to null, the machine's own.
        void _apple_layout_force(const char *layout);
        // ... and the id of the layout a "current" read answers (`machine` false: a forced one where one is) or the
        // machine's own (`machine` true): a case shows the two are one again once it has put the machine's back.
        bool _apple_layout_id(bool machine, char *buffer, size_t size);
        // ... and an Edit role where the key window would be the system's: whether the role goes to
        // the responder chain with an app window key or not, and some window key or none (`routed`); and where it does,
        // the chain's answer for it - `responder` (an Objective-C object, a case's stand-in) asked to validate it, or
        // sent its action where `perform`.
        bool _apple_menu_role_chain(uint64_t id, bool app_window_key, bool window_key, void *responder, bool perform, bool *routed);
#endif

        // input.cpp
        gamepad_t _gamepad_by_id(SDL_JoystickID id);
        gamepad_t _gamepad_add(SDL_JoystickID id);
        void _gamepad_remove(SDL_JoystickID id);
        void _gamepads_scan();
        void _gamepads_shutdown();
        gamepad_button_t _button_from_sdl(SDL_GamepadButton button);

    } // namespace application
} // namespace pyco
