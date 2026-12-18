#pragma once
// internal.h - shared between pyco base's .cpp files. Never public.

#include "pyco_base.h"
#include <SDL3/SDL.h>
#include <math.h> // floor, ceil: the pixel boundary

// **Built under AddressSanitizer** (the name is pyco_base.h's since (g)): the arenas poison what they
// have not handed out (core/memory.cpp), and a case that reads released bytes on purpose asks the sanitizer instead
// (tests/core).
#if defined(PYCO_ADDRESS_SANITIZED)
#include <sanitizer/asan_interface.h>
#endif

namespace pyco
{

    // ---- core --------------------------------------------------------------------
    // allocator_temporary() is one arena per thread; these attach one to the calling thread.
    struct thread_temporary_t
    {
        arena_t arena;
        allocator_t allocator;
    };
    void _temporary_attach(thread_temporary_t *temporary, allocator_t *backing, size_t block_size); // becomes the calling thread's allocator_temporary()
    void _temporary_detach(thread_temporary_t *temporary);                                          // frees it
    void _arena_fill_set(bool fill);                                                                // the arena_fill_released case alone: the fill set past its once-only rule, to show it off and put it back
    size_t _temporary_used();                                                                       // the calling thread's scratch in use since its last rewind, for a runner that asks its rewind happened
    // The poisoned bytes an arena leaves after each allocation under AddressSanitizer, so a write past one is seen
    // before it reaches the next; none elsewhere. A case that asks where the next allocation lands
    // reads it here.
#if defined(PYCO_ADDRESS_SANITIZED)
    constexpr size_t _ARENA_REDZONE = 16;
#else
    constexpr size_t _ARENA_REDZONE = 0;
#endif
    void _temporary_idle();                                                                    // the calling thread's idle edge: its scratch's window closed, once an idle, and its trim asked
    const arena_t *_temporary_arena();                                                         // the calling thread's scratch arena, read-only, for a case; null where it has none
    void _set_main_thread();                                                                   // application::init; is_main_thread() otherwise picks the first caller
    SDL_Thread *_thread_start(SDL_ThreadFunction function, const char *name, void *user_data); // every thread pyco base makes starts here - thread_create(), jobs workers - and is marked made
    bool _thread_made();                                                                       // a thread pyco base made has started in this process: arena_fill_released() is refused past it
    void _sdl_assertions_install();                                                            // pyco base's SDL assertion handler, decided once a process: before the first SDL call of application's init, graphics::create and audio::create
    int64_t _sdl_assertions_answered();                                                        // SDL assertions that handler answered since the process began: each runner ends asking it moved only by its own case

    // Fires `callback` on the calling thread as that thread exits, for per-thread state that
    // has to be handed back (graphics' staging rings). Registrations are per thread and may be
    // stacked; the most recent runs first. Rides SDL's TLS destructor, so it covers every
    // thread pyco base creates - thread_create() and jobs workers - but not the main thread,
    // whose shutdown paths run explicitly. A thread_local with a destructor is the shape this
    // would otherwise take; destructors are not available here.
    // Inside the callback the thread is still itself: thread_id() returns the same value it
    // returned in the thread body, so a callback can still find state keyed on it.
    void _on_thread_exit(void (*callback)(void *user_data), void *user_data);

    // ---- the pixel boundary --------------------------------------------------
    // **The one place a float becomes an integer is `float_to_integer`** (pyco_base.h, beside `clamp`): public,
    // so a component - built on the public core alone - and an app's own control have the door the core has. The
    // two below are the core's own shapes of it.

    // [from, to) as the whole pixels it touches - `from` floored, `to` ceiled - inside [0, limit]: false when either end is
    // a NaN or nothing is left of it, `*first` and `*end` then left as they were. Through `float_to_integer`.
    inline bool _pixel_span(float32_t from, float32_t to, int32_t limit, int32_t *first, int32_t *end)
    {
        int64_t begin_pixel = 0;
        int64_t end_pixel = 0;
        if (!float_to_integer(floor((float64_t)from), 0, limit, &begin_pixel) || !float_to_integer(ceil((float64_t)to), 0, limit, &end_pixel) || end_pixel <= begin_pixel)
        {
            return false;
        }
        *first = (int32_t)begin_pixel;
        *end = (int32_t)end_pixel;
        return true;
    }

    // A count made from a float - an arc's quarters, a curve's segments, a grid's cells: a NaN is `low`, anything else
    // clamped into [low, high] before it is converted (truncated: a caller that means a ceiling takes `ceil` first).
    // Each caller's `high` is a ceiling with its reason, named in pyco_base_config.h or beside the call. Through
    // `float_to_integer`.
    inline uint32_t _bounded_count(float64_t value, uint32_t low, uint32_t high)
    {
        int64_t count = low;
        float_to_integer(value, low, high, &count);
        return (uint32_t)count;
    }

    namespace application
    {
        SDL_Window *_sdl_window(window_t window); // null for an invalid handle

        // **The system's opener, taken by a case**: set, the hook takes the call `open_url` would make of SDL -
        // handed the zero-ended text SDL would be, after every refusal of `open_url`'s own - so a case sees what would be
        // opened and nothing is. Null gives SDL back. A case's, and nothing else's.
        typedef bool (*_open_url_hook_t)(const char *url, void *user_data);
        void _open_url_hook_set(_open_url_hook_t hook, void *user_data);

        // **Edit's roles answered by the ui**: whether the ui would take `role` in `window` now -
        // the focused item of a context of that window declared the role's chord in its last frame. The ui sets it at
        // every context's making; the menu bar asks it of a role item as AppKit validates it, and an app with no ui is
        // answered as it describes its items. Kept past init and shutdown: a context outlives neither, but a hook set
        // once is the ui's for the process. Main thread.
        using menu_role_hook_t = bool (*)(menu_role_t role, window_t window);
        void _menu_role_hook_set(menu_role_hook_t hook);
        bool _menu_role_enabled(menu_role_t role, window_t window); // true where no hook is set, or the role is no Edit role

        // Systems that want a call every iteration of the loop - the ui, which takes that
        // iteration's events() there, the mixer, a jobs context, a watcher, the dialogs -
        // register a hook; application owns none of them. A live tick's iteration (application.cpp)
        // runs them as any other does.
        using update_hook_t = void (*)(void *user_data);
        bool _add_hook(update_hook_t update_hook, void *user_data);
        void _remove_hook(void *user_data);

        // What a system says to a loop that may be asleep (`pacing_t::on_demand`). **A turn
        // is not a frame there**: each of the first two asks for a turn - an iteration, its
        // hooks run - and the third is how a hook says that the turn it is running in has
        // something for the app.
        // `_wake`: from any thread, a turn of the loop now - what hands the main thread
        // something calls it once that thing is where the turn will find it (a job in the main
        // queue, a dialog's answer staged). It takes no lock and waits on nothing. Nothing in
        // a process that never called application::init. Whether a frame follows the turn is
        // then the hook's to say, which knows whether it handed anything over; the public
        // `wake()` asks for the frame outright.
        // `_iteration_by`: main thread, from an update - a turn no later than this many seconds
        // from now. It stands until the next turn and is not a timer: whoever still wants one
        // asks again from the update that turn runs. The nearest asked wins.
        // `_frame_wanted`: main thread, from an update - **this iteration is followed by a
        // frame**: it handed the app something a frame has to see - a job run on the main
        // thread, a dialog's answer delivered, a watched file found changed. The word is this
        // iteration's alone, put down as every iteration begins, so said from anywhere but an
        // update it is nothing. A hook that found nothing says nothing, and its turn is then
        // no frame: the app is not called for a look that saw no change.
        void _wake();
        void _iteration_by(float64_t seconds);
        void _frame_wanted();
        // Seconds since this iteration read the clock - `time()` and this are the clock now.
        // What a system that keeps its deadlines on the frame's time takes off one before it
        // hands it to `request_frame`, which counts from the clock as it is at the call: a ui
        // context's answer after its frame, less what the frame has taken so far.
        // Nothing before `init`.
        float64_t _time_since();

        // **A window nobody can see**: on show - not one the app hid - and minimized or occluded.
        // What graphics asks before it acquires a window's swapchain and a software ui before it
        // rasterises a frame for one: neither draws for nobody.
        bool _window_unseen(window_t window);

        // Runs the hit test set_hit_test installed on that window, at a point in top-left
        // window points; false when none is installed. The macOS custom-titlebar content view
        // answers AppKit's mouseDownCanMoveWindow from this (see application_apple.mm) - the
        // one drag decision AppKit makes on its own, for the part of a view that overlaps the
        // titlebar band, independent of the SDL hit-test machinery.
        bool _hit_test_draggable(SDL_Window *window, float32_t x, float32_t y);

        // ---- the drag in flight (drag.cpp) -------------------------------------
        // **One per process, because there is one pointer**: the payload's flavours, copied, and
        // the operations its source allows. The ui begins it for an item's payload and ends it at
        // the drop, and nothing here assumes so - the OS's own drags begin it too.
        // Main thread only. It needs no SDL and no init: a headless ui drags as a windowed one
        // does, on the application's allocator, which is the default one until init says otherwise.
        //
        // **A session has an identity**, its serial, and every call about one takes it: a session
        // can end without the one who began it ending it (shutdown, init, and the ui's own
        // enders), and "is a drag in flight" cannot tell *mine* from *a later one*. A stale serial
        // is refused rather than naming whatever came next - the handle rule - so a caller cannot
        // forget to check.
        //
        // Begins it with these flavours, copied into one block of the application's allocator -
        // each one's bytes aligned as an allocation is, so a target may read them as a struct -
        // and the operations its source allows (0 reads as DROP_COPY). A flavour with no mime
        // type or no bytes is left out, as the clipboard refuses one. The new session's serial,
        // counted up by every begin in the process and never reused; 0 - and nothing begun -
        // while one is already in flight, or when no flavour is left.
        //
        // **The session says whether it is held**: `carried` is a drag nothing
        // holds - picked up, and put down - where a held one ends with the button that began it.
        // Said here and not in whoever began it, because it is the drag's and every window the
        // drag is over has to be given the same answer; fixed for the session's length.
        //
        // **And one hand**: while a drag from another application is over a window of
        // the process (`_drop_over`) this refuses - whether or not anything is known of what that
        // drag carries - and so every pick-up and every threshold crossed under it begins
        // nothing. The one begin that is not refused is that drag's own (`_drop_session`).
        uint64_t _drag_begin(const clipboard_flavor_t *flavors, uint32_t count, uint32_t operations, bool carried = false);
        // What a session leaves behind when its end is handed over rather than freed: the block -
        // every flavour's bytes and name, exactly where they were while it was in flight - and what
        // became of it. The receiver's to give back (`_drag_remains_free`).
        struct _drag_remains_t
        {
            uint64_t session; // whose they were; 0 = none
            void *block;      // one free gives all of it back; null = none
            size_t block_size;
            allocator_t *allocator;            // the one the block came from
            const clipboard_flavor_t *flavors; // into the block, in the source's order
            uint32_t count;
            uint32_t operations; // what its source allowed
            uint32_t operation;  // what became of it: the one DROP_* it was taken with, or 0
        };
        // Ends that session with what became of it - the one DROP_* the drop was taken with, or 0 -
        // **if it is still the one in flight**; a stale serial is a no-op, and leaves `remains`
        // empty. The session is over at once either way, so another can begin in the same events.
        // Its bytes are freed at once too - unless the caller takes them: with `remains` (which
        // must be empty) the block is **handed over** instead, nothing copied and no pointer into
        // it moved. That is for whoever reports the end to something that reads the bytes
        // afterwards: application has no frames, so it cannot know when the frame that reads a
        // drop is over, and the ui, which does, keeps them for that frame and no longer.
        void _drag_end(uint64_t session, uint32_t operation, _drag_remains_t *remains = nullptr);
        void _drag_remains_free(_drag_remains_t *remains); // gives the block back and empties the struct; nothing to do for an empty one
        uint64_t _drag_session();                          // the serial in flight; 0 = none
        uint32_t _drag_operations(uint64_t session);       // what its source allows; 0 for a stale serial
        bool _drag_carried(uint64_t session);              // nothing holds it; false for a held one, and for a stale serial
        // The session's own copy, in the source's order: valid while it is in flight. Read-only,
        // never allocated per call; 0 and null for a stale serial.
        uint32_t _drag_flavors(uint64_t session, const clipboard_flavor_t **out);
        bool _drag_external(uint64_t session); // it was begun from a drag out of another application (`_drop_session`); false for one of the process's own, and for a stale serial
        // Ends that session as **cancelled**: what became of it is nothing,
        // asked for - Escape, `drag_cancel` - from whichever window of the drag's group the
        // keyboard or the call is in. `_drag_end` with no operation, said by its own name.
        void _drag_cancel(uint64_t session, _drag_remains_t *remains = nullptr);

        // ---- a drag that crosses windows (drag.cpp) ---------------------------
        // **The windows a drag may cross**, handed by the ui as it begins one: the windows of the
        // beginning context's share group, the holding window among them - and, for a **held**
        // one, the window that holds it and the button that does. With them, as the holding
        // window's motions are translated, `application` writes **where the drag is**: the window
        // of the set its desktop point is over, by the platform's answer (`_window_at`), and the
        // point in that window's points - the holding window's origin taken in the order its moves
        // are queued, which a probe found equal to the global pointer to the point. What it writes
        // is records, beside the OS drag's, which each context queues in the iteration they are
        // made, whatever order the app then begins its windows in. A session never handed windows
        // - every drag of a context in no group - crosses nothing, and nothing here moves for it.
        // A **carried** drag holds no button: the pointer's events go to the window it is over,
        // which follows it by its own, and nothing is written for it.
        //
        // **Every drag the ui begins with a window is handed its windows**, a
        // group of one its own window alone and a carried drag too, `holder` being the window it
        // began in and `x`, `y` where, in its points: so that where it is - the window of the set and
        // the desktop point (`_drag_where`) - is known of every drag, a one-window app's first
        // tear-out among them. Only a held drag of a group of two or more **crosses**: records are
        // written for it alone, and nothing of any other drag's handling moves.
        void _drag_cross(uint64_t session, window_t holder, mouse_button_t button, const window_t *windows, uint32_t count, float32_t x, float32_t y);
        // **Where the drag in flight is**: the window of its set its desktop
        // point is over - invalid over the desktop, another application's window or a window out of
        // the set - and that point, in desktop points as the holding window's events make it (its
        // origin in the order its moves are queued plus the event; a carried drag's, the event's own
        // window's), a probe having shown it equal to the global pointer. A drag from another
        // application is where the OS last said. False for a stale serial and a drag that has said
        // nowhere yet.
        bool _drag_where(uint64_t session, window_t *window, float32_t *x, float32_t *y);
        // **The window the drag moves**: a torn-out panel's window, or a floating
        // window's own under its last tab - the window under a point is asked below it from the next
        // event on, since it stands under the pointer by construction; and where `picture` is said
        // the window is the drag's picture, and the core draws no image of its own. Said for the drag
        // in flight and forgotten at its end; invalid = none.
        void _drag_set_window(uint64_t session, window_t window, bool picture);
        window_t _drag_window(uint64_t session, bool *picture);
        // **A window out of the set a drag may cross**: destroyed (window.cpp), or the ui context on
        // it gone (ui's `_input_free`) - the set being the windows of the group's members as the
        // drag began, so a window whose member left is no window of the drag's, open or not, and
        // nor is one a member made mid-drag is on. The place is over nothing there from the holding
        // window's next event, which tells the holder so; and no record is written to it again.
        void _drag_window_gone(window_t window);
        enum class _drag_place_kind_t : uint32_t
        {
            place = 0, // where the drag is, said to a window: in it at x, y, or no longer in it
            release,   // the holding button came up with the drag in this window, which is not the holding one: its drop is this window's to decide
        };
        struct _drag_place_record_t
        {
            _drag_place_kind_t kind;
            uint64_t session;     // which drag
            window_t window;      // the window it is said to
            uint32_t event_index; // where it stands among this iteration's events(): before the event of that index, as a drop record does
            float32_t x, y;       // window points of `window`: where the drag is in it
            bool inside;          // place: it is in this window; false - it has left it
            bool other;           // place, not inside: it is in another window of the set, and not over nothing
        };
        const _drag_place_record_t *_drag_place_records(uint32_t *count); // this iteration's, in the order they were made; cleared with the events
        // **The window under a desktop point** (points, the desktop's own coordinates): the
        // platform's answer where it has one - on macOS the window server's, of the windows it
        // shows, so a point over another application's window or the desktop is over none of ours
        // and a hidden window is under no point - **every window but `below`** (the
        // window a drag moves, which stands under the pointer by construction; invalid: every window).
        // Elsewhere, and under a case's stand-in (`_set_window_stand_in`), the application's own
        // windows' rectangles, front to back, **newest first**: a newer window opens in front.
        // The stand-in takes every window, a hidden one too - it stands for the platform in a
        // headless run, where every window is hidden - and the platform with no such question
        // takes the windows on show.
        window_t _window_at(float32_t x, float32_t y, window_t below = {});
        // **For a case, and for nothing else** (`_set_activity_inputs`'s kind): the window under a
        // point answered by the windows' rectangles, newest first, every window counted - what two
        // hidden windows side by side need to be told apart, the window server naming neither. And
        // **nothing is put on the screen while it is on**: a window is made
        // hidden whatever its description says, and `show`, `hide` and `raise` are recorded on the
        // slot (`stood_shown`, `stood_raised`) and not carried out - the dock shows and raises the
        // windows it moves, and a case tears tabs out on hidden windows. `set_focusable`,
        // `set_position` and `set_opacity` are carried out, none of them showing a window - and a
        // move is told as SDL tells it, a WINDOW_MOVED queued from inside its own call, which no case
        // pumps: posted among this iteration's events at the position SDL took (`_post_event`), so a
        // window the dock moves has its origin follow as it would.
        void _set_window_stand_in(bool stand_in);
        bool _window_stand_in();
        // **The displays a case says** (for a case, and for nothing else, as
        // `_set_window_stand_in`): `display_count` and `display` answer from this list in place of
        // SDL's - two identical monitors, a display unplugged, one moved - which no machine can be
        // made to have. Each `display_t::name` is the case's and outlives the list. A null list or
        // a count of 0 puts SDL's answer back; init clears it, and a case clears it itself.
        constexpr uint32_t MAXIMUM_STOOD_DISPLAYS = 8;
        void _set_display_stand_in(const display_t *displays, uint32_t count);
        // ... and an event handed to application as SDL's would be translated - pushed among this
        // iteration's events, a crossing drag's records written for it - with `_events_reset` the
        // iteration's end: what a case drives several windows through with no SDL event pumped.
        void _post_event(const event_t &event);
        void _events_reset();
        uint64_t _iteration(); // iterations reset so far: with an event's index, the one order every window's events are taken from

        // ---- a drag from another application (drag.cpp) -------------------
        // The OS's drag over a window of the process: SDL's drop events, which events.cpp
        // translates into the calls below - and which a case makes itself, none of it needing
        // SDL or `init`. **Application holds what such a drag is and never a session of it**:
        // which window it is over, where it last was, what was read of it ahead of its drop
        // (macOS reads the drag pasteboard at the begin) and what SDL sent when it was dropped.
        // The session is begun from that content by whoever resolves the drag - the ui context
        // whose window it is over, in its own resolve (`_drop_session`) - and ended by it, as
        // every session is ended by the one who began it. Nothing here ends a session, so
        // nothing ends under a context: a frame that showed a drag in flight is followed by one
        // that shows it ended, whatever the OS did.
        //
        // **An OS drag has an identity** as a session has, out of the same counter and so never
        // a session's: `_drop_begin`'s answer, in every record about it. What asks about one
        // application no longer knows - it ended and another began before the asker's turn came -
        // is answered 0 and false, never about whatever came next: its records are then a pointer
        // that moved and nothing more.
        //
        // **One hand**: while an OS drag is over a window of the process `_drag_begin` refuses
        // every begin but `_drop_session`'s own for that drag; and `_drop_session` is refused, as
        // any begin is, while a session is in flight - a thing carried when a file is dragged in
        // stays carried, and the file is `application`'s events and nothing more.
        //
        // **The drop is SDL's, always.** What was read ahead only says early what is coming. At
        // the drop the two are compared (`_drop_agrees`): the same - the files as one list in
        // order; for text, the string's non-empty lines being SDL's lines - and a session begun
        // from the read stands; different, or nothing read, and the drop's own content is what a
        // session is begun from (`_drop_session(drop, true)`). A wrong read costs a highlight and
        // never a drop of the wrong bytes.
        //
        // **What is kept**: one drag's content - what was read ahead of it and what was dropped -
        // from its begin until the next OS drag begins, so that the context has it at its own
        // resolve, a poll or several after the drop. Given back at shutdown and at `init`, when
        // the window it was over is destroyed, and when that window's last taker goes.
        struct _drop_content_t // what a drag from outside carries, as one of the two things SDL takes: files, else text
        {
            const char *const *paths; // absolute paths; null with `text`
            uint32_t path_count;
            const char *text; // UTF-8, `text_size` bytes
            size_t text_size;
        };
        enum class _drop_kind_t : uint32_t
        {
            begin = 0, // an OS drag is over `window`
            position,  // ... and is now at x, y
            complete,  // ... and is over: dropped, or gone
        };
        struct _drop_record_t
        {
            _drop_kind_t kind;
            uint64_t drop;        // which OS drag
            window_t window;      // the window it is over; invalid where the OS named none
            uint32_t event_index; // where it stands among this poll's events(): before the event of that index
            uint64_t told;        // (how many events the poll had been told when it was made: what folds two positions with nothing between them)
            float32_t x, y;       // window points: a position's own, and on a complete where the drag last was
            bool placed;          // ... if it ever was anywhere: a begin has no position, and neither has a complete no position came before
            bool dropped;         // a complete: something was dropped. False: it left the window, or the OS cancelled it
        };
        // An OS drag is over `window` - one already in flight is ended first, as gone. `ahead` is
        // what was read of it before its drop, null or empty where nothing was; `gathers` is
        // whether what it drops is kept for a session to be begun from (events.cpp says it of a
        // window some context takes drops on, a case of its own). Its identity.
        uint64_t _drop_begin(window_t window, const _drop_content_t *ahead, bool gathers);
        void _drop_move(float32_t x, float32_t y); // ... it is now there. The four below are nothing with no OS drag in flight
        void _drop_file(const char *path);         // ... a file was dropped: one of the drop's own content
        void _drop_text(const char *line);         // ... a line of text was: joined with LF, in the order they came
        void _drop_end();                          // ... and it is over: dropped where a file or a line came since its begin, gone where none did
        // This poll's records, in the order they were made; consecutive positions with nothing
        // told between them are one. Cleared by `poll` - and by a case, which has no poll.
        const _drop_record_t *_drop_records(uint32_t *count);
        void _drop_records_clear();
        uint64_t _drop_over(); // the OS drag over a window of the process now; 0 = none
        // Begins the process's session from what is known of that OS drag - `dropped` false: what
        // was read ahead of its drop; true: what SDL sent at it - as one flavour, FORMAT_FILES or
        // FORMAT_TEXT, allowing a copy and a link (SDL answers the OS with a copy, so a move is
        // not on offer). The session's serial; 0, and nothing begun, for an OS drag application
        // no longer knows, for content it does not have, and while any session is in flight.
        uint64_t _drop_session(uint64_t drop, bool dropped);
        // The one begin an OS drag over a window does not refuse - its own - and the door every
        // session from outside comes through: these flavours, **less any whose name is under
        // OWN_FORMAT_PREFIX** (the process's own namespace: the lists' names an id of this
        // process and the game family's holds a pointer, so none comes in from outside, whatever
        // offers it), allowing a copy and a link, and `external`. 0 for an OS drag application no
        // longer knows, while a session is in flight, and where no flavour is left.
        uint64_t _drag_begin_external(const clipboard_flavor_t *flavors, uint32_t count, uint64_t drop);
        // That name is under OWN_FORMAT_PREFIX: the one answer to "is this the process's
        // own" - the door above leaves such a flavour out, and the ui's format rule
        // (`ui::format_matches`) takes one by a pattern of its own name alone, never `*/*` or
        // `application/*`. Case-insensitive, blanks at the start and round the '/' read as the
        // ui's parser reads them; false for null.
        bool _own_namespace(const char *mime_type);
        bool _drop_agrees(uint64_t drop);                  // that drag was dropped, and what was read ahead of it is what was dropped
        uint32_t _drop_count(uint64_t drop, bool dropped); // how many things that content is: its files, 1 for text, 0 for none
        // A context takes drops on that window, or stops: counted, and what events.cpp asks to
        // decide whether a drag over the window is read ahead and gathered. The last taker going
        // gives back what is kept of a drag over that window.
        void _drop_taker(window_t window, bool takes);

        // Presenting a CPU image on a window - the ui core's software backend, which has no
        // graphics device to hand the frame to. Windows (GDI) and X11 / Wayland have a window
        // framebuffer of their own and SDL hands it straight over; Cocoa has none, so on Apple
        // the image is blitted onto a Metal layer of the window's own (application_apple.mm).
        // Never SDL_Renderer: SDL's software driver would blit into that same missing
        // framebuffer and fall back to standing a second, hardware renderer up behind it.
        struct _window_surface_t
        {
            SDL_Window *window;
            void *platform; // the Apple presenter (the layer, its queue and its staging buffers); null elsewhere
        };
        bool _window_surface_init(_window_surface_t *surface, SDL_Window *window);
        void _window_surface_free(_window_surface_t *surface);
        // `pixels` is RGBA8 with straight alpha, tightly packed, as shapes::surface_t is. An
        // image whose size no longer matches the window is presented scaled rather than torn:
        // a resize is one frame ahead of what has been rasterised.
        bool _window_surface_present(_window_surface_t *surface, const uint8_t *pixels, uint32_t width, uint32_t height);

#if defined(__APPLE__)
        // application_apple.mm: the custom titlebar parts SDL has no API for (Objective-C++).
        void _apple_set_custom_titlebar(SDL_Window *window, bool enabled);
        void _apple_titlebar_metrics(SDL_Window *window, float32_t *height, float32_t *left_inset);
        void _apple_set_titlebar_height(SDL_Window *window, float32_t height); // 0 -> the system height

        // ... and the window surface, for the same reason: there is no Cocoa window framebuffer.
        bool _apple_surface_init(SDL_Window *window, void **platform);
        void _apple_surface_free(void *platform);
        bool _apple_surface_present(void *platform, const uint8_t *pixels, uint32_t width, uint32_t height);

        // ... and the file manager's reveal (reveal_in_file_manager, system.cpp): `path` already checked.
        bool _apple_reveal_in_file_manager(const char *path);
#endif
    } // namespace application

    namespace document
    {
        // document/lexer.cpp's identifier rule, asked by ui/theme.cpp: a theme file's field keys and
        // group names are document identifiers, and the check has to be the format's own.
        bool _is_identifier(string_t text); // [A-Za-z_][A-Za-z0-9_]*

        // document/schema.cpp's "did you mean" distance, asked by ui/theme.cpp: a theme file's
        // groups are validated by hand (every group record has the type `theme`, so the schema
        // cannot tell one from another) and its message has to read like the schema's own.
        uint32_t _edit_distance(string_t first, string_t second);
    } // namespace document

    namespace filesystem
    {
        void _shutdown();          // drops pending dialogs and watcher hooks (called by application::shutdown)
        void _watchers_shutdown(); // the watchers' hooks (watcher/watcher.cpp), from _shutdown

        // **The allocator of the filesystem's own lasting state**: a save's replacement and its names, an open
        // file's path, a dialog's request and its answer. The default allocator, unless a case set another so that a
        // refusal there can be asked - **a case's, and nothing else's**; null gives the default back. Each object keeps
        // the allocator it was made from, so a seam set or unset while it lives frees it where it came from.
        allocator_t *_filesystem_allocator();
        void _filesystem_allocator_set(allocator_t *allocator);
        // **The kernel's answers a case cannot make on one volume**, stood in for - **a case's, and nothing
        // else's**: set before a transfer opens, copied into it at `open`, and read only by it after, so no worker races
        // the setting. Only the answer is stood in for: the copy that follows one is real. `= {}` is none.
        struct _transfer_faults_t
        {
            bool cross_volume;      // the one-volume rename of a move answers EXDEV: the move goes by a copy
            bool no_clone;          // the clone answers ENOTSUP: a file is copied by the platform's copy, write by write
            bool destination_taken; // the last rename answers EEXIST
            bool removal;           // removing the staging, or a moved original set aside, fails
            uint32_t full_at;       // the Nth write of a file's copy (1-based) answers ENOSPC; 0 none (with no_clone)
            uint32_t cancel_at;     // a cancel asked at the Nth write of a file's copy; 0 none (with no_clone)
        };
        void _transfer_faults_set(const _transfer_faults_t &faults);
        // What the OS reads as a separator: '/' everywhere, and '\\' on Windows alone - elsewhere a byte of a name like any
        // other, which a name a disk holds may end in (filesystem.cpp). The one rule for every door that takes a path's
        // trailing separators off or finds its last name.
        bool _is_os_separator(char character);
        // **A path a person named, checked before it is handed to the system** (move_to_trash,
        // application::reveal_in_file_manager): set, below MAXIMUM_PATH, absolute (on Windows a drive with its separator, or
        // `\\`), something there - asked of the name itself, so a link is there as itself - and, where `root_refused`,
        // not the root. Its trailing separators are taken off, as `remove` takes them. Null + error() under `who`'s name
        // and `cause` where it is refused; error() never repeats the path (filesystem.cpp).
        const char *_system_path_checked(const char *who, const char *path, bool root_refused, trash_cause_t *cause);
#if defined(__APPLE__)
        bool _apple_move_to_trash(const char *path, trash_cause_t *cause); // apple.mm: `path` already checked
#endif
#if !defined(_WIN32)
        // **`path` under `directory`, opened through no link at all** - not its last name, and none on the way (macOS
        // O_NOFOLLOW_ANY, Linux openat2's RESOLVE_NO_SYMLINKS): -1 with errno ELOOP where a link stands, and ENOSYS where
        // the system has no such open (Linux before 5.6) - a refusal, never an open that follows (filesystem.cpp). The one
        // rule for a transfer's entries and `read_beneath`'s file.
        int _open_no_links(int directory, const char *path, int flags);
#endif
        // **The open-file table let go**, to be made again by the next open - for a case, and for nothing else: the
        // table is made once a process, at its first open, which a case cannot otherwise reach in a suite that opened
        // files long before. Only with no file open; with one open nothing is freed, and false is answered and said.
        bool _files_table_reset();
        // `canonical_path`, telling a refused allocation (`refused`, error() said) from a path that is not there (null
        // and nothing said): what a caller that must not take the one for the other asks.
        char *_canonical_path(allocator_t *allocator, const char *path, bool *refused);

        // Where `path` leads with every link on the way followed by hand, as open(2) follows them (filesystem.cpp) - so a
        // link to nothing still answers where the thing it names would be, which realpath cannot: what exists, canonical
        // (`canonical_path`), then the names past it as they are written, each with its separator, a '..' among them
        // too - resolved by a later asking, once the directory before it exists. `existing_length` is the bytes of the
        // answer that exist. LINK_HOPS links at most; false for a loop of links, a path too long, one the system will not
        // answer for, or a refused allocation (never true with no destination) - with error() under `who`'s name, or nothing said for a null `who` (a question: a native watch's
        // dormant links, where a loop in a person's tree must not fill the log). A save's target asks it too. `refused`,
        // where given, is set for a refused room alone: a caller that only asks tells it from a loop.
        bool _link_destination(allocator_t *allocator, const char *path, const char *who, char **destination, size_t *existing_length, bool *refused = nullptr);

        // The most directories an open walk has had in flight at once. **For a case, and for nothing else**: that the
        // cap (WALK_DIRECTORIES_IN_FLIGHT) is reached and never passed shows in no entry.
        uint32_t _walk_most_in_flight(const walk_t *walk);
        // The directories an open walk is reading now, on its pool (0 on the calling thread's). **For a case, and for nothing
        // else**: with none, the walk does nothing more until it is pulled.
        uint32_t _walk_reading(const walk_t *walk);
        // One entry of `directory` as the walk's own listing gives its status, details asked - false where the listing
        // gives none for it (a directory, or a system with no such listing). **For a case, and for nothing else**: a
        // device, which no case may make, is asked in /dev, held to lstat's answer as every other kind is.
        bool _walk_status_of(const char *directory, string_t name, path_kind_t *kind, bool *is_link, file_identity_t *identity, uint64_t *size, int64_t *modified_time);

        // Which paths the walk hands back by their names and depth alone - `skip_names`, `skip_hidden`,
        // `maximum_depth` - asked of each name the walk reads and of each path a native watch's event names
        // (watcher/watcher.cpp), so the two never answer differently (walk.cpp). Depths and paths are from the walk's start:
        // its own entries are at depth 1.
        struct _walk_names_t
        {
            list_t<string_t> skip; // skip_names, split; owned
            bool skip_hidden;
            uint32_t maximum_depth;
        };
        bool _walk_names_open(allocator_t *allocator, const walk_description_t &description, _walk_names_t *names); // false where a name's room was refused; close frees what was made
        void _walk_names_close(allocator_t *allocator, _walk_names_t *names);
        bool _walk_skips_name(const _walk_names_t *names, string_t name); // never handed back nor entered
        bool _walk_enters(const _walk_names_t *names, uint32_t depth);    // a directory at `depth` is entered
        bool _walk_reads(const _walk_names_t *names, string_t directory); // its entries are read; "" is the start
        bool _walk_hands_back(const _walk_names_t *names, string_t path); // its directory read, its name not skipped
        // An open walk whose start leads, through a link, to a directory above it: a loop, refused and never read - as
        // the walk refuses one it meets, which it hands back with `entered` false.
        bool _walk_start_refused(const walk_t *walk);
        // Whether a directory can be opened for listing as the walk lists one (a recursive watch's root,
        // whose own event changes what the watch holds only where it changes this, or the directory itself).
        bool _walk_directory_readable(const char *path);
        // Called for each directory the walk reads - its start among them - **before it is listed**, on the thread that
        // reads it: a worker of the walk's pool, or the caller's own. `relative` is the directory's
        // path from the root ("" the root); both are the walk's own, valid for the call alone. A native watch whose
        // source hears a directory at a time (Linux's) hears it here, so nothing made in it between the hearing and the
        // listing is missed - which handing the directory back cannot promise, a directory's own entry coming with its
        // listing. `listed`, with a pool, is called by the worker once a directory's entries are queued for `next`: a
        // caller that asks without waiting and is told `pending` hears there is more (a rescan wakes the loop by it). A
        // hook must be safe on any thread, and must neither block on the walk nor call into it; either may be null.
        struct _walk_hook_t
        {
            void (*before_listing)(void *user_data, string_t relative, const char *full_path);
            void (*listed)(void *user_data);
            void *user_data;
            // The most bytes of a rule file the walk reads, 0 for all. **For a case, and for nothing else**:
            // a read short of the file's status, which a file shrinking while it is read makes, had on purpose.
            uint64_t rule_read_limit;
        };
        // `open` with a hook (a zero hook is `open` itself). `room_refused`, where given, is set for a refused room alone:
        // a caller that must not take it for a root that cannot be walked - the watcher's run - tells the two
        // apart.
        bool _walk_open_hooked(allocator_t *allocator, const walk_description_t &description, _walk_hook_t hook, walk_t *walk, bool *room_refused = nullptr);
        // `search_open` with its walk hooked and its own hook (search.cpp). **For a case, and for nothing else**: what no batch
        // names - the directories the walk reads after a search stopped, a pattern's steps around a close, the bytes in
        // flight under a budget a case can reach without hundreds of megabytes of files.
        struct _search_hook_t
        {
            uint64_t in_flight_bytes; // the budget in place of SEARCH_IN_FLIGHT_BYTES; 0 for it
            // After each step of a pattern's or words' search, on the worker: its steps, and whether the cancel was set
            // when it began and when it ended.
            void (*step)(void *user_data, uint64_t steps, bool cancelled_before, bool cancelled_after);
            void *user_data;
        };
        bool _search_open_hooked(allocator_t *allocator, const search_description_t &description, _walk_hook_t walk_hook, search_t *search, const _search_hook_t *hook = nullptr);
        uint64_t _search_most_in_flight_bytes(const search_t *search); // the most bytes the files in flight have reserved at once
        // **For a case, and for nothing else**: the search does nothing more until it is polled - its walk reads no directory
        // and no file is being searched. A case waits on it between polls, so the polls it counts are the engine's own need
        // of them, never how fast a loop spins.
        bool _search_waiting(const search_t *search);
        // The ignore tree's `rule_read_limit` (the walk's is its hook's), 0 for all. **For a case, and for nothing
        // else**: a rule file's read short of its status, had on purpose.
        void _ignore_tree_limit_rule_reads(ignore_tree_t *tree, uint64_t bytes);
        // A rule file's answer with every rule the hashes cannot answer asked, as without the prefilter.
        // **For a case, and for nothing else** - that the prefilter never moves an answer is the deciding rule of the
        // two being the same, which no verdict alone shows.
        ignore_match_t _match_unfiltered(const ignore_rules_t *rules, string_t path, bool is_directory);
        // What the prefilter holds in the rule file's arena. **For a case, and for nothing else**: its bound - by the
        // literals' bytes - is a number no answer shows.
        size_t _ignore_prefilter_bytes(const ignore_rules_t *rules);
        // How many of the rules the hashes cannot answer `match` ran for `path` - prefiltered, or every one asked as
        // before. **For a case, and for nothing else**: "no answer moved" is only worth saying where it filtered, and
        // the count comes from the one path every answer takes.
        uint32_t _ignore_rules_asked(const ignore_rules_t *rules, string_t path, bool is_directory, bool prefiltered);
        // The streams a watcher's native watches hold: each root's, and each one a followed link's target outside it
        // needs. **For a case, and for nothing else** - that two links into one directory share a stream, and that a
        // directory no link leads to any more has none, shows in no event.
        uint32_t _watcher_streams(watcher_t watcher);
        // Whether every watch's index of the directories holding entries is what its entries make:
        // each entry in its directory's node where its index says, each node holding something and linked into its
        // parent's where its index says, and every node but the root's a directory entry at its own path. **For
        // a case, and for nothing else**: a node left behind or a stale index only
        // costs a walk, or takes the wrong entry later, which no event shows at once.
        bool _watcher_index_agrees(watcher_t watcher);
        // How many entries the watcher's removals have looked at. **For a case, and for nothing else**: a file removed
        // looks at one, a directory removed at what it holds, and a walk of the whole snapshot instead says the same
        // and costs only time.
        uint64_t _watcher_entries_visited(watcher_t watcher);
        // A rescan's time in one update, made what a case needs (`WATCH_RESCAN_BUDGET` otherwise). **For a case, and for
        // nothing else**: a budget small enough that a rescan of a case's tree stays open over many updates, so the
        // events named meanwhile meet it.
        void _watcher_rescan_budget(watcher_t watcher, float64_t seconds);
        // Whether any watch of the watcher has a rescan in progress. **For a case, and for nothing else**: that the
        // case's changes come while one is open shows in no event.
        bool _watcher_rescanning(watcher_t watcher);
        // How many rescans the watcher's watches have begun. **For a case, and for nothing else**: a rescan begun again
        // by an overflow while it is open says nothing an event shows - the walk begun again finds what the first would.
        uint64_t _watcher_rescans_begun(watcher_t watcher);
        // Whether a native watch's pending set holds `relative` - the system has told of it and no update has taken it
        // yet. **For a case, and for nothing else**: a case that must have an event arrive while a rescan is open waits
        // on this, never on a guess of the system's latency.
        bool _watcher_pending_has(watcher_t watcher, const char *relative);
        // A case's: the walk an event makes, from `relative` under each watch that is no single path, now - its
        // events in `events` as after a look. What a path changed between an event and its walk is answered by: a file
        // where a directory was is walked as the file it is.
        void _watcher_walk_from(watcher_t watcher, const char *relative);
        // How many times a pool's worker has woken the loop for a rescan (the walk's `listed`). **For a case, and for
        // nothing else**: that a loop asleep was woken by the pool, and by nothing else that comes by, shows in no event.
        uint32_t _watcher_listed_wakes(watcher_t watcher);
        // How many times a dormant link - one the snapshot holds nothing through (watcher/internal.h, `_followed_t`) - has
        // been asked again. **For a case, and for nothing else**: that a busy directory beside its target asks nothing,
        // and the target made asks it, shows in no event.
        uint64_t _watcher_dormant_asks(watcher_t watcher);
        // How many times the watcher has asked the loop for a turn by a time - the poll's next look, a change's settle;
        // a rescan's turn asked at once is not one. **For a case, and for nothing else**: a turn a native watch asked for
        // looks, from the loop, like the wake its system gives - a stream just started wakes it for its own history.
        uint64_t _watcher_clock_asks(watcher_t watcher);
        // How many paths the watcher's native watches were handed that only a dormant link's hearing delivers: outside
        // the root and every followed target. **For a case, and for nothing else**: a hearing of a directory's entries
        // hands over a handful where a recursive one would hand over everything beneath, and no event tells them apart.
        uint64_t _watcher_dormant_heard(watcher_t watcher);
        // How many times the watcher asked what a link leads to on the main thread: a path an event named, one at a time.
        // **For a case, and for nothing else**: a walk's links are answered on the walk's thread, and no event
        // tells where a stat was made.
        uint64_t _watcher_link_target_asks(watcher_t watcher);
        // What the watcher's native watches were handed by their sources (`handed`: a path each, or one of Linux's events),
        // the paths of it that went into a pending set new to it (`pending`), and the times the loop was woken for news
        // (`wakes`), every watch's summed. **For a case, and for nothing else**: a watch that is not
        // recursive is heard by its directory's entries and its files, never a stream over what lies beneath (`handed`),
        // keeps only what is its own (`pending`), and wakes the loop only for that (`wakes`) - and no event tells any of
        // the three from its absence.
        struct _watcher_heard_t
        {
            uint64_t handed;
            uint64_t pending;
            uint64_t wakes;
        };
        _watcher_heard_t _watcher_heard(watcher_t watcher);
        // Every native watch's events lost, as the system's overflow loses them (`_native_lost`): each walked whole at its
        // next update - a rescan. **For a case, and for nothing else**: no case can make the system overflow at the
        // moment it chooses, and the pending bound passed depends on how the system batches its events.
        void _watcher_events_lost(watcher_t watcher);
        // **The watchers' registry let go**, to be made again by the next `create_watcher` on the filesystem's
        // allocator as it is then (`_filesystem_allocator`) - for a case, and for nothing else, as `_files_table_reset` is:
        // the registry is made once a process. Only with no watcher alive; with one nothing is freed, and false is answered
        // and said.
        bool _watchers_table_reset();

        // What the watcher's Linux and Windows sources read that needs no kernel (watcher/buffers.cpp):
        // compiled everywhere and cased where the suite runs. A buffer is untrusted - a record past its end, a length
        // that cannot be, a step that does not move on or a name that does not decode is `malformed`, and nothing past
        // the buffer is read.
        enum class _buffer_read_t : uint32_t
        {
            end, // the buffer read to its end
            record,
            malformed,
        };
        // One record of an inotify read (`struct inotify_event`): `name` points into the buffer, its padding off,
        // empty for an event on the watched directory itself.
        struct _inotify_record_t
        {
            int32_t descriptor;
            uint32_t mask;
            uint32_t cookie;
            string_t name;
        };
        _buffer_read_t _inotify_next(const uint8_t *buffer, size_t length, size_t *offset, _inotify_record_t *record);
        // One record of a ReadDirectoryChangesW buffer (FILE_NOTIFY_INFORMATION): its action, and its name as UTF-8 in
        // `name` (zero-terminated, its separators '/'), relative to the directory the read was on. A name that does not
        // fit `capacity` is malformed too: no file of the watch's can be named by it.
        _buffer_read_t _notify_next(const uint8_t *buffer, size_t length, size_t *offset, uint32_t *action, char *name, size_t capacity, size_t *name_length);
        // Whether inotify hears every change on a volume of this `statfs` type: not a network filesystem's, FUSE's, a
        // cluster's, or a pseudo-filesystem's (include/uapi/linux/magic.h).
        bool _inotify_hears_volume(uint32_t type);
        // Whether a name looks like Windows' short form (8.3, `PROGRA~1`): a name ReadDirectoryChangesW can report for
        // a file opened by its short name, lengthened before it is asked about.
        bool _short_name_like(string_t component);

        // A dialog's request made and its answer given with no dialog shown. **For a case, and
        // for nothing else** (`application::_set_activity_inputs`'s kind): no headless run can
        // put a dialog up, and what follows an answer - staged, the loop woken, delivered by
        // the turn after with a frame after that - is the library's and has to be asked. Two
        // calls and not one, an answer coming two ways that a case has to be able to make
        // both of: on another thread while the loop is asleep, and on the main thread from
        // inside the wait, as AppKit's completion handler is run by the very run loop the wait
        // is in. Each goes through the function a real dialog goes through and holds no rule
        // of its own. `_dialog_request`: main thread - the request as `show_open_file_dialog`
        // makes one, of `description`'s filters too (their room asked with no dialog
        // shown); null where it could not be made. `_dialog_answer`: any thread - the
        // answer as SDL gives one, `paths` ending in a null, and a null `paths` a dialog that
        // failed. A request never answered is abandoned by `_shutdown` as any other is.
        struct dialog_request_t;
        dialog_request_t *_dialog_request(dialog_callback_t callback, void *user_data, const dialog_description_t &description = {});
        void _dialog_answer(dialog_request_t *request, const char *const *paths);
        // **A dialog's properties**, as SDL_ShowFileDialogWithProperties reads them: the
        // window, the filters, the location, many, the title and the accept label - each set where
        // the description gives it and absent where it does not. The caller destroys them. 0 where
        // SDL could not make them.
        SDL_PropertiesID _dialog_properties(const dialog_description_t &description, const SDL_DialogFileFilter *filters, uint32_t filter_count);
    } // namespace filesystem

#if !defined(PYCO_NO_GRAPHICS)
    namespace graphics
    {
        SDL_GPUDevice *_device(context_t context);
        SDL_GPUCommandBuffer *_command_buffer(commands_t commands);
        SDL_GPURenderPass *_render_pass(commands_t commands);
        void _flush_thread_uploads();               // submits the calling thread's implicit uploads on every context (jobs, after a top-level job)
        void _close_copy_pass(commands_t commands); // ends the commands' open copy pass, if any: SDL allows only one at a time, and a pass, a blit or a submit must not follow an open one
        SDL_GPUTextureFormat _swapchain_format_sdl(context_t context, application::window_t window);
        SDL_GPUTextureFormat _texture_format_to_sdl(texture_format_t format);
        context_t _claimed_by(application::window_t window); // the context presenting to the window, or invalid (ui: the gpu backend needs one, the software backend refuses one)
        // The open pass's viewport is its whole target, one unit a pixel: whether a draw under the default
        // projection is pixel-exact. False outside a pass.
        bool _viewport_whole(commands_t commands);
        // The buffer's contents replaced from its start by `size` bytes, cycled as a whole update is - no stall under a frame
        // still reading it - and **what lies past `size` undefined**: for a buffer refilled every frame with
        // fewer bytes than it holds, where `update` cycles only a write of the whole. 0 bytes writes nothing.
        bool _update_contents(commands_t commands, buffer_t buffer, const void *data, uint32_t size);
    } // namespace graphics
#endif

    namespace shapes
    {
        // Flattening error allowed in output pixels: how far a curve may sit from the line
        // segments that replace it. A twentieth of a pixel is far below what the coverage
        // can express, and the cost is edges an icon-sized rasterise never notices. It is
        // this tight rather than the usual quarter-pixel because chord flattening only ever
        // cuts the corner - the error is one-sided and accumulates around a closed curve,
        // so a loose tolerance thins every round shape instead of blurring it. The ui's border
        // ring (render.cpp) flattens a box's corners by it too, so a box's curve is cut by one
        // rule whichever way its border is drawn.
        constexpr float32_t _TOLERANCE_PIXELS = 0.05f;
        // A miter's limit when a stroke gives none (a `miter_limit` of 0 or less): SVG's own default, the ratio of a
        // miter's length to half the stroke's width past which the join is a bevel. One rule for shapes' stroker, its
        // reach and the ui's tessellator.
        constexpr float32_t _MITER_LIMIT_DEFAULT = 4.0f;

        // **A fill, a stroke and a figure into a mask, made only where the mask can see them**: the public
        // `fill`, `stroke` and `rasterize` are these with `cull` set and no counts. A sub-curve outside the mask is its
        // chord, and a stroke's pieces outside it are not made - exact, so a tile of a figure of any size costs about
        // what the tile shows. `counts` (may be null): the points flattened (the stroker's and the outline's) and the
        // outline points a stroke emitted, a case's seam; `cull` false is the reference a case compares a tile against.
        struct _shape_counts_t
        {
            uint64_t flattened;
            uint64_t emitted;
        };
        bool _fill_window(mask_t *mask, const path_t &path, const transform_t &transform, fill_rule_t rule, allocator_t *scratch, _shape_counts_t *counts, bool cull);
        bool _stroke_window(mask_t *mask, const path_t &path, const transform_t &transform, const stroke_t &style, allocator_t *scratch, _shape_counts_t *counts, bool cull);
        bool _rasterize_window(mask_t *mask, const figure_t &figure, const transform_t &transform, allocator_t *scratch, _shape_counts_t *counts, bool cull);
    } // namespace shapes

    namespace text
    {
        // The keyed side of the atlas: R8 pages packed by shelves,
        // entries keyed by a caller's hash - a path mask by the path's hash, an icon by set, index
        // and size; glyphs are keyed by face, size, index and phase through the face's own tables.
        // Any thread, under the context's mutex. A page carries a version that moves with every
        // insert into it and with every compaction; a renderer keeps a mirror per page and
        // re-uploads the ones whose version moved. A find touches the entry, which is what keeps
        // compaction from evicting it; a found entry's rectangle is stable while a frame is open.
        struct _atlas_entry_t
        {
            uint32_t page;
            uint32_t x, y, width, height; // pixels in the page
        };
        bool _atlas_find(context_t context, uint64_t key, _atlas_entry_t *entry);
        bool _atlas_insert(context_t context, uint64_t key, uint32_t width, uint32_t height, const uint8_t *coverage, _atlas_entry_t *entry); // width * height bytes; false + set_error when no page has room
        uint32_t _atlas_entry_maximum(context_t context);                                                                                     // the widest and tallest one entry may be - the page less its padding; a larger mask is the caller's to cut into tiles
        uint32_t _atlas_entry_count(context_t context);                                                                                       // live entries, glyphs included
        constexpr uint64_t _ICON_KEY_SALT = 0x69636f6e5f6b6579ull;                                                                            // keeps icon keys apart from path keys in the keyed atlas
        // **The one rasteriser of an icon**, for icon_quad's one entry and ui::add_icon's tiles:
        // figure `index` of `set` in a box `width` x `height` pixels as drawn, fitted into it as unturned - the two
        // swapped under a quarter or three quarters - its aspect kept and centred, then mirrored across its vertical
        // axis where `mirror` says, then turned clockwise: the outline, before it is rasterised, in diagram::place's
        // order. Then reduced by 2^`level_x` along the box's x and 2^`level_y` along its y (a mask made
        // at a level, the fit and its centring the whole box's still). Into `mask`, whose (0, 0) is the reduced box's
        // pixel (`window_x`, `window_y`): a tile's window, apron included. `refused` (may be null): true where it failed
        // for a refused room, its figure decoded whole - told from a figure that is not one, which
        // fails every frame alike.
        bool _icon_rasterize(shapes::mask_t *mask, const shapes::figure_set_t &set, uint32_t index, uint32_t width, uint32_t height, rotation_t turn, bool mirror, uint32_t window_x,
                             uint32_t window_y, uint32_t level_x, uint32_t level_y, allocator_t *scratch, bool *refused = nullptr, shapes::_shape_counts_t *counts = nullptr);
        // Its key: the set, the index and the width as it always was, and the height, turn and mirror
        // mixed in only where they are not a square's unturned - so a square icon keeps its entry.
        uint64_t _icon_key(const shapes::figure_set_t &set, uint32_t index, uint32_t width, uint32_t height, rotation_t turn, bool mirror);
        bool _builtin_font_data(font_t font, const char **name, const void **data, uint32_t *size);     // fonts.cpp: the compressed TTF (binary_to_compressed_c -u8)
        float32_t _glyph_advance(context_t context, face_t face, float32_t pixel_size, uint32_t glyph); // the one door onto a glyph's width at a size (text::_advance_of), for a case to ask
        uint32_t _glyph_index(context_t context, face_t face, uint32_t codepoint);                      // the face's cmap (0 = missing); no fallback
        uint64_t _system_fallback_asks(context_t context);                                              // how often the system's cascade was asked: a cached answer is no ask

        // The solver's seam (pyco_base/src/ui/layout.cpp): a text leaf is shaped into the storage
        // it reserved at declaration - one glyph per codepoint plus ELLIPSIS_GLYPHS per line - on
        // any thread once the face is warm, and its lines are broken against the solved width on
        // the main thread. layout(), measure() and minimum_width() are the same code.
        constexpr uint32_t ELLIPSIS_GLYPHS = 3;
        struct _shaped_t
        {
            uint32_t count;
            float32_t width;                  // the widest of the lines its hard breaks make of it, each line's trailing spaces excluded: what a wrapped line is measured and aligned by, and what `layout` with no width reports
            float32_t advance_width;          // ... and with them, every advance: how far the text actually draws, which is what an inline box has to be as wide as
            float32_t height;                 // those lines' heights as the breaker adds them: each the tallest face on it, the style's gap under every one
            float32_t minimum_width;          // the widest unbreakable piece
            float32_t minimum_grapheme_width; // the widest grapheme, spaces excluded: what a text broken per grapheme can be no narrower than
            uint32_t break_opportunities;     // soft and hard: what bounds the line count of a word-wrapped text
            uint32_t hard_lines;              // the lines its hard breaks alone make of it, 1 for a text with none: more than `maximum_lines` means the limit drops text whatever the width
            float32_t ascent, descent;        // the style's own face's: what a line of its letters, and an empty line, is as tall as
        };
        // **A wrap that breaks inside a piece**: `character`, and `word_then_character` where a word is wider than the
        // width. The one question two answers follow from: such a text can be as narrow as its widest grapheme,
        // so that is its floor - a leaf's, and a paragraph's `minimum_width` - and it can make a line of every glyph, so
        // the glyph count bounds its lines where `break_opportunities` bounds a text broken at opportunities alone.
        inline bool _breaks_per_grapheme(wrap_t wrap) { return wrap == wrap_t::character || wrap == wrap_t::word_then_character; }
        uint32_t _codepoint_count(string_t text);
        bool _shape_text(context_t context, const text_style_t &style, string_t text, glyph_t *glyphs, uint32_t capacity, _shaped_t *out); // false + set_error for a bad style or refused scratch
        // How many rooms the context's doors have been refused, ever, from any thread: a ui frame reads it at
        // its begin, and a frame in which it moved writes no solved geometry back into lasting state. 0 for an invalid one.
        uint32_t _refusals(context_t context);
        // Lines against the options (wrapping, else truncation when constrained - which rewrites the glyphs), into `lines`
        // (break_opportunities + 2 suffice for word wrapping, glyph_count + 2 for the per-grapheme modes), their count in
        // `laid`. False for a bad context, no line room, or refused scratch (said): what it wrote is the caller's to let go.
        bool _break_lines(context_t context, const text_style_t &style, string_t text, glyph_t *glyphs, uint32_t *glyph_count, uint32_t glyph_capacity, const layout_options_t &options, line_t *lines, uint32_t line_capacity, vector2_t *size, float32_t *minimum_width, uint32_t *laid);
        // How wide a paragraph held to `maximum_lines` draws with no width to break or cut by: its
        // kept lines, the mark on the last of them with them, and nothing of the lines the limit
        // drops - which the shaped width, the widest of *all* its hard lines, is not. What a
        // fit leaf is as wide as; the caller asks only where `hard_lines` says text is dropped.
        // The glyphs are read and left alone (a scratch copy is broken); false for a bad context or refused scratch, said.
        bool _limited_width(context_t context, const text_style_t &style, string_t text, const glyph_t *glyphs, uint32_t glyph_count, truncate_t truncate, uint32_t maximum_lines, float32_t *width);
        // How often the atlas's pages have been repacked. A repack moves where a glyph or a mask
        // stands in its page, and that place is in a frame's render buffer: two frames of one
        // picture differ in it, once, where a repack came between them. What a runner that
        // compares two frames' buffers asks, to pass such a pair over.
        uint32_t _repack_count(context_t context);
        // **A consumer of the atlas** - a ui context drawing with this text context - comes and
        // goes. Each compacts at its own begin, so with two the letters a
        // context's last frame drew are two compactions old at its next begin: the crowded
        // eviction spares as many compactions as there are consumers, and one where there are
        // none, as it always did.
        void _consumer(context_t context, bool add);
        // **An editor's rooms, had before a caller that must be whole touches anything**: room for
        // `count` more marks (`add_mark` then takes a free slot or this room, never refused), and room for a set's
        // `count` carets (`editor_set_carets` then puts them without asking). False, the editor as it was; nothing said -
        // the caller says what its refusal means. editor.cpp.
        bool _editor_marks_room(editor_t *editor, uint32_t count);
        bool _editor_carets_room(editor_t *editor, caret_set_t set, uint32_t count);
        // **The first of two bytes in a span**: the first offset in [from, to) of `text` holding `first` or `second` - the
        // same byte twice for one, a letter's two cases for ASCII folding - or, holding neither, the span's end: `to` held
        // to text.length (and that end when `from` is at or past it). What find skips by, to the next place a match can
        // begin, and the search's fuzzy matcher. **No load reads a byte at or past the span's end**, not even one a mask
        // would discard: 16 bytes at a time where 16 lie before it, the rest a byte at a time - NEON on arm64, SSE2 on
        // x86-64, a byte at a time elsewhere, the same answer from each. Any thread; allocates nothing. scan.cpp.
        uint32_t _scan_bytes(string_t text, uint32_t from, uint32_t to, uint8_t first, uint8_t second);
    } // namespace text

    namespace ui
    {
        bool _owns_window(application::window_t window); // a software context presents to it (graphics::claim refuses such a window)
#if !defined(PYCO_NO_GRAPHICS)
        // **A window graphics will not draw this frame**: `begin_window` answering
        // false for a window nobody can see says so, the one module that knows - a screenshot asked
        // of it is drawn - and every context on that window gives back the text frame its `begin`
        // took, which `upload` would have and which held the group's compaction until its next begin.
        void _window_not_drawn(application::window_t window);
#endif
        bool _font_data(font_t font, const char **name, const void **data, uint32_t *size); // fonts.cpp: the compressed TTF of a built-in face

        // The core (pyco_base/src/ui/): the element record and the tree read-back, which
        // is what lets tests/core check the tree shape, the derived walks and a splice's rebasing
        // headlessly. The engine's own state is in pyco_base/src/ui/internal.h.
        constexpr uint32_t ELEMENT_SCOPE_ONLY = 1u << 0;     // sets scope properties and has no layout of its own: push_forced_state's element, a part's root. Transparent to the solver: its children lay out as its parent's
        constexpr uint32_t ELEMENT_FLOATING_ROOT = 1u << 1;  // a root of its own (a popup, a tooltip): declared inline, kept out of its parent's child chain, walked as a separate tree
        constexpr uint32_t ELEMENT_TRANSFORM_ROOT = 1u << 2; // box_t::transform: descendants are laid out in its local space, unsnapped
        constexpr uint32_t ELEMENT_VIRTUAL = 1u << 3;        // virtual_box: a leaf in its root's solve, then a nested root of what its callback declared
        constexpr uint32_t ELEMENT_TRACK_X = 1u << 4;        // a scroll container's horizontal track, declared by begin_box when scrollbars is set; the solver sizes and places it
        constexpr uint32_t ELEMENT_TRACK_Y = 1u << 5;        // the vertical one
        constexpr uint32_t ELEMENT_INTERACTIVE = 1u << 6;    // item / begin_item: it carries an interaction record and is hit-tested
        constexpr uint32_t ELEMENT_NO_HIT = 1u << 7;         // box_t::no_hit: drawn, and passed by the hit walk with its whole subtree

        // One array per builder, in that builder's arena, appended in declaration order and
        // linked explicitly; index 0 is unused so that 0 can mean "none". The walks the solver
        // and the renderer need - a preorder and its reverse - are derived at end in O(n) from
        // the links, so nothing in the core recurses.
        struct _element_t
        {
            uint32_t parent;                                // 0 for the frame's root; a floating root keeps the element it was declared in (its id path, its scope)
            uint32_t first_child, last_child, next_sibling; // sibling order = declaration order; last_child makes append O(1)
            uint32_t root;                                  // the root this element belongs to: the builder's, or a floating root's
            uint32_t depth;                                 // 0 at a root
            uint64_t id;                                    // 0 = anonymous: never interactive, never stateful
            uint32_t flags;                                 // ELEMENT_*
            uint32_t box;                                   // index into the builder's box array; 0 = none
            uint32_t scope;                                 // index into the builder's scope array: what the element inherits
            uint32_t render_local;                          // element-local render commands; 0 = none
            uint32_t text;                                  // a text leaf's record in the builder's text array; 0 = none
            uint32_t item;                                  // an interactive element's record in the builder's item array; 0 = none
            const char *name;                               // the component's name ("button"), a bare box's id string, or "box"
            source_t source;                                // the caller's file and line in debug builds, {} in release
            // Points to pixels for this element - its extents, padding, gap, offset, style
            // lengths, its own buffer and its text: the context's scale times the zoom of its own
            // scope (`scope_t::zoom`, the product of every `box_t::zoom` above it and its own),
            // the one expression, said once where the element is made. A
            // part's elements take the scale their builder was begun with. Everything below the
            // declaration reads this and nothing else.
            float32_t scale;
            // written by the solve:
            rectangle_t rectangle; // pixels, window space (or the local space of the nearest transform root)
            rectangle_t clip;      // the clip the element is drawn and hit-tested with
            bool hidden;           // hidden by a collapsing parent
            bool solved;           // its rectangle is this frame's: written by the solve - an anchored box's subtree only once its function has placed it (box_t::anchor)
        };

        // The entry every declaration goes through - begin_box, box, the scope pushes, and
        // item, text, begin_floating - opening a container closed by end_box.
        // Tests stage a floating root with ELEMENT_FLOATING_ROOT directly.
        element_t _begin_element(builder_t builder, const box_t &box, uint32_t flags, const char *name, source_t source);

        // A floating root with its anchor and placement: what begin_floating declares;
        // tests stage one with it to check the placement rules. The anchor
        // is the element with `anchor_id` (its rectangle of this frame), or `anchor_point`
        // (window points) when anchor_id is 0 - window points whatever scope is open, where the
        // public doors take the caller's: the core's own roots are declared
        // at `end`, outside every zoom. Closed by end_box.
        element_t _begin_floating(builder_t builder, const box_t &box, uint64_t anchor_id, vector2_t anchor_point, bool at_point, const placement_t &placement, const char *name, source_t source); // `at_point` is floating_options_t's: the point is an anchor even at the window's origin

        uint32_t _find_element(builder_t builder, uint64_t id); // the element with that id in the builder, 0 when none

        // The core's own state kind, under a scroll container's id: its offset in points,
        // float64_t so a virtual container's content can be a billion points tall. Registered
        // at create; the wheel handling writes it, the layout tests write it directly.
        struct _scroll_state_t
        {
            float64_t x, y;                 // the container's position, points: what the solve places with and clamps
            float64_t target_x, target_y;   // scroll_to's destination while one is running
            float64_t start_x, start_y;     // where that leg began: an eased scroll interpolates, it does not decay
            float64_t wrote_x, wrote_y;     // what the advance last wrote: a value the solve has since clamped ends the leg
            float32_t elapsed_x, elapsed_y; // seconds into each leg. **Per axis, like every other field here**: one
            float32_t seconds_x, seconds_y; // shared clock let a notch on one axis restart the other's easing from zero
                                            // without re-basing its start, which snapped that axis back to where its
                                            // own leg began
            bool animating_x, animating_y;
            bool began_x, began_y; // a notch began this axis's leg, from rest, in the `begin` now running: that begin's step is not its first. Raised by the resolve alone and put down by that step alone, for every state it walks (_scroll_advance)
        };
        state_kind_t _scroll_kind(context_t context);

        // A text leaf: what text() declared, what the measure pass shaped into the
        // storage reserved at declaration (one glyph per codepoint plus an ellipsis), and the
        // lines the height pass broke against the solved width. In the builder's arena; a
        // spliced part's come along with the element indices rebased.
        struct _text_leaf_t
        {
            uint32_t element;
            string_t text;                  // in the builder's arena
            pyco::text::text_style_t style; // the face resolved (the scope's, else the context's default), the size in pixels
            paint_t paint;                  // the text paint resolved from the options and the scope
            pyco::text::wrap_t wrap;
            pyco::text::truncate_t truncate;
            pyco::text::align_t align;
            uint32_t maximum_lines;      // 0 = no limit
            float32_t line_height;       // text::layout_options_t's, as declared: the text module judges it
            pyco::text::glyph_t *glyphs; // glyph_capacity of them
            uint32_t glyph_capacity;
            uint32_t glyph_count; // after the measure pass
            pyco::text::line_t *lines;
            uint32_t line_count;              // after the height pass
            float32_t width;                  // pixels: the unwrapped width (the measure pass)
            float32_t minimum_width;          // the widest unbreakable piece
            float32_t minimum_grapheme_width; // the widest grapheme: the floor of a leaf broken per grapheme
            uint32_t break_opportunities;     // soft and hard: what bounds the line count
            vector2_t size;                   // the laid-out extent (the height pass)
            float32_t reveal;                 // 1 = all of it; below that, the fraction of the graphemes drawn
            float32_t reveal_fade;            // graphemes faded in at the leading edge
            // text_options_t::highlights widened to whole graphemes, merged, sorted, in the builder's arena: what
            // the emission lights (null = none)
            pyco::text::match_span_t *highlights;
            uint32_t highlight_count;
            paint_t highlight; // resolved: the caller's, else the theme's accent
            bool measured;
            bool refused; // its glyphs' room was refused at declaration, and said: never measured, drawn as nothing
        };
        const _text_leaf_t *_frame_texts(context_t context, uint32_t *count); // the most recently ended frame's text leaves ([0] unused)

        // Interaction. An input event enters the context's queue and is resolved by
        // the next begin, exactly as application's hook delivers one - which is what lets a
        // headless test drive a whole gesture through the path a real window uses. The clock
        // the gestures measure against (double clicks, repeat, hover) is application::time()
        // unless a test sets it.
        // `stamp`: where it stands among the group's input - the hook's, the
        // iteration and the event's index; 0, a case's, stamps it after everything queued so far.
        void _queue_event(context_t context, const application::event_t &event, uint64_t stamp = 0);
        // **Edit's roles**: whether `context` takes `role` now - its focused item declared the
        // role's chord in its last frame; true for a role that is no Edit role. Between frames, main thread.
        bool _menu_role_takes(context_t context, application::menu_role_t role);
        // A record of a drag from another application, as the context's hook queues it - for a
        // headless case, which has no poll to make one.
        void _queue_drop(context_t context, const application::_drop_record_t &record, uint64_t stamp = 0);
        // ... and where the group's held drag is, as the hook queues it.
        void _queue_drag_place(context_t context, const application::_drag_place_record_t &record, uint64_t stamp = 0);
        // **The context's update hook, run by a case**: this iteration's events
        // and records of its window queued as an iteration of application's loop queues them -
        // what a case driving several windows through `application::_post_event` hands each.
        void _take_events(context_t context);
        void _set_time(context_t context, float64_t seconds);
        // **No case reads the wall clock**: a context with neither an
        // application's time nor a driven one reads `seconds` instead of now() while `fixed` - what
        // a suite sets once, before its first case - and every frame that did read now() is counted,
        // so a suite asks that none did, however long it has run. A case's own _set_time moves it on.
        void _fix_wall_clock(bool fixed, float64_t seconds);
        int64_t _wall_clock_frames();
        uint64_t _hot(context_t context);     // the element the pointer is over, as the last begin resolved it
        uint64_t _active(context_t context);  // the item a button is held on
        uint64_t _focused(context_t context); // the keyboard's owner
        uint32_t _layer_count(context_t context);

        // Drag and drop: what a drop does, out of what both sides allow (0 reading as
        // DROP_COPY on either) and what the held modifiers ask for. The platform's table - macOS:
        // Option copies, Option and Command link, Command moves; elsewhere: Control copies, Control
        // and Shift link, Shift moves - and an ask that is not allowed, or none, takes the first of
        // move, copy and link that is. 0 when the two share none. The table is a parameter so a
        // case checks both on whichever platform it runs on; the resolve passes the native one.
        enum class _drop_keys_t : uint32_t
        {
            macos = 0,
            other,
        };
        uint32_t _drop_operation(uint32_t source_operations, uint32_t target_operations, uint32_t modifiers, _drop_keys_t keys);

        const box_t *_boxes(builder_t builder, uint32_t *count);               // the builder's box records, by _element_t::box (index 0 unused)
        const _element_t *_elements(builder_t builder, uint32_t *count);       // a builder's array as it stands (count includes the unused index 0)
        const scope_t *_scopes(builder_t builder, uint32_t *count);            // its scope records: 0 = the base, then one per box that set a property
        const _element_t *_frame_elements(context_t context, uint32_t *count); // the most recently ended frame's tree, valid until the next end
        const uint32_t *_frame_preorder(context_t context, uint32_t *count);   // its derived walk: every parent before its children, siblings in declaration order, the frame's root's tree first then each floating root's
        const uint32_t *_frame_reverse(context_t context, uint32_t *count);    // the same walk reversed: every child before its parent
        const scope_t *_frame_scopes(context_t context, uint32_t *count);

        // The render buffer: one fixed-size record per primitive, the record the gpu
        // shader reads by @record_index (pyco_base/src/ui/ui_shader.h's record_t is its twin,
        // checked by static_asserts in render_gpu.cpp) and the software renderer walks. Every
        // record carries a clip, a transform and a layer; a clip chains to the one it was
        // pushed under and the renderers walk the chain, so nested rounded and transformed
        // clips are exact. Coordinates are pixels in the space of the record's transform.
        enum class _primitive_kind_t : uint32_t
        {
            rect = 0,           // rectangle, radii, fill, border + width, shadow: one record draws all three
            glyph,              // rectangle, an atlas page and uv, a color
            image,              // rectangle, a texture slot, uv, tint, radii; stretched or tiled - a nine-sliced paint arrives as nine of these
            quad,               // four points and a feather: what a stroke tessellates into
            mask,               // like a glyph: a path's coverage, rasterised on the CPU and cached in the atlas by the path's hash
            color_glyph,        // a color glyph: a color page's premultiplied region drawn in its own colors, colors[0]'s alpha its opacity
            mask_pending,       // a buffer's mask to make: header[3] its source in `local_masks`; emission makes the tiles seen and draws those, never this
            decoration_pending, // a buffer's wavy or dotted run to make: header[3] its source in `local_decorations`; emission makes the stretch seen, never this
        };
        constexpr uint32_t PRIMITIVE_TILE = 1u << 0;     // image: the region repeats (uv modulo); else it is stretched over the rectangle
        constexpr uint32_t PRIMITIVE_NEAREST = 1u << 1;  // image: sampled nearest - pixel art drawn at an integer scale stays crisp
        constexpr uint32_t PRIMITIVE_GRADIENT = 1u << 2; // the fill (a quad's, a glyph's or a mask's color too) is the run whose header colors[1] indexes in the gradient table, laid by `gradient`'s two points
        // image: two bits, the source turned clockwise in quarter turns before it is sampled. It
        // rides in the flags rather than in a field of its own because it is a *permutation of the
        // unit coordinate* and nothing else - the record's uv stays the axis-aligned region it
        // always was, and a rect of two corners could not express a turn in any case.
        constexpr uint32_t PRIMITIVE_ROTATION_SHIFT = 3;
        constexpr uint32_t PRIMITIVE_ROTATION_MASK = 3u << PRIMITIVE_ROTATION_SHIFT;
        constexpr uint32_t MAXIMUM_CLIP_CHAIN = 8; // clips a renderer walks per fragment; ui.psl loops the same number

        struct _primitive_t
        {
            float32_t rectangle[4]; // x, y, width, height; a quad's bounding box
            float32_t radii[4];     // rect / image: top-left, top-right, bottom-right, bottom-left. quad: p0.x p0.y p1.x p1.y
            uint32_t colors[4];     // fill (a tint, a glyph's color), gradient end, border, shadow: unorm 8:8:8:8 straight alpha, the opacity applied
            float32_t gradient[4];  // start.x start.y end.x end.y, absolute: a linear axis, a radial centre and a point on its radius, an angular centre and its zero direction
            float32_t shadow[4];    // blur, offset.x, offset.y, spread
            float32_t uv[4];        // image / glyph / mask: u0 v0 u1 v1. quad: p2.x p2.y p3.x p3.y
            uint32_t header[4];     // kind | flags << 8 | band << 16 | layer << 20 (band: the index of its BAND_* bit), clip, transform, texture (image: the frame's image slot; glyph / mask: the atlas page)
            float32_t extra[4];     // border width, a quad's feather, an image's repeats across x and y (1 = stretch)
        };
        constexpr uint32_t _primitive_kind(const _primitive_t &primitive) { return primitive.header[0] & 0xffu; }
        constexpr uint32_t _primitive_flags(const _primitive_t &primitive) { return (primitive.header[0] >> 8) & 0xffu; }
        constexpr uint32_t _primitive_rotation(const _primitive_t &primitive) { return (_primitive_flags(primitive) & PRIMITIVE_ROTATION_MASK) >> PRIMITIVE_ROTATION_SHIFT; }
        constexpr uint32_t _primitive_band(const _primitive_t &primitive) { return (primitive.header[0] >> 16) & 0xfu; }
        constexpr uint32_t _primitive_layer(const _primitive_t &primitive) { return primitive.header[0] >> 20; }

        // The frame's gradient table, beside the clip and transform tables. A
        // run is a header entry - kind, space, spread, stop count - followed by its stops, each
        // its position and midpoint (their float bits) and its color (unorm 8:8:8:8, straight,
        // the opacity applied, as a record's own colors are). A gradient record's colors[1] is
        // the index of its run's header; index 0 is an empty header, so a zeroed record names a
        // run of no stops. ui_shader.h's gradient_entry_t is its twin.
        struct _gradient_entry_t
        {
            uint32_t data[4];
        };

        struct _clip_t // index 0 = none
        {
            float32_t rectangle[4];
            float32_t radii[4];
            uint32_t transform; // the space the rectangle is in
            uint32_t parent;    // the clip this one was pushed under; 0 ends the chain
            uint32_t _pad[2];
        };
        struct _transform_t // index 0 = the identity; the affine of shapes::transform_t: x' = a x + c y + e, y' = b x + d y + f
        {
            float32_t forward[8]; // a b c d, e f 0 0
            float32_t inverse[8];
        };
        struct _image_slot_t // the textures the frame's image records point at, one slot per distinct texture or surface
        {
#if !defined(PYCO_NO_GRAPHICS)
            graphics::texture_t texture;
#endif
            const shapes::surface_t *surface;
            uint32_t width, height; // source pixels
        };
        const _primitive_t *_frame_primitives(context_t context, uint32_t *count); // the most recently ended frame's buffer, valid until the next end
        uint64_t _masks_made(context_t context);                                   // the mask tiles the context has rasterized: a case's count of what a frame made
        shapes::_shape_counts_t _mask_counts(context_t context);                   // the points their making flattened and the outline points it emitted
        // The frame the last `end` left, rasterised by the software backend's own code over `clear`
        // into a new image on `allocator` - the bands named alone (BAND_*; 0 = every band), as the
        // gpu's `draw_options_t::bands` draws them: what a case compares one band of two contexts'
        // frames by. A software context, between its `end` and its
        // `present`: the frame's glyphs stand in the atlas until then.
        bool _rasterize_bands(context_t context, uint32_t bands, color_t clear, image_t *image, allocator_t *allocator);
        const _clip_t *_frame_clips(context_t context, uint32_t *count);
        const _gradient_entry_t *_frame_gradients(context_t context, uint32_t *count); // the gradient table: a run's header, then its stops
        const _transform_t *_frame_transforms(context_t context, uint32_t *count);
        const _image_slot_t *_frame_images(context_t context, uint32_t *count);
        bool _registered_image(context_t context, const char *name, paint_t *paint); // register_image's table: the paint that names it; false when unregistered
        bool _owns_window(application::window_t window);                             // a software core context presents to it; ui::_owns_window asks

        // The style maths (style.cpp), pure: the scope fold and the color packing the records use.
        bool _style_sets_scope(const style_t &style); // any inherited field set
        // The inherited fields into a scope derived from the parent's: text, face and size replace, opacity multiplies.
        // False where a set `font_size` or `icon_size` is no size (`_size_valid`): that one is not folded - the scope keeps
        // what it inherited - and the rest are; the caller says it.
        bool _fold_style(scope_t *scope, const style_t &style);
        bool _size_valid(const length_t &size);                 // a size: set, finite and above 0
        uint32_t _pack_color(color_t color, float32_t opacity); // unorm 8:8:8:8, r in the low byte, alpha times opacity
    } // namespace ui

} // namespace pyco
