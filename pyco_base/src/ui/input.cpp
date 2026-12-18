// input.cpp - the ui core's interaction: the queue application's hook fills
// between frames, the resolve `begin` runs over the *previous* frame's solved tree - hit testing
// under clips and transforms, hot / active / focus / capture, gestures, drag and drop, wheel and
// scrollbar routing, key routing, typed text - and the declaration side that reads what the
// resolve decided. Every rule the imgui engine had to be argued into is written here once: hot is
// geometric even while something is pressed, focus is separate from active, capture is asked for,
// keys are consumed by the innermost element that declared them.

#include "internal.h"
#include <math.h>   // fabsf, floorf
#include <stdio.h>  // snprintf: a hover-only item's refused options, named
#include <string.h> // memset

namespace pyco
{
    namespace ui
    {
        // ---- the queue ------------------------------------------------------------------

        static uint32_t _button_bit(application::mouse_button_t button)
        {
            switch (button)
            {
            case application::mouse_button_t::left:
                return POINTER_BUTTON_LEFT;
            case application::mouse_button_t::right:
                return POINTER_BUTTON_RIGHT;
            case application::mouse_button_t::middle:
                return POINTER_BUTTON_MIDDLE;
            default:
                return 0;
            }
        }

        // **Edit's roles as the keys they are**: each role's chord, the platform's command key with it -
        // the editing core's own (text/keymap.cpp), which every field, the code editor, the grid and the diagram answer.
        // False for a role that is no Edit role: no key is its.
        constexpr uint32_t MENU_ROLE_COMMAND = application::MODIFIER_COMMAND;
        static bool _menu_role_chord(application::menu_role_t role, chord_t *chord)
        {
            switch (role)
            {
            case application::menu_role_t::undo:
                *chord = {application::key_t::z, MENU_ROLE_COMMAND};
                return true;
            case application::menu_role_t::redo:
                *chord = {application::key_t::z, MENU_ROLE_COMMAND | application::MODIFIER_SHIFT};
                return true;
            case application::menu_role_t::cut:
                *chord = {application::key_t::x, MENU_ROLE_COMMAND};
                return true;
            case application::menu_role_t::copy:
                *chord = {application::key_t::c, MENU_ROLE_COMMAND};
                return true;
            case application::menu_role_t::paste:
                *chord = {application::key_t::v, MENU_ROLE_COMMAND};
                return true;
            case application::menu_role_t::select_all:
                *chord = {application::key_t::a, MENU_ROLE_COMMAND};
                return true;
            case application::menu_role_t::none:
            case application::menu_role_t::about:
            case application::menu_role_t::settings:
            case application::menu_role_t::quit:
            case application::menu_role_t::window:
            case application::menu_role_t::help:
                return false;
            }
            return false;
        }

        void _queue_event(context_t context, const application::event_t &event, uint64_t stamp)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                return;
            }
            // An Edit role chosen in the menu bar: the role's chord, down and up, in the place the choice stands -
            // routed to the focused item through the keys it declared, as the keystroke itself would be. The bar
            // answered the keystroke, so the item hears it once. Any other item of the bar is the app's to act on.
            // **The choice itself is queued as well, whatever its role**, as a record the resolve passes over but for
            // the leader (leader.cpp): a choice made by its keys is a key that came, though the key was told to
            // nobody (application's `menu_barred`), and a modifier's tap with it between is no tap.
            if (event.type == application::event_type_t::menu_chosen)
            {
                chord_t chord = {};
                if (_menu_role_chord(event.menu_role, &chord))
                {
                    application::event_t key = {};
                    key.type = application::event_type_t::key_down;
                    key.window = event.window;
                    key.time = event.time;
                    key.key = chord.key;
                    key.chord_key = chord.key; // a role's chord is its letter
                    key.modifiers = chord.modifiers;
                    _queue_event(context, key, stamp);
                    key.type = application::event_type_t::key_up;
                    _queue_event(context, key, stamp);
                }
            }
            if (state->events.length >= MAXIMUM_EVENTS_QUEUED)
            {
                // Frames stopped coming for long enough to fill the queue. Losing a release
                // here would leave a button held for ever, so the loss is recorded and the
                // next resolve cancels whatever gesture was in flight.
                state->events_overflowed = true;
                return;
            }
            // Its room and its text's had first: refused, it is the loss a full queue is - recorded, said once,
            // and the next resolve cancels whatever gesture was in flight, as for an overflow. A text's length is asked
            // in its own size before it is narrowed: one past what a list can say is refused as a
            // refused room is, never wrapped into a small reserve and copied past it.
            size_t text_length = event.text ? strlen(event.text) : 0;
            if (!list_reserve_more(&state->events, 1) ||
                (event.text && (text_length >= (size_t)UINT32_MAX || !list_reserve_more(&state->event_text, (uint32_t)text_length + 1))))
            {
                if (!state->events_overflowed)
                {
                    set_error("ui: the room to queue an event was refused: it is lost, as a full queue's is");
                }
                state->events_overflowed = true;
                return;
            }
            _queued_event_t *queued = &list_push_reserved(&state->events);
            queued->event = event;
            queued->event.text = nullptr;
            queued->stamp = stamp ? stamp : ++state->share->stamp_high;
            state->share->stamp_high = maximum(state->share->stamp_high, queued->stamp);
            if (event.text)
            {
                queued->text_offset = state->event_text.length + 1; // 0 = no text
                for (const char *character = event.text; *character; character++)
                {
                    list_push_reserved(&state->event_text) = *character;
                }
                list_push_reserved(&state->event_text) = (char)0;
            }
        }

        void _queue_drop(context_t context, const application::_drop_record_t &record, uint64_t stamp)
        {
            application::event_t event = {};
            event.type = record.kind == application::_drop_kind_t::begin ? application::event_type_t::drop_begin
                                                                         : (record.kind == application::_drop_kind_t::position ? application::event_type_t::drop_position : application::event_type_t::drop_complete);
            event.window = record.window;
            event.x = record.x;
            event.y = record.y;
            _context_t *state = _context(context);
            uint32_t before = state ? state->events.length : 0;
            _queue_event(context, event, stamp);
            if (state && state->events.length > before)
            {
                _queued_event_t *queued = &state->events.data[state->events.length - 1];
                queued->drop = record.drop;
                queued->placed = record.placed;
                queued->dropped = record.dropped;
            }
        }

        void _queue_drag_place(context_t context, const application::_drag_place_record_t &record, uint64_t stamp)
        {
            application::event_t event = {};
            event.window = record.window;
            event.x = record.x;
            event.y = record.y;
            _context_t *state = _context(context);
            uint32_t before = state ? state->events.length : 0;
            _queue_event(context, event, stamp);
            if (state && state->events.length > before)
            {
                _queued_event_t *queued = &state->events.data[state->events.length - 1];
                queued->place_kind = 1 + (uint32_t)record.kind;
                queued->place_session = record.session;
                queued->place_inside = record.inside;
                queued->place_other = record.other;
            }
        }

        // A pad belongs to the process, so its events name no window and every context would
        // otherwise take every one of them. The context that takes a pad is the one whose window
        // has the **keyboard** focus, since the pad drives what the keyboard would; none takes it
        // when no window is focused, and a headless context takes nothing at all. The pinch
        // answered the same question with `_gesture_window`, and this is the keyboard's half of it.
        //
        // **Inside a frame it is the frame's read**, made once at `begin` and kept with the clock
        // (`window_focused`): the resolve and `ui::window_focused` answer one
        // question once. Between frames - this context's update hook, which routes the pad's
        // events of an iteration before that iteration's frame begins - there is no frame's read
        // yet, and the window may have taken the focus in this very iteration's pump: the hook
        // asks the platform (`_takes_gamepad_now`), or a press made as the window came forward
        // would be routed by the frame before's answer and lost.
        bool _takes_gamepad(const _context_t *state)
        {
            return handle_is_valid(state->window.handle) && state->window_focused;
        }

        static bool _takes_gamepad_now(const _context_t *state)
        {
            return handle_is_valid(state->window.handle) && application::has_focus(state->window);
        }

        // A stick is an axis and a direction is a threshold crossing, so it takes two numbers and
        // not one: with a single threshold a thumb resting on it walks a menu up and down for as
        // long as it rests there. In at ENTER, out at LEAVE **on the latched side**: a thumb that
        // has crossed the middle is pointing the other way, and a latch that survived that would
        // go on repeating a direction the stick no longer points in - so the far side is neutral
        // below ENTER and the far direction at it.
        int32_t _stick_direction(int32_t latched, float32_t value)
        {
            if (value >= GAMEPAD_STICK_ENTER)
            {
                return 1;
            }
            if (value <= -GAMEPAD_STICK_ENTER)
            {
                return -1;
            }
            if (latched != 0 && value * (float32_t)latched > GAMEPAD_STICK_LEAVE)
            {
                return latched;
            }
            return 0;
        }

        // The left stick as the pads have it now, the strongest of the connected ones on each
        // axis, so a menu is walked by whichever a person picked up. False where this context
        // does not walk by a pad at all: it did not ask for it, or its window has not the focus.
        static bool _stick_axes(const _context_t *state, bool takes, float32_t axes[2])
        {
            axes[0] = 0.0f;
            axes[1] = 0.0f;
            if (!state->gamepad_navigation || !takes)
            {
                return false;
            }
            uint32_t pad_count = application::gamepad_count();
            for (uint32_t index = 0; index < pad_count; index++)
            {
                application::gamepad_t pad = application::gamepad_at(index);
                float32_t values[2] = {application::gamepad_axis(pad, application::gamepad_axis_t::left_stick_x),
                                       application::gamepad_axis(pad, application::gamepad_axis_t::left_stick_y)};
                for (uint32_t axis = 0; axis < 2; axis++)
                {
                    if (fabsf(values[axis]) > fabsf(axes[axis]))
                    {
                        axes[axis] = values[axis];
                    }
                }
            }
            return true;
        }

        bool _stick_would_move(const int32_t latched[2], const float32_t axes[2])
        {
            return _stick_direction(latched[0], axes[0]) != latched[0] || _stick_direction(latched[1], axes[1]) != latched[1];
        }

        // **The records a context takes** - the person's input, and nothing that reaches outside it: one list, asked by the
        // window path below (what it queues of application's events) and by `queue_event` (what a context with no window
        // is handed) alike, so the two never differ. A finger's record is not among them: the core reads the
        // trackpad's fingers as the wheel and the pinch, never as a record of its own. A `switch` over every enumerator with
        // no `default`: `-Wswitch` names the next one added.
        static bool _event_taken(application::event_type_t value)
        {
            switch (value)
            {
            case application::event_type_t::key_down:
            case application::event_type_t::key_up:
            case application::event_type_t::text_input:
            case application::event_type_t::text_editing:
            case application::event_type_t::mouse_move:
            case application::event_type_t::mouse_down:
            case application::event_type_t::mouse_up:
            case application::event_type_t::mouse_wheel:
            case application::event_type_t::pinch_begin:
            case application::event_type_t::pinch_update:
            case application::event_type_t::pinch_end:
            case application::event_type_t::window_focus_lost:
            case application::event_type_t::window_mouse_left:
            case application::event_type_t::gamepad_button_down:
            case application::event_type_t::gamepad_button_up:
            case application::event_type_t::menu_chosen:
                return true;
            case application::event_type_t::finger_down:
            case application::event_type_t::finger_up:
            case application::event_type_t::finger_move:
            case application::event_type_t::finger_canceled:
            case application::event_type_t::none:
            case application::event_type_t::window_resized:
            case application::event_type_t::window_focus_gained:
            case application::event_type_t::window_close_requested:
            case application::event_type_t::file_dropped:
            case application::event_type_t::quit_requested:
            case application::event_type_t::clipboard_updated:
            case application::event_type_t::window_moved:
            case application::event_type_t::window_pixel_size_changed:
            case application::event_type_t::window_scale_changed:
            case application::event_type_t::window_shown:
            case application::event_type_t::window_hidden:
            case application::event_type_t::window_minimized:
            case application::event_type_t::window_maximized:
            case application::event_type_t::window_restored:
            case application::event_type_t::window_mouse_entered:
            case application::event_type_t::window_fullscreen_entered:
            case application::event_type_t::window_fullscreen_left:
            case application::event_type_t::window_display_changed:
            case application::event_type_t::window_exposed:
            case application::event_type_t::window_occluded:
            case application::event_type_t::display_changed:
            case application::event_type_t::gamepad_added:
            case application::event_type_t::gamepad_removed:
            case application::event_type_t::drop_begin:
            case application::event_type_t::drop_position:
            case application::event_type_t::text_dropped:
            case application::event_type_t::drop_complete:
            case application::event_type_t::activity_changed:
                return false;
            }
            return false; // a value no enumerator is: a record never trusted more than SDL's
        }

        // application's own translation is the only one: the hook takes the frame's events
        // after they are handled, so several polls before a begin accumulate rather than
        // overwrite, and a test hands the same records to _queue_event directly.
        static void _update_hook(void *user_data)
        {
            _context_t *state = (_context_t *)user_data;
            if (!handle_is_valid(state->window.handle))
            {
                return;
            }
            // **A stick that crosses its threshold is a reason for a frame, and it is no event**.
            // A stick that moves is a joystick axis event in SDL's queue - a
            // turn, and so this update - which pyco base tells nobody of, and a turn that told
            // nobody is no frame: the latch that makes a direction of it is moved by `begin`, in
            // a frame nobody would ask for. So the turn looks, with the latch's own function,
            // moves nothing, and says a frame is wanted where the latch would move. A stick held
            // still is no event and no turn, which is right: its direction repeats by a time the
            // resolve asks for.
            float32_t axes[2] = {};
            if (_stick_axes(state, _takes_gamepad_now(state), axes) && _stick_would_move(state->interaction.stick, axes))
            {
                application::_frame_wanted();
            }
            uint32_t count = application::event_count();
            const application::event_t *events = application::events();
            // **A drag from another application is followed by its records and not by the
            // events**: a record names the OS drag it is about, folds a run of
            // positions into the last, and is never one of what a full poll gives up - where the
            // events are one a dropped file, six hundred of them past both this queue and the
            // poll's own cap, and say nothing of which drag they belong to. Queued in the order
            // they stand among the events.
            uint32_t record_count = 0;
            const application::_drop_record_t *records = application::_drop_records(&record_count);
            uint32_t record_index = 0;
            // **And a held drag of the group's by where it is**: the records
            // `application` wrote as it translated the holding window's pointer, the ones said to
            // this window - in the iteration they were made, whatever order the app then begins its
            // windows in.
            uint32_t place_count = 0;
            const application::_drag_place_record_t *places = application::_drag_place_records(&place_count);
            uint32_t place_index = 0;
            // Each stamped where it stands: the iteration, then twice its index and one more for
            // the event of that index, a record before it - one order for every member's queue.
            uint64_t iteration = application::_iteration() << 32;
            for (uint32_t event_index = 0; event_index <= count; event_index++)
            {
                uint64_t record_stamp = iteration | ((uint64_t)event_index * 2 + 1);
                for (; record_index < record_count && (records[record_index].event_index <= event_index || event_index == count); record_index++)
                {
                    if (handle_equals(records[record_index].window.handle, state->window.handle))
                    {
                        _queue_drop(state->self, records[record_index], record_stamp);
                    }
                }
                for (; place_index < place_count && (places[place_index].event_index <= event_index || event_index == count); place_index++)
                {
                    if (handle_equals(places[place_index].window.handle, state->window.handle))
                    {
                        _queue_drag_place(state->self, places[place_index], record_stamp);
                        // the place is input to this window, and no event of its own says so to an
                        // app that begins a context where its window had input: asked for its frame
                        _ask_between_frames(state, "the group's drag: its place in this window");
                    }
                }
                if (event_index == count)
                {
                    break;
                }
                const application::event_t &event = events[event_index];
                bool from_pad = event.type == application::event_type_t::gamepad_button_down ||
                                event.type == application::event_type_t::gamepad_button_up;
                // A gamepad event carries no window, so it cannot be matched against this
                // context's the way every other one is - whether this context takes a pad is the
                // rule instead, asked of the platform here, between frames (`_takes_gamepad_now`).
                if (from_pad ? !_takes_gamepad_now(state) : !handle_equals(event.window.handle, state->window.handle))
                {
                    continue;
                }
                if (_event_taken(event.type)) // a menu choice an Edit role's, as its keys (`_queue_event`)
                {
                    _queue_event(state->self, event, iteration | ((uint64_t)event_index * 2 + 2));
                }
            }
        }

        void _take_events(context_t context)
        {
            _context_t *state = _context(context);
            if (state)
            {
                _update_hook(state);
            }
        }

        void _input_init(_context_t *state)
        {
            list_init(&state->events, state->allocator, 32);
            list_init(&state->event_text, state->allocator, 256);
            list_init(&state->layers, state->allocator, 8);
            state->interaction.cursor = application::cursor_t::arrow;
            state->hooked = application::_add_hook(_update_hook, state);
            application::_drop_taker(state->window, true); // a drag from another application over this window is read and gathered for this context to resolve
        }

        void _input_free(_context_t *state)
        {
            if (state->share)
            {
                // **A window going away under a drag**: the member that began it
                // ends it - nothing is left to tell, or to hold it - with any end left for it to
                // tell; one the drag's release is published in lets the drop go with nothing taking
                // it; and one it is merely over is a drag over nothing, which `application` hears
                // here - the window leaving the set the drag may cross, whether or not it is
                // destroyed too: a window open with no member on it is none of the drag's, or a
                // release over it would be written to nobody and the drag held for ever. The ended
                // drags it reads are given back, the last reader freeing.
                _group_drag_t *drag = _drag_record(state);
                if (drag->member == state->member)
                {
                    _drag_stop(state, 0, 0);
                }
                else if (_drag_held_elsewhere(state))
                {
                    // let go over this window: published here, or its release still in the queue
                    bool deciding = state->interaction.drag.drop_pending;
                    for (uint32_t index = 0; index < state->events.length && !deciding; index++)
                    {
                        const _queued_event_t *queued = &state->events.data[index];
                        deciding = queued->place_kind == 1 + (uint32_t)application::_drag_place_kind_t::release && queued->place_session == drag->session;
                    }
                    if (deciding)
                    {
                        _drag_stop(state, 0, 0, true);
                    }
                }
                _drag_forget(state, true);
                application::_drag_window_gone(state->window);
            }
            application::_drop_taker(state->window, false);
            if (state->hooked)
            {
                application::_remove_hook(state);
                state->hooked = false;
            }
            if (handle_is_valid(state->window.handle))
            {
                if (state->interaction.relative)
                {
                    application::set_mouse_relative(state->window, false);
                    application::show_cursor(true);
                }
                if (state->interaction.text_input_id)
                {
                    application::stop_text_input(state->window);
                }
            }
            list_free(&state->events);
            list_free(&state->event_text);
            list_free(&state->layers);
            list_free(&state->window_hit.order);
            list_free(&state->window_hit.closed);
            list_free(&state->window_hit.stack);
        }

        void _set_time(context_t context, float64_t seconds)
        {
            _context_t *state = _context(context);
            if (state)
            {
                state->time = seconds;
                state->time_overridden = true;
            }
        }

        // ---- input for a context with no window -----------------------------------------------------------

        // **A validity function for each enum** a record carries: a `switch` over every enumerator with no `default`, so
        // `-Wswitch` names the next one added - never a comparison with the last, and no count enumerator.
        // A key that is an enumerator.
        static bool _key_valid(application::key_t value)
        {
            switch (value)
            {
            case application::key_t::none:
            case application::key_t::a:
            case application::key_t::b:
            case application::key_t::c:
            case application::key_t::d:
            case application::key_t::e:
            case application::key_t::f:
            case application::key_t::g:
            case application::key_t::h:
            case application::key_t::i:
            case application::key_t::j:
            case application::key_t::k:
            case application::key_t::l:
            case application::key_t::m:
            case application::key_t::n:
            case application::key_t::o:
            case application::key_t::p:
            case application::key_t::q:
            case application::key_t::r:
            case application::key_t::s:
            case application::key_t::t:
            case application::key_t::u:
            case application::key_t::v:
            case application::key_t::w:
            case application::key_t::x:
            case application::key_t::y:
            case application::key_t::z:
            case application::key_t::digit_1:
            case application::key_t::digit_2:
            case application::key_t::digit_3:
            case application::key_t::digit_4:
            case application::key_t::digit_5:
            case application::key_t::digit_6:
            case application::key_t::digit_7:
            case application::key_t::digit_8:
            case application::key_t::digit_9:
            case application::key_t::digit_0:
            case application::key_t::enter:
            case application::key_t::escape:
            case application::key_t::backspace:
            case application::key_t::tab:
            case application::key_t::space:
            case application::key_t::minus:
            case application::key_t::equals:
            case application::key_t::left_bracket:
            case application::key_t::right_bracket:
            case application::key_t::backslash:
            case application::key_t::semicolon:
            case application::key_t::apostrophe:
            case application::key_t::grave:
            case application::key_t::comma:
            case application::key_t::period:
            case application::key_t::slash:
            case application::key_t::caps_lock:
            case application::key_t::f1:
            case application::key_t::f2:
            case application::key_t::f3:
            case application::key_t::f4:
            case application::key_t::f5:
            case application::key_t::f6:
            case application::key_t::f7:
            case application::key_t::f8:
            case application::key_t::f9:
            case application::key_t::f10:
            case application::key_t::f11:
            case application::key_t::f12:
            case application::key_t::print_screen:
            case application::key_t::scroll_lock:
            case application::key_t::pause:
            case application::key_t::insert:
            case application::key_t::home:
            case application::key_t::page_up:
            case application::key_t::delete_key:
            case application::key_t::end:
            case application::key_t::page_down:
            case application::key_t::right:
            case application::key_t::left:
            case application::key_t::down:
            case application::key_t::up:
            case application::key_t::num_lock:
            case application::key_t::keypad_divide:
            case application::key_t::keypad_multiply:
            case application::key_t::keypad_minus:
            case application::key_t::keypad_plus:
            case application::key_t::keypad_enter:
            case application::key_t::keypad_1:
            case application::key_t::keypad_2:
            case application::key_t::keypad_3:
            case application::key_t::keypad_4:
            case application::key_t::keypad_5:
            case application::key_t::keypad_6:
            case application::key_t::keypad_7:
            case application::key_t::keypad_8:
            case application::key_t::keypad_9:
            case application::key_t::keypad_0:
            case application::key_t::keypad_period:
            case application::key_t::left_control:
            case application::key_t::left_shift:
            case application::key_t::left_alt:
            case application::key_t::left_super:
            case application::key_t::right_control:
            case application::key_t::right_shift:
            case application::key_t::right_alt:
            case application::key_t::right_super:
                return true;
            }
            return false; // a value no enumerator is: a record never trusted more than SDL's
        }

        // A button that is an enumerator.
        static bool _button_valid(application::mouse_button_t value)
        {
            switch (value)
            {
            case application::mouse_button_t::none:
            case application::mouse_button_t::left:
            case application::mouse_button_t::middle:
            case application::mouse_button_t::right:
            case application::mouse_button_t::x1:
            case application::mouse_button_t::x2:
                return true;
            }
            return false; // a value no enumerator is: a record never trusted more than SDL's
        }

        // A wheel's source that is an enumerator.
        static bool _wheel_source_valid(application::wheel_source_t value)
        {
            switch (value)
            {
            case application::wheel_source_t::unknown:
            case application::wheel_source_t::notched:
            case application::wheel_source_t::continuous:
                return true;
            }
            return false; // a value no enumerator is: a record never trusted more than SDL's
        }

        // A wheel's phase that is an enumerator.
        static bool _wheel_phase_valid(application::wheel_phase_t value)
        {
            switch (value)
            {
            case application::wheel_phase_t::unknown:
            case application::wheel_phase_t::fingers:
            case application::wheel_phase_t::glide:
                return true;
            }
            return false; // a value no enumerator is: a record never trusted more than SDL's
        }

        // A pad's button that is an enumerator.
        static bool _gamepad_button_valid(application::gamepad_button_t value)
        {
            switch (value)
            {
            case application::gamepad_button_t::none:
            case application::gamepad_button_t::south:
            case application::gamepad_button_t::east:
            case application::gamepad_button_t::west:
            case application::gamepad_button_t::north:
            case application::gamepad_button_t::back:
            case application::gamepad_button_t::guide:
            case application::gamepad_button_t::start:
            case application::gamepad_button_t::left_stick:
            case application::gamepad_button_t::right_stick:
            case application::gamepad_button_t::left_shoulder:
            case application::gamepad_button_t::right_shoulder:
            case application::gamepad_button_t::dpad_up:
            case application::gamepad_button_t::dpad_down:
            case application::gamepad_button_t::dpad_left:
            case application::gamepad_button_t::dpad_right:
            case application::gamepad_button_t::misc:
            case application::gamepad_button_t::left_paddle_1:
            case application::gamepad_button_t::left_paddle_2:
            case application::gamepad_button_t::right_paddle_1:
            case application::gamepad_button_t::right_paddle_2:
            case application::gamepad_button_t::touchpad:
                return true;
            }
            return false; // a value no enumerator is: a record never trusted more than SDL's
        }

        static bool _queue_refused(const char *why)
        {
            set_error("ui: queue_event: %s: the record is not queued", why);
            return false;
        }

        static bool _finite(float32_t value) { return isfinite(value) != 0; }

        constexpr uint32_t _MODIFIER_KNOWN = application::MODIFIER_SHIFT | application::MODIFIER_CONTROL | application::MODIFIER_ALT | application::MODIFIER_SUPER;

        bool queue_event(context_t context, const application::event_t &event)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                return _queue_refused("not a context");
            }
            if (handle_is_valid(state->window.handle))
            {
                return _queue_refused("a context with a window takes its events from application alone");
            }
            if (!_event_taken(event.type))
            {
                return _queue_refused("a record of a kind a context does not take (a drop's, a window's, the system's, a finger's)");
            }
            if ((event.modifiers & ~_MODIFIER_KNOWN) != 0)
            {
                return _queue_refused("a modifier that is none");
            }
            using application::event_type_t;
            event_type_t type = event.type;
            bool key = type == event_type_t::key_down || type == event_type_t::key_up;
            bool text = type == event_type_t::text_input || type == event_type_t::text_editing;
            bool mouse = type == event_type_t::mouse_move || type == event_type_t::mouse_down || type == event_type_t::mouse_up || type == event_type_t::mouse_wheel;
            bool pad = type == event_type_t::gamepad_button_down || type == event_type_t::gamepad_button_up;
            bool pinch = type == event_type_t::pinch_begin || type == event_type_t::pinch_update || type == event_type_t::pinch_end;
            if (key && (!_key_valid(event.key) || !_key_valid(event.chord_key)))
            {
                return _queue_refused("a key that is no enumerator");
            }
            if (text)
            {
                if (!event.text)
                {
                    return _queue_refused("a text record with no text");
                }
                uint32_t length = 0; // read to the bound and no further: a text past it is never walked to its end
                while (length <= MAXIMUM_EVENT_TEXT_BYTES && event.text[length])
                {
                    length++;
                }
                if (length > MAXIMUM_EVENT_TEXT_BYTES)
                {
                    return _queue_refused("a text past MAXIMUM_EVENT_TEXT_BYTES");
                }
            }
            if (mouse && (!_finite(event.x) || !_finite(event.y) || !_finite(event.delta_x) || !_finite(event.delta_y) || !_finite(event.wheel_points_x) || !_finite(event.wheel_points_y)))
            {
                return _queue_refused("a position or a delta that is not finite");
            }
            if (mouse && (!_button_valid(event.button) || !_wheel_source_valid(event.wheel_source) || !_wheel_phase_valid(event.wheel_phase)))
            {
                return _queue_refused("a button, a wheel's source or its phase that is no enumerator");
            }
            if (pad && !_gamepad_button_valid(event.gamepad_button))
            {
                return _queue_refused("a pad's button that is no enumerator");
            }
            if (pinch && (!_finite(event.pinch_scale) || (type == event_type_t::pinch_update && !(event.pinch_scale > 0.0f))))
            {
                return _queue_refused("a pinch's scale that is not finite, or not above 0");
            }
            chord_t chord = {};
            if (type == event_type_t::menu_chosen && !_menu_role_chord(event.menu_role, &chord)) // none, an app menu's place, or no enumerator: the app's
            {
                return _queue_refused("a menu's choice whose role is no Edit role");
            }
            if (!isfinite(event.time))
            {
                return _queue_refused("a time that is not finite");
            }
            application::event_t taken = event;
            taken.window = {}; // the context has none
            // A record made with no time is stamped as it comes, as application stamps one pushed with none: a tap is
            // measured by its events' times, and records all at 0 would be a tap however slowly they came.
            if (taken.time == 0.0)
            {
                taken.time = now();
            }
            uint32_t before = state->events.length;
            _queue_event(context, taken, 0);
            return state->events.length > before;
        }

        bool set_time(context_t context, float64_t seconds)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: set_time: not a context");
                return false;
            }
            if (handle_is_valid(state->window.handle))
            {
                set_error("ui: set_time: a context with a window keeps application's clock");
                return false;
            }
            if (!isfinite(seconds) || (state->time_overridden && seconds < state->time))
            {
                set_error("ui: set_time: %f is not a time on from the clock's %f: the clock keeps its value", seconds, state->time);
                return false;
            }
            _set_time(context, seconds);
            return true;
        }

        // ---- hit testing -------------------------------------------------------------------

        struct _hit_t
        {
            uint32_t element; // the interactive element under the point, 0 = none
            uint64_t id;
            uint32_t deepest;      // the innermost element of any kind under it: where the wheel starts
            uint32_t track;        // a scrollbar track under it, 0 = none
            uint32_t track_parent; // the scroll container the track belongs to
            uint32_t layer;        // its entry in the frame's root_layers
            vector2_t local;       // the point in the hit element's own space
            bool inside_layer;     // the point was inside a floating layer's own rectangle
            bool blocked;          // a modal stopped the walk: nothing beneath it is reachable
            bool window_drag;      // the point is a `window_drag` strip's, and nothing drawn over the strip takes a press there (titlebar_drag_at)
        };

        static bool _point_in(rectangle_t rectangle, vector2_t point)
        {
            return point.x >= rectangle.x && point.y >= rectangle.y && point.x < rectangle.x + rectangle.width && point.y < rectangle.y + rectangle.height;
        }

        // An item's hit polygon (item_options_t::hit_polygon) at `point`: its
        // points the item's own from its rectangle's corner, scaled to the walk's pixels at the
        // element's scale as an outset is - even-odd, so a concave polygon is held.
        static bool _point_in_polygon(const vector2_t *points, uint32_t count, rectangle_t rectangle, float32_t scale, vector2_t point)
        {
            float32_t x = point.x - rectangle.x;
            float32_t y = point.y - rectangle.y;
            bool inside = false;
            for (uint32_t index = 0, previous = count - 1; index < count; previous = index++)
            {
                float32_t x_a = points[index].x * scale;
                float32_t y_a = points[index].y * scale;
                float32_t x_b = points[previous].x * scale;
                float32_t y_b = points[previous].y * scale;
                if ((y_a > y) != (y_b > y) && x < (x_b - x_a) * (y - y_a) / (y_b - y_a) + x_a)
                {
                    inside = !inside;
                }
            }
            return inside;
        }

        // Is `element` inside `ancestor`'s subtree (or the ancestor itself)? Half of what decides
        // a press on a scrollbar track against what is under it; the other half is the order the
        // two were declared in.
        bool _is_within(const _frame_t *frame, uint32_t element, uint32_t ancestor)
        {
            for (uint32_t node = element; node; node = frame->elements[node].parent)
            {
                if (node == ancestor)
                {
                    return true;
                }
                if (frame->elements[node].root == node)
                {
                    return false; // a root of its own: the chain leaves this tree here
                }
            }
            return false;
        }

        // One layer's tree, in its own painter's order: the last element whose rectangle,
        // intersected with its clip and inverse-transformed at every transform root, contains
        // the point. A clip that excludes the point excludes the whole subtree, since a child's
        // clip is always inside its parent's.
        static void _hit_root(const _frame_t *frame, uint32_t layer_index, vector2_t point, _hit_t *hit, list_t<_hit_frame_t> *stack_storage)
        {
            uint32_t position = frame->root_walks[layer_index];
            uint32_t end = frame->root_walks[layer_index + 1];
            uint32_t root = frame->root_layers[layer_index].element;
            list_t<_hit_frame_t> &stack = *stack_storage; // the resolve's: a frame with a thousand motion events re-hit-tests a thousand times
            list_clear(&stack);
            vector2_t local = point;
            uint32_t skip_depth = 0;
            // Where in this walk each of them was found, which is the only thing that can say
            // which of them is drawn over the other. See the rules below.
            uint32_t element_position = 0, track_position = 0;
            uint32_t claim = 0, claim_parent = 0, claim_position = 0; // the last item whose outset holds the point (item_options_t::hit_outset)
            vector2_t claim_local = {};
            uint32_t strip = 0, strip_position = 0; // the last `window_drag` box holding it
            for (; position < end; position++)
            {
                uint32_t index = frame->preorder[position];
                const _element_t *element = &frame->elements[index];
                uint32_t depth = element->depth;
                if (skip_depth && depth >= skip_depth)
                {
                    continue;
                }
                skip_depth = 0;
                bool popped = false;
                while (stack.length && list_last(&stack)->depth >= depth)
                {
                    list_pop(&stack);
                    popped = true;
                }
                if (popped || position == frame->root_walks[layer_index])
                {
                    local = stack.length ? shapes::transform_point(list_last(&stack)->inverse, point) : point;
                }
                // A `no_hit` box is passed with its whole subtree, as a hidden one is: never deepest, never hit.
                if (element->hidden || (element->flags & ELEMENT_NO_HIT) || !_point_in(element->clip, local))
                {
                    skip_depth = depth + 1;
                    continue;
                }
                bool contains = _point_in(element->rectangle, local);
                if (contains)
                {
                    hit->deepest = index;
                }
                if (contains && index == root && layer_index)
                {
                    hit->inside_layer = true;
                }
                if (element->item)
                {
                    const _item_record_t *record = &frame->items[element->item];
                    // the item's own hit: its rectangle, and its polygon where it has one - what lies
                    // under the point (`deepest`) stays the rectangle's
                    bool taken = contains && (!record->options.hit_polygon ||
                                              _point_in_polygon(record->options.hit_polygon, record->options.hit_polygon_count, element->rectangle, element->scale, local));
                    if (taken && record->id && !record->disabled)
                    {
                        hit->element = index;
                        hit->id = record->id;
                        hit->layer = layer_index;
                        hit->local = local;
                        element_position = position;
                    }
                    vector2_t outset = record->options.hit_outset;
                    if (record->id && !record->disabled && (outset.x > 0.0f || outset.y > 0.0f))
                    {
                        // The outset is the item's own points and the walk is pixels: at its
                        // element's scale, a zoom's included.
                        float32_t horizontal = outset.x * element->scale, vertical = outset.y * element->scale;
                        rectangle_t zone = {element->rectangle.x - horizontal, element->rectangle.y - vertical,
                                            element->rectangle.width + 2.0f * horizontal, element->rectangle.height + 2.0f * vertical};
                        if (_point_in(zone, local))
                        {
                            claim = index;
                            claim_parent = element->parent;
                            claim_position = position;
                            claim_local = local;
                        }
                    }
                }
                if (contains && (element->flags & (ELEMENT_TRACK_X | ELEMENT_TRACK_Y)))
                {
                    hit->track = index;
                    hit->track_parent = element->parent;
                    hit->layer = layer_index;
                    track_position = position;
                }
                if (contains && element->box && frame->boxes[element->box].window_drag)
                {
                    strip = index;
                    strip_position = position;
                }
                if ((element->flags & ELEMENT_TRANSFORM_ROOT) && element->box && frame->boxes[element->box].transform)
                {
                    shapes::transform_t affine = shapes::transform_multiply(_box_affine(*frame->boxes[element->box].transform, element->scale), // the root's own scale, as its emission's
                                                                            shapes::transform_translate({element->rectangle.x, element->rectangle.y}));
                    shapes::transform_t parent = stack.length ? _affine_invert(list_last(&stack)->inverse) : shapes::transform_identity();
                    affine = shapes::transform_multiply(affine, parent);
                    list_push_reserved(&stack) = {depth, _affine_invert(affine)}; // the resolve had room for every transform root
                    local = shapes::transform_point(list_last(&stack)->inverse, point);
                }
            }
            // **A track is drawn over its container's whole subtree**, so it takes the press from
            // everything that subtree holds and from everything the container itself sits in - and
            // loses only to something drawn over it, which is something declared *after* the
            // container from outside it. The tracks are declared as the container's **first**
            // children (the solver places them over the far edges afterwards), so painter's order
            // alone would hand the press to the content beneath them: the two questions together
            // are exactly the rule, and neither is it on its own.
            //
            // It was `_is_within` alone, which asks only about the container's descendants - and
            // an **ancestor** item is neither a descendant nor something drawn over it. The grid
            // is one item over its panes, so every press on one of its scrollbars was read as a
            // press on the cell behind it: the thumb could not be grabbed at all and the sheet
            // selected instead. An item declared before the container is on
            // the same footing - it is under the track too - which the position test says without
            // a second rule.
            if (hit->track && hit->element && element_position > track_position &&
                !_is_within(frame, hit->element, hit->track_parent))
            {
                hit->track = 0;
            }
            // **An outset is the track's rule with the item's parent as the container**
            // (item_options_t::hit_outset): the item lies over everything its parent
            // holds, declared before it or after - the regions either side of a divider, their
            // items, their tracks - and loses only to what is drawn over the parent from outside
            // it, declared after the item and not inside the parent. Of two outsets that hold the
            // point the last declared took it above.
            bool claimed = false;
            if (claim)
            {
                bool element_over = hit->element && element_position > claim_position && !_is_within(frame, hit->element, claim_parent);
                bool track_over = hit->track && track_position > claim_position && !_is_within(frame, hit->track, claim_parent);
                if (!element_over && !track_over)
                {
                    hit->element = claim;
                    hit->id = frame->items[frame->elements[claim].item].id;
                    hit->layer = layer_index;
                    hit->local = claim_local;
                    hit->track = 0;
                    claimed = true;
                }
            }
            // **A point of a strip is the window's unless something drawn over the strip takes a
            // press there** (box_t::window_drag, titlebar_drag_at): an item inside the strip or
            // declared after it, a track drawn over it - declared after it, or over a container the
            // strip is inside - an outset that claims the point over a parent the strip is in. An
            // item *under* the strip takes nothing there: an ancestor - a container item round a
            // titlebar contains every point of it - or one declared before it that it covers. A
            // box takes no press anywhere, so one laid over a strip leaves it the window's; and a
            // layer over the strip is another walk, which `_hit_test` answers before this one.
            if (strip)
            {
                bool over = hit->track && (track_position > strip_position || _is_within(frame, strip, hit->track_parent));
                if (hit->element && claimed)
                {
                    over = over || claim_position > strip_position || _is_within(frame, strip, claim_parent);
                }
                else if (hit->element)
                {
                    over = over || element_position > strip_position;
                }
                hit->window_drag = !over;
            }
        }

        // The pointer in one element's own space, for an element the hit test did not land on:
        // the transform roots on its ancestry composed exactly as _hit_root composes them on
        // the way down, and the walk stops at the element's own root because that is where
        // _hit_root starts. What a control that keeps the pointer past its own edge - a text
        // selection dragged out of its field, a slider dragged off the end of its track -
        // reads for the rest of the gesture.
        constexpr uint32_t MAXIMUM_LOCAL_TRANSFORMS = 16;

        static vector2_t _element_local(const _frame_t *frame, uint32_t element_index, vector2_t point)
        {
            uint32_t roots[MAXIMUM_LOCAL_TRANSFORMS];
            uint32_t count = 0;
            for (uint32_t node = frame->elements[element_index].parent; node; node = frame->elements[node].parent)
            {
                const _element_t *element = &frame->elements[node];
                if ((element->flags & ELEMENT_TRANSFORM_ROOT) && element->box && frame->boxes[element->box].transform && count < MAXIMUM_LOCAL_TRANSFORMS)
                {
                    roots[count++] = node;
                }
                if (frame->elements[node].root == node)
                {
                    break;
                }
            }
            if (!count)
            {
                return point;
            }
            shapes::transform_t inverse = shapes::transform_identity();
            for (uint32_t position = count; position > 0; position--) // outermost first, as the walk meets them
            {
                const _element_t *root = &frame->elements[roots[position - 1]];
                shapes::transform_t affine = shapes::transform_multiply(_box_affine(*frame->boxes[root->box].transform, root->scale),
                                                                        shapes::transform_translate({root->rectangle.x, root->rectangle.y}));
                affine = shapes::transform_multiply(affine, _affine_invert(inverse));
                inverse = _affine_invert(affine);
            }
            return shapes::transform_point(inverse, point);
        }

        // A layer the input reaches this resolve: not dismissed during it, and not leaving.
        // What the hit test walks, and what a modal holds the keys back with.
        static bool _layer_in_reach(const bool *closed, const _root_layer_t *layer, uint32_t layer_index) { return !closed[layer_index] && !layer->inert; }

        // The layers from the top down. A tooltip and an overlay are never hit; a layer whose
        // own rectangle covers the point swallows what is beneath it; a modal swallows
        // everything, inside its rectangle or not.
        static _hit_t _hit_test(const _frame_t *frame, const uint32_t *order, const bool *closed, vector2_t point, list_t<_hit_frame_t> *stack, uint32_t layer_count)
        {
            _hit_t hit = {};
            for (uint32_t position = layer_count; position > 0; position--)
            {
                uint32_t layer_index = order[position - 1];
                const _root_layer_t *layer = &frame->root_layers[layer_index];
                if (!_layer_in_reach(closed, layer, layer_index) || (layer_index && !_layer_is_hit_testable(layer->kind)))
                {
                    continue;
                }
                _hit_t attempt = {};
                _hit_root(frame, layer_index, point, &attempt, stack);
                if (attempt.element || attempt.track)
                {
                    return attempt;
                }
                if (attempt.inside_layer || (layer_index && _layer_blocks_beneath(layer->kind)))
                {
                    hit.layer = layer_index;
                    hit.deepest = attempt.deepest;
                    hit.inside_layer = attempt.inside_layer;
                    hit.blocked = !attempt.inside_layer;
                    hit.window_drag = attempt.window_drag; // a strip of the layer's own, if it has one: what is beneath it is out of reach
                    return hit;
                }
                if (!layer_index)
                {
                    hit.deepest = attempt.deepest; // the frame's own tree: the walk's last stop
                    hit.window_drag = attempt.window_drag;
                }
            }
            return hit;
        }

        // **The layers a hit test walks, and which are out of it**: one definition for the
        // resolve and for the window's own hit test (titlebar_drag_at). The roots in their layer
        // numbers' order (_layers_order), and every root whose layer has gone or is leaving
        // marked out - a layer closes with everything opened from inside it, so what is closed
        // is what is no longer in the table, and a leaving one is hit by nothing for the length
        // of its exit. `closed` is also marked again by the resolve after a dismissal.
        static void _hit_closed(_context_t *state, const _frame_t *frame, bool *closed)
        {
            for (uint32_t mark = 1; mark < frame->root_layer_count; mark++)
            {
                uint64_t id = frame->root_layers[mark].layer;
                // A leaving layer counts as closed here, which is what puts every rule of the
                // dismissal into effect at once: the hit test walks past it, focus inside it is
                // given up, and it blocks nothing. It goes on being *drawn* - that is the whole
                // of what a layer on its way out still does.
                if (id && !_layer(state, id))
                {
                    closed[mark] = true;
                }
            }
        }

        static void _hit_layers(_context_t *state, const _frame_t *frame, uint32_t *order, bool *closed)
        {
            memset(closed, 0, frame->root_layer_count * sizeof(bool));
            _hit_closed(state, frame, closed);
            for (uint32_t root_index = 0; root_index < frame->root_layer_count; root_index++)
            {
                order[root_index] = root_index; // the layer numbers are a permutation of the roots (_layers_order): this is it until they say otherwise
            }
            for (uint32_t root_index = 0; root_index < frame->root_layer_count; root_index++)
            {
                uint32_t number = frame->root_layers[root_index].layer_number;
                PYCO_ASSERT(number < frame->root_layer_count);
                order[number] = root_index;
            }
        }

        // Does this point in window points lie on a strip declared with `box_t::window_drag`,
        // with nothing drawn over the strip taking a press there? **The core's own hit test
        // answers**, of the frame the next resolve reads (`_last_ended`, which outside a frame
        // is the frame that just ended): so the OS is asked about a press with the very walk the
        // resolve will take that press by, and the window's hit test and the core's cannot say
        // two things of one point. A popup over the strip, its rows and its padding, a popup on
        // its way in, a modal's dimmed page, the inspector's panel, a divider's outset: each is
        // over the strip because the walk says so, with no list of rectangles kept beside it.
        bool titlebar_drag_at(context_t handle, float32_t x, float32_t y)
        {
            _context_t *state = _context(handle);
            if (!state)
            {
                return false;
            }
            // A window drag can only BEGIN at the press. SDL's macOS backend re-runs the hit
            // test on every mouse-dragged event, so a gesture that began on a control - a tab
            // being pulled out of its bar, a divider - would be handed to the OS the moment the
            // held pointer crossed a bar's empty space, and the app would never see the rest of
            // its own drag (the events are dropped over draggable regions). The answer given
            // while the button goes down is therefore latched for as long as it stays down, in
            // both directions. The button is read from the OS and not from this frame's
            // resolve: the hit test runs inside poll(), before the queued events are delivered.
            bool held = application::mouse_button_held(application::mouse_button_t::left);
            if (held && state->drag_press_latched)
            {
                return state->drag_press_answer;
            }
            bool draggable = false;
            const _frame_t *frame = _last_ended(state);
            if (frame && frame->root_layer_count)
            {
                _window_hit_t *scratch = &state->window_hit;
                if (!scratch->order.data)
                {
                    list_init(&scratch->order, state->allocator, frame->root_layer_count);
                    list_init(&scratch->closed, state->allocator, frame->root_layer_count);
                    list_init(&scratch->stack, state->allocator, 8);
                }
                if (!list_resize(&scratch->order, frame->root_layer_count) || !list_resize(&scratch->closed, frame->root_layer_count))
                {
                    // **The walk's room refused**: no walk, said - the point is not the window's to drag, so
                    // the press goes to the app as any press over a control does, never to a walk over short arrays.
                    set_error("ui: the room for the window drag's walk over %u layers was refused: the press is the app's", frame->root_layer_count);
                }
                else
                {
                    _hit_layers(state, frame, scratch->order.data, scratch->closed.data);
                    float32_t factor = frame->scale > 0.0f ? frame->scale : 1.0f; // the walk is in pixels, and x and y are the window's points as an event's are, a zoom anywhere or not
                    _hit_t hit = _hit_test(frame, scratch->order.data, scratch->closed.data, {x * factor, y * factor}, &scratch->stack, frame->root_layer_count);
                    draggable = hit.window_drag;
                }
            }
            state->drag_press_latched = held;
            state->drag_press_answer = draggable;
            return draggable;
        }

        static bool _inside_layer(const _frame_t *frame, uint32_t layer_index, vector2_t point)
        {
            uint32_t root = frame->root_layers[layer_index].element;
            const _element_t *element = &frame->elements[root];
            return !element->hidden && _point_in(element->rectangle, point) && _point_in(element->clip, point);
        }

        // ---- the resolve ---------------------------------------------------------------------

        struct _key_press_t
        {
            application::key_t key;
            uint32_t modifiers;
            bool repeat;
            bool pad; // the pad's: south as Enter, east as Escape, a direction as its arrow. What the keyboard's Enter and Space yield to a field that types, the pad's south does not
        };

        struct _routed_key_t
        {
            uint64_t id;
            key_event_t event;
        };

        struct _resolve_t
        {
            _context_t *state;
            _builder_t *builder;
            const _frame_t *previous;
            allocator_t *allocator;
            float64_t time;
            float32_t scale;
            uint32_t *order;      // the layers by layer_number, ascending
            bool *closed;         // a layer dismissed during this resolve
            _hit_t hit;           // under the pointer as it stands
            vector2_t motion;     // the frame's pointer motion so far
            vector2_t drag_delta; // of it, while a drag ran
            list_t<_routed_key_t> routed;
            list_t<_hit_frame_t> hit_stack; // the hit test's transform stack, reused by every re-hit of the frame
            // **A frame's declarations answer one drag**: the one they were made in view
            // of (`_frame_t::drag_seen`), or - made with none in flight - the first that begins in
            // this resolve. A target that takes a drag only for what is in it declared a verdict
            // about the drag it read, and an item has one `drop` to report in. So a second drag
            // inside one resolve - begun after the one the declarations saw was let go, or after
            // one that began and ended in the same events, which a hitch batches - reaches no
            // target this frame, lands on nothing if it is let go in it, and is an ordinary drag
            // from the next frame, whose declarations saw it.
            uint64_t drag_answered;
            uint64_t stamp;    // the event being resolved stands here among the group's input (`_queued_event_t::stamp`); outside the events, what the resolve does now
            bool began_unheld; // a payload no gesture of this context holds was in flight under it when the resolve began: the frame's presses and keys are the drag's, whether or not one of them ended it
            // A drag from another application was over the window at some point of this resolve:
            // the pointer was the OS's, so the context wants the mouse - from the frame whose
            // events hold its begin through the frame that reports its drop. **Its keys are
            // nobody's**: no key of this context puts such a drag down or cancels it, so what
            // `began_unheld` says of the keyboard and the pad it does not.
            bool external_seen;
        };

        // **The hand, written**: the group's, by the input that
        // said so, wherever it stands among the group's input - a word of an earlier stamp than
        // the one the hand holds changes nothing, which is what keeps the last event's word the
        // hand's whichever member's resolve runs last.
        // **The hand moved a carried drag between windows**: the window
        // the place leaves reads it in its next frame, so it is asked - on a cursor that member's
        // window alone, at the pointer the window that has the pointer in it. The window it comes to
        // is the writer's own, whose frame is open: a cursor is the writer's by the word, and the
        // pointer is in the window whose motion or press wrote the word, being in one at a time.
        static void _hand_ask(const _context_t *state, bool was_on_focus, uint32_t was_member)
        {
            _context_t *members[MAXIMUM_CONTEXTS];
            uint32_t count = _group_members(state->share, members, MAXIMUM_CONTEXTS);
            for (uint32_t index = 0; index < count; index++)
            {
                _context_t *other = members[index];
                if (other == state)
                {
                    continue;
                }
                if (was_on_focus ? other->member == was_member : other->interaction.pointer_inside)
                {
                    _ask_between_frames(other, "the group's hand: moved between windows");
                }
            }
        }

        static void _hand(_resolve_t *resolve, bool on_focus)
        {
            _context_t *state = resolve->state;
            _share_t *share = state->share;
            if (resolve->stamp >= share->hand_stamp)
            {
                bool was_on_focus = share->hand_on_focus;
                uint32_t was_member = share->hand_member;
                share->hand_on_focus = on_focus;
                share->hand_stamp = resolve->stamp;
                share->hand_member = state->member;
                if (_drag_carried(state) && (on_focus != was_on_focus || (on_focus && was_member != state->member)))
                {
                    _hand_ask(state, was_on_focus, was_member);
                }
            }
        }

        // ... and asleep: lost at the input stamped so, woken by input stamped after it, in any
        // window of the group.
        static void _drag_wake(_resolve_t *resolve)
        {
            _group_drag_t *drag = _drag_record(resolve->state);
            if (drag->asleep && resolve->stamp > drag->asleep_stamp)
            {
                // The clocks run again in every window: one whose dwell stood asks nothing while
                // it sleeps, and is asked here. (A sleep asks nobody: a window with a clock running
                // had asked for its time, and finds it standing then.)
                drag->asleep = false;
                _group_ask(resolve->state, "the group's drag: woken in another window");
            }
        }

        // **A point of this context's window, in its pixels**: the one door every
        // event's position, an OS drag's and the place of a drag of the group's come into the pointer
        // by - the window's points times the context's scale. Whether that scale is the window's own
        // pixel density is a question this answers nothing to and is left open: a
        // context made at another scale than its window's density lays its frame out over that
        // window's pixels by its own scale, so its points are not the window's. The mend is this and
        // its reverse. A zoom changes nothing here: the pointer is the window's
        // pixels, and each door turns them into the points of the scope it is asked in.
        static vector2_t _window_pixels(const _context_t *state, float32_t x, float32_t y)
        {
            float32_t scale = state->scale > 0.0f ? state->scale : 1.0f;
            return {x * scale, y * scale};
        }

        static item_t *_result(_resolve_t *resolve, uint64_t id)
        {
            uint32_t index = _id_set_find(&resolve->state->resolved.by_id, id);
            return index ? &resolve->state->resolved.items[index - 1] : nullptr;
        }

        static const _item_record_t *_record_of(_resolve_t *resolve, uint64_t id)
        {
            uint32_t element = id ? _id_set_find(&resolve->previous->ids, id) : 0;
            return element ? _frame_item(resolve->previous, element) : nullptr;
        }

        static uint32_t _accepted_buttons(const _item_record_t *record)
        {
            return record->options.buttons ? record->options.buttons : POINTER_BUTTON_LEFT;
        }

        // The buttons whose press may become the item's gesture (item_options_t::drag_buttons):
        // the left alone where it says nothing.
        static uint32_t _drag_buttons(const _item_record_t *record)
        {
            return record->options.drag_buttons ? record->options.drag_buttons : POINTER_BUTTON_LEFT;
        }

        // **The pointer's gesture is over**: everything a held button holds, let go - the active
        // item, the thumb, the travel, the relative pointer, the edge a gesture was scrolling by.
        // One definition, read off the state alone, for the two things that end a gesture: the
        // resolve, on every path below, and a pick-up at `end`, where a press still held when a
        // carry begins is over. Nothing of a session: whoever ends a gesture
        // says what becomes of the payload it held.
        static void _gesture_over(_context_t *state)
        {
            _interaction_t *interaction = &state->interaction;
            if (interaction->relative && handle_is_valid(state->window.handle))
            {
                application::set_mouse_relative(state->window, false);
                application::set_mouse_position(state->window, interaction->relative_restore);
                application::show_cursor(true);
            }
            interaction->relative = false;
            interaction->active = 0;
            interaction->active_button = 0;
            interaction->dragging = false;
            interaction->drag_pending = false;
            interaction->drag_id = 0;
            interaction->drag_source = 0;
            interaction->held_session = 0;
            interaction->track_id = 0;
            interaction->gesture_scroll[0] = {}; // the edge a gesture was scrolling by goes with the gesture
            interaction->gesture_scroll[1] = {};
        }

        // **The pointer's gesture ends here, and nothing else does.** Every ordinary release runs
        // it, as do the element or the track a gesture held going away - so what it clears is the
        // pointer's alone. A pinch, a held pad direction and a held key outlive a button coming up
        // and are forgotten only when the input they came in is lost (`_input_lost`).
        static void _release_gesture(_resolve_t *resolve)
        {
            _context_t *state = resolve->state;
            _gesture_over(state);
            // **Every path that ends the gesture ends the session it holds**: a payload
            // drag still in flight here was ended with nothing taking it - by Escape or by lost
            // input, which told its source just before - and a session left open would be a
            // payload nobody frees. A release has ended it with its outcome before it gets here.
            // **And no other**: a carried session is held by nothing, and the gesture
            // ending beside it - a right button let go, a thumb released - is none of its.
            // **Nor one the OS holds**: a drag from another application runs over a window
            // that has no focus and hears no key, and ends when the OS says it has. So it is the
            // session a gesture of this context holds that ends here (`_drag_held`) - and one
            // that ended under the context, which is over already and only forgotten - never a
            // drag of another member's held there, nor one this context's gesture
            // let go over another window, which that window decides.
            const _group_drag_t *drag = _drag_record(state);
            if (_drag_held(state) || (drag->session && drag->member == state->member && !_drag_owned(state)))
            {
                _drag_stop(state, 0, resolve->drag_answered);
            }
        }

        // What a drag's source is told on the frame the drag ends, however it ended: `drag_ended`,
        // which a release reports for any drag, and what became of it - the operation it was
        // taken with, 0 when nothing took it. Called while the drag is still the context's, before
        // anything stops it. **An item has one result a frame, and it is about the drag the frame
        // is about**: where two drags from one item end inside the same events, the end of the
        // one the declarations answer stands - it is the only one that can have been dropped
        // anywhere, and the target's `dropped` and drag_payload's `operation` are its too - and
        // the other's is reported only where no end has been yet. Otherwise a source read "nothing
        // took it" in the frame a target read its drop.
        //
        // `id` is whose end it is: a payload's is its **session's own source** - which for a
        // held drag is the gesture's item, a source with `drag_target` being refused at
        // declaration, and for a carried one is the only id there is, no gesture carrying it -
        // and a bare gesture's is the id its deltas are reported on.
        static void _report_drag_end(_resolve_t *resolve, uint64_t id, uint32_t operation, bool put_back = false)
        {
            item_t *dragged = _result(resolve, id);
            if (!dragged)
            {
                return;
            }
            bool answered = _drag_owned(resolve->state) && _drag_record(resolve->state)->session == resolve->drag_answered;
            if (dragged->drag_ended && !answered)
            {
                return;
            }
            dragged->drag_ended = true;
            dragged->drop_operation = operation;
            dragged->drag_put_back = put_back; // the walk's own answer, of the event that ended it
        }

        // **A swipe in hand is stopped** - by a press, by lost input, by
        // what it went to going: the one a frame's events carried last (`swipe`), or else, where
        // they carried none, the one in flight before them. The rest of it - its fingers and its
        // glide - is nobody's, as a glide in a native view stops at a click.
        static void _wheel_stop(_interaction_t *interaction, uint64_t swipe)
        {
            uint64_t in_hand = swipe ? swipe : interaction->wheel_latch.gesture;
            if (in_hand)
            {
                interaction->wheel_latch = {in_hand, _wheel_latch_state_t::stopped, 0, false, false};
            }
        }

        // **Input was lost**: the window lost focus, so every release, key_up and gesture end is
        // going to another window, or the queue filled and one may have been among what was
        // dropped. The pointer's gesture ends, and so does everything held on the strength of an
        // event still to come: a pinch, whose id would be routed a phantom gesture every frame for
        // the rest of the process, `wants_mouse` with it; a held pad direction and the stick's
        // latch, which would walk a menu for ever; a held key, which would pan a canvas for ever.
        // A button coming up is neither loss, which is why these are not `_release_gesture`'s:
        // cleared there, a click beside a pinch ended it, every mouse release let a held stick
        // latch again and step a second time, and Space held across two pans was forgotten at the
        // first one's release.
        static void _input_lost(_resolve_t *resolve, uint64_t swipe)
        {
            // A payload drag's end is reported to its source whatever ended it, with nothing taking
            // it; a bare gesture keeps the rule it always had - `held` falls with no `released` -
            // since it has no outcome to report.
            _interaction_t *interaction = &resolve->state->interaction;
            if (_drag_held(resolve->state))
            {
                _report_drag_end(resolve, _drag_source_here(resolve->state), 0);
            }
            _release_gesture(resolve);
            interaction->pinch_id = 0;
            interaction->pinching = false;
            _wheel_stop(interaction, swipe); // a swipe the window may not hear the rest of, and a glide nobody's hands are on
            interaction->pad_direction = application::key_t::none;
            interaction->stick[0] = 0;
            interaction->stick[1] = 0;
            memset(interaction->held_keys, 0, sizeof(interaction->held_keys));
            // **A carried drag is not ended by it**: what is lost ends what is
            // held on the strength of an event still to come, and a carried drag holds nothing -
            // it is where it was when the window comes back. Two things would outlive the loss
            // with it. The modifiers are a held key like any other and stale until the next
            // event that carries them - the badge and `drag_place().operation` would go on saying
            // "copy" after an alt-tab with the key down - so they go with the held keys. And the
            // drag's clocks: the dwell and the edge scroll run on time alone, so they stand until
            // input comes back (`_drag_t::asleep`), or a tab opens and a list scrolls under a
            // thing nobody is looking at.
            interaction->modifiers = 0;
            if (_drag_carried(resolve->state))
            {
                _drag_record(resolve->state)->asleep = true;
                _drag_record(resolve->state)->asleep_stamp = resolve->stamp;
            }
        }

        // One bit per scancode. A key outside the enum's range is simply not held, which is the
        // honest answer for a scancode this build has no name for.
        static bool _key_bit_index(application::key_t key, uint32_t *word, uint64_t *mask)
        {
            uint32_t code = (uint32_t)key;
            if (code >= 4 * 64)
            {
                return false;
            }
            *word = code / 64;
            *mask = (uint64_t)1 << (code % 64);
            return true;
        }

        static void _set_key_held(_interaction_t *interaction, application::key_t key, bool held)
        {
            uint32_t word = 0;
            uint64_t mask = 0;
            if (!_key_bit_index(key, &word, &mask))
            {
                return;
            }
            interaction->held_keys[word] = held ? (interaction->held_keys[word] | mask) : (interaction->held_keys[word] & ~mask);
        }

        static bool _is_key_held(const _interaction_t *interaction, application::key_t key)
        {
            uint32_t word = 0;
            uint64_t mask = 0;
            if (!_key_bit_index(key, &word, &mask))
            {
                return false;
            }
            return (interaction->held_keys[word] & mask) != 0;
        }

        static void _rehit(_resolve_t *resolve)
        {
            resolve->hit = _hit_test(resolve->previous, resolve->order, resolve->closed, resolve->state->interaction.pointer, &resolve->hit_stack, resolve->previous->root_layer_count);
        }

        // What pick mode would take: the innermost element of any kind under the pointer in the
        // app's own layers - the inspector's roots (its panel, and the picker swallowing the
        // press) are left out of the walk, so what is picked is what the person is pointing at.
        static uint32_t _pick_target(_resolve_t *resolve, vector2_t point)
        {
            const _frame_t *frame = resolve->previous;
            uint32_t layers = _inspector_layers(frame);
            if (layers >= frame->root_layer_count)
            {
                return 0;
            }
            _hit_t hit = _hit_test(frame, resolve->order, resolve->closed, point, &resolve->hit_stack, frame->root_layer_count - layers);
            return hit.deepest;
        }

        // Every root of the frame being resolved whose layer has gone is out of this resolve -
        // the hit test walks past it and focus inside it is given up (_hit_closed), asked again
        // after each dismissal the resolve makes.
        static void _mark_closed(_resolve_t *resolve)
        {
            _hit_closed(resolve->state, resolve->previous, resolve->closed);
        }

        // ---- the scroll containers a wheel or a track press moves -------------------------

        static const _scroll_result_t *_scroll_of(const _frame_t *frame, uint32_t element)
        {
            for (uint32_t scroll_index = 0; scroll_index < frame->scroll_count; scroll_index++)
            {
                if (frame->scrolls[scroll_index].element == element)
                {
                    return &frame->scrolls[scroll_index];
                }
            }
            return nullptr;
        }

        static const _thumb_t *_thumb_of(const _frame_t *frame, uint32_t track)
        {
            for (uint32_t thumb_index = 0; thumb_index < frame->thumb_count; thumb_index++)
            {
                if (frame->thumbs[thumb_index].track == track)
                {
                    return &frame->thumbs[thumb_index];
                }
            }
            return nullptr;
        }

        // Writes a scroll container's offset, in points, clamped to what there is to scroll.
        // `smooth` is the notched wheel over a container that asked for it: the step sets a target
        // and the position eases to it. Everything else is a person's hand on the content and is
        // applied outright - and **cancels an animation in flight**, leaving the offset exactly
        // where it had reached. Someone reaching for a scroll wheel is not asking to negotiate.
        static void _scroll_to(_resolve_t *resolve, uint64_t id, const _scroll_result_t *scroll, uint32_t axis, float64_t offset_points, bool smooth = false)
        {
            _context_t *state = resolve->state;
            _scroll_state_t *value = (_scroll_state_t *)_store_value(state, id, state->scroll_kind, true);
            if (!value)
            {
                return;
            }
            float64_t clamped = clamp(offset_points, 0.0, scroll->limit_points[axis]); // the solve's own limit, never the narrowed pixels'
            bool *animating = axis == 0 ? &value->animating_x : &value->animating_y;
            bool *began = axis == 0 ? &value->began_x : &value->began_y;
            if (smooth)
            {
                float32_t themed = state->theme.motion_normal > 0.0f ? state->theme.motion_normal : MOTION_NORMAL;
                float32_t seconds = themed * state->share->motion_scale;
                if (seconds > 0.0f)
                {
                    // **Whether the axis was already easing, read before the notch re-bases it**:
                    // the re-base puts the leg's clock at nothing either way,
                    // so afterwards a leg begun from rest and one retargeted in flight are not to
                    // be told apart. The step of this very `begin` comes after the resolve
                    // (_scroll_advance): an axis that was at rest takes nothing of it - after a
                    // rest the delta is a tenth of a second and the leg began more than half
                    // done - and one that was easing was running, and goes on taking it.
                    *began = *began || !*animating;
                    // A notch restarts the leg from where the content is now, toward the new
                    // target: two notches in quick succession are two steps, and the second does
                    // not inherit half of the first's easing.
                    (axis == 0 ? value->target_x : value->target_y) = clamped;
                    (axis == 0 ? value->start_x : value->start_y) = axis == 0 ? value->x : value->y;
                    (axis == 0 ? value->wrote_x : value->wrote_y) = axis == 0 ? value->x : value->y;
                    // This axis alone. The other one may be mid-leg of its own - a scroll_to, or
                    // a notch a moment ago - and restarting its clock here rewound it.
                    (axis == 0 ? value->elapsed_x : value->elapsed_y) = 0.0f;
                    (axis == 0 ? value->seconds_x : value->seconds_y) = seconds;
                    *animating = true;
                    return;
                }
            }
            *animating = false; // the flag a notch in these same events may have raised is the step's to put down, as every one is (_scroll_advance)
            if (axis == 0)
            {
                value->x = clamped;
            }
            else
            {
                value->y = clamped;
            }
        }

        // Is this frame's wheel a *notch* rather than a trackpad's own smooth travel? One answer,
        // read by `box_t::smooth_wheel` and by `item_options_t::wheel_notched` alike. Where the
        // platform said what made it (`wheel_source_t`, macOS) that is the answer, because only
        // the platform knows: a Magic Mouse has no fingers on a pad and its travel is whole
        // whenever it moves a multiple of ten points, and momentum has no fingers on anything.
        // Where it did not, two signals have to agree - a mouse reports whole notches and has no
        // fingers on it, a trackpad reports fractions and says how many fingers are down - since
        // the cost of a wrong answer one way (lag on a gesture a person's fingers are still
        // making, a zoom step in the middle of a pan) is far worse than the other (a notch that
        // steps instead of gliding, a notch that scrolls instead of zooming).
        static bool _wheel_is_notched(vector2_t delta, application::wheel_source_t source)
        {
            if (source != application::wheel_source_t::unknown)
            {
                return source == application::wheel_source_t::notched;
            }
            float32_t travel = fabsf(delta.x) + fabsf(delta.y);
            bool whole = travel >= 1.0f && travel == (float32_t)(int32_t)travel;
            return whole && application::finger_count() == 0;
        }

        // **What one wheel event scrolls, in points - the one place a wheel's delta becomes a
        // distance**. A wheel event is one of two things and its delta is
        // in one of two units. Where the platform said how far (`wheel_has_points`: macOS, of a
        // precise device - a trackpad's swipe, a Magic Mouse, the glide after either) the
        // distance is the platform's, whole: its acceleration, its momentum and the person's own
        // tracking speed are already in it, and one of its points is one point of content. Any
        // other event is a count of notches - whole from a wheel that clicks, fractions from a
        // precise device on a platform that says no points, and whatever a program pushed - and
        // a notch is `WHEEL_SCROLL_POINTS`. Until this was one function the notch's forty-eight
        // was applied to both, and SDL makes a precise scroll's delta of its points times a
        // tenth: 4.8 points of content for every point the OS asked for, in every scroll
        // container there is.
        //
        // In the wheel's own signs, as the deltas are: the turn into travel and Shift's swap stay
        // the consumer's (`_resolve_wheel`, and a component that scrolls for itself). **Asked of
        // an event and never of a frame's sum**: a frame may hold a notch and a swipe, and one
        // rule applied to the sum is wrong for one of the two, whichever it is. In the event's
        // own points - the unit its `x` and `y` are in - so the core takes how far the content
        // went as it takes where the pointer is, with no arithmetic of a display's density.
        vector2_t _wheel_points(const application::event_t &event)
        {
            if (event.wheel_has_points)
            {
                return {event.wheel_points_x, event.wheel_points_y};
            }
            return {event.delta_x * WHEEL_SCROLL_POINTS, event.delta_y * WHEEL_SCROLL_POINTS};
        }

        // A frame's wheel is one delta summed from its events, so its source is theirs folded:
        // continuous if any of them was, since a frame carrying a trackpad's travel is not a step
        // whatever else arrived in it; notched only if every one of them was; and otherwise
        // unknown, which the inference answers about the sum.
        static application::wheel_source_t _fold_wheel_source(application::wheel_source_t folded, application::wheel_source_t next)
        {
            if (folded == application::wheel_source_t::continuous || next == application::wheel_source_t::continuous)
            {
                return application::wheel_source_t::continuous;
            }
            return folded == next ? folded : application::wheel_source_t::unknown;
        }

        // Whether a container can move `delta`'s way, asked of the offset and the limit **in points
        // as the solve left them**, with half a device pixel to spare. The
        // pixels beside them are float32: far enough down a virtual container its end rounded to
        // the other side of the offset, and it claimed a wheel it could not move, or answered "at
        // the end" with a point still to go.
        static bool _can_scroll(const _scroll_result_t *scroll, uint32_t axis, float32_t delta, float32_t scale)
        {
            float64_t half = 0.5 / (float64_t)scale;
            float64_t room = scroll->limit_points[axis];
            if (room <= half)
            {
                return false;
            }
            if (delta < 0.0f)
            {
                return scroll->offset_points[axis] > half;
            }
            return scroll->offset_points[axis] < room - half;
        }

        static bool _scrolls_axis(const box_t *box, uint32_t axis)
        {
            if (box->overflow == overflow_t::scroll)
            {
                return true;
            }
            return axis == 0 ? box->overflow == overflow_t::scroll_x : box->overflow == overflow_t::scroll_y;
        }

        // **A frame's wheel**, summed from its events: what an item is handed, what a container
        // scrolls by, and which swipe it is. `wheel` is the deltas as the OS reported them and
        // `points` the distance, each event's own (`_wheel_points`) summed; an item is handed both,
        // a container scrolls by the distance.
        struct _wheel_frame_t
        {
            vector2_t wheel;
            vector2_t points;
            vector2_t kept;            // the distance with each swipe's axis kept (`_wheel_lock_step`): what a container that does not pan freely scrolls by
            vector2_t unglided_wheel;  // what of `wheel` and `points` no glide made - fingers on the pad, a notch, a wheel said of no swipe:
            vector2_t unglided_points; // ... what an item that zooms is handed, a glide zooming nothing
            uint32_t modifiers;
            application::wheel_source_t source; // the events' folded: _fold_wheel_source
            uint32_t events;
            uint64_t gesture; // the swipe the frame's last wheel event belongs to; 0 = none
        };

        // A wheel event with no swipe to keep to keeps to its own larger axis - a tie down, a page
        // being read downwards - so a notch is one axis, as it always was, and a precise scroll a
        // platform says nothing about drifts nowhere.
        static vector2_t _wheel_major(vector2_t points)
        {
            return fabsf(points.x) > fabsf(points.y) ? vector2_t{points.x, 0.0f} : vector2_t{0.0f, points.y};
        }

        // **The axis a swipe keeps to**: decided by its own travel once it
        // has gone `WHEEL_AXIS_LOCK_TRAVEL` points, and kept to the swipe's end and through its
        // glide - per event, a hand's wobble would flip the axis back and forth inside one swipe.
        // Within `WHEEL_AXIS_LOCK_ANGLE` of an axis it is that axis alone; past it, both, for the
        // whole swipe. Before the decision each event keeps to its own larger axis, as a wheel
        // with no swipe does, so nothing is held back while it is made and nothing drifts - the
        // cost being a free diagonal swipe's first few points along one axis, which nobody can see.
        // A tie between the two goes down (`_wheel_major`): a page is read downwards.
        vector2_t _wheel_lock_step(_wheel_lock_t *lock, uint64_t gesture, vector2_t points)
        {
            if (gesture == 0)
            {
                *lock = {};
                return _wheel_major(points);
            }
            if (gesture != lock->gesture)
            {
                *lock = {gesture, {}, _wheel_axis_t::undecided};
            }
            if (lock->axis == _wheel_axis_t::undecided)
            {
                lock->travel = lock->travel + points;
                float32_t across = fabsf(lock->travel.x);
                float32_t down = fabsf(lock->travel.y);
                if (across * across + down * down < WHEEL_AXIS_LOCK_TRAVEL * WHEEL_AXIS_LOCK_TRAVEL)
                {
                    return _wheel_major(points);
                }
                float32_t slope = tanf(WHEEL_AXIS_LOCK_ANGLE * DEGREES_TO_RADIANS);
                if (down >= across)
                {
                    lock->axis = across < down * slope ? _wheel_axis_t::y : _wheel_axis_t::free;
                }
                else
                {
                    lock->axis = down < across * slope ? _wheel_axis_t::x : _wheel_axis_t::free;
                }
            }
            switch (lock->axis)
            {
            case _wheel_axis_t::x:
                return {points.x, 0.0f};
            case _wheel_axis_t::y:
                return {0.0f, points.y};
            case _wheel_axis_t::free:
            case _wheel_axis_t::undecided:
                break;
            }
            return points;
        }

        // What a container scrolls by: the distance with the swipe's axis kept, or as the OS said
        // it where the container pans freely (`box_t::free_pan`) - turned into travel, with
        // Shift's swap.
        //
        // **"Shift scrolls sideways" is a rule about scrolling, and not about the wheel.** The
        // swap used to be applied to the event itself, before anything was routed - so every item
        // that asked for the wheel was handed a rotated one as well, and an item reads the wheel
        // precisely because it does something with it that is *not* scrolling. All three in the
        // library are zooms, all three read `.y` alone, and with Shift held `.y` was whatever the
        // horizontal axis had in it - 0 for a mouse. So Shift silently killed a chart's zoom, a 3D
        // chart's zoom and the grid's, and it made the chart's own documented narrowing (`only_x
        // = held & MODIFIER_SHIFT`) unreachable: a branch that exists because of an earlier fix,
        // guarded by a condition the core had already made false. Three components, three
        // authors, one swap upstream - which is the argument for fixing it here rather than
        // teaching each consumer to undo it. So `item_t::wheel` is the wheel **as the OS reported
        // it**, and the convention is applied to the scrolling and nowhere else. An item that
        // wants it says so in two lines against `modifiers(builder)` - and it has to read those
        // anyway, since a rotated delta cannot be told from a real horizontal swipe on a trackpad,
        // which is the other half of what the swap destroyed.
        //
        // **And it is a swap of the travel, not of the deltas.** The two axes do not share a sign
        // convention - SDL reports y positive *away* from the person and x positive to the right,
        // which is why one is negated and not the other - so swapping the raw components sends a
        // notch rolled toward the person *leftwards*, the opposite of what every desktop does with
        // Shift. Turning each delta into travel first (the sign the offsets are in: positive moves
        // the view forward, which is down and right) makes the swap mean what it says.
        static vector2_t _wheel_travel(const box_t *box, const _wheel_frame_t &wheel)
        {
            // **The lock is the gesture's, not the container's**: a swipe
            // that begins along one axis scrolls along that axis alone, so every container the
            // walk meets is offered the kept travel, one that scrolls one way as much as one that
            // scrolls both. A container that takes nothing of it is walked past: a sideways swipe
            // over a list that scrolls down moves nothing in the list and goes on to whatever
            // scrolls sideways around it - a strip of lists paged sideways - and a downward swipe
            // over a waveform goes on to the page. Offered what the OS said, the list took the
            // drift and the walk stopped there, which is the drift this exists to take away. Only
            // a surface that pans freely (`box_t::free_pan`) is offered the travel as the OS said it.
            vector2_t points = box->free_pan ? wheel.points : wheel.kept;
            vector2_t travel = {points.x, -points.y};          // in points: what each event scrolls was said an event at a time
            if (wheel.modifiers & application::MODIFIER_SHIFT) // the desktop convention, and a container's alone
            {
                travel = {travel.y, travel.x};
            }
            return travel;
        }

        // A container scrolled by a frame's wheel: true where it took any of it.
        static bool _wheel_scroll(_resolve_t *resolve, uint32_t node, const _wheel_frame_t &wheel, bool notched)
        {
            const _frame_t *frame = resolve->previous;
            const _element_t *element = &frame->elements[node];
            const box_t *box = element->box ? &frame->boxes[element->box] : nullptr;
            if (!box || !element->id || (!_scrolls_axis(box, 0) && !_scrolls_axis(box, 1)))
            {
                return false;
            }
            const _scroll_result_t *scroll = _scroll_of(frame, node);
            if (!scroll)
            {
                return false;
            }
            // **The content follows the fingers**: a frame's travel is the
            // window's points, and a container inside a zoom takes it in its own - times the
            // context's scale over the container's, so a notch is forty-eight of the window's
            // points of travel at any zoom. Outside one the factor is 1 to the bit.
            vector2_t travel = _wheel_travel(box, wheel);
            float32_t into = resolve->scale / element->scale;
            travel = {travel.x * into, travel.y * into};
            // Both axes, and only then the return. A wheel event carries two deltas and a
            // trackpad's are diagonal far more often than not, so returning after the first axis
            // that took any of it moved a two-dimensional gesture in one dimension - the container
            // scrolled sideways and stayed put vertically. The
            // answer is conditional: a container that can take *neither* direction is not the one
            // the wheel belongs to, and the walk goes on to its parent.
            bool scrolled = false;
            for (uint32_t axis = 0; axis < 2; axis++)
            {
                float32_t amount = axis == 0 ? travel.x : travel.y; // points, already in the offset's sign: positive moves the view forward, so a wheel rolled away lowers the offset
                if (amount == 0.0f || !_scrolls_axis(box, axis) || !_can_scroll(scroll, axis, amount, element->scale))
                {
                    continue;
                }
                // A notch steps on from where the *animation* is going rather than from where the
                // content is, so two notches in quick succession are two steps and not one and a
                // bit. **Anything else steps on from where the container was solved, in points and
                // whole** (`_scroll_result_t::offset_points`), never from its pixels turned back:
                // those are a float32, and past sixteen million of them a point is under their
                // step - the store took the point, the next solve narrowed it away, and the next
                // event began from the same place. At a notch's forty-eight that was a notch a
                // little short; at a swipe's own distance, whose glide ends in a run of single
                // points, a long document stood still under it.
                _scroll_state_t *held = (_scroll_state_t *)_store_value(resolve->state, element->id, resolve->state->scroll_kind, false);
                bool smooth = box->smooth_wheel && notched;
                bool animating = held && (axis == 0 ? held->animating_x : held->animating_y);
                float64_t from = smooth && animating ? (axis == 0 ? held->target_x : held->target_y) : scroll->offset_points[axis];
                float64_t offset = from + (float64_t)amount;
                _scroll_to(resolve, element->id, scroll, axis, offset, smooth);
                scrolled = true;
            }
            return scrolled;
        }

        // An item handed a frame's wheel, as the OS reported it - but an item that took it as a
        // zoom, under a modifier it asks for, is handed what fingers made and no glide: a glide
        // after a swipe that zoomed would zoom on with nobody's hands on anything.
        static bool _wheel_hand(_resolve_t *resolve, uint64_t id, const _wheel_frame_t &wheel, bool zoom)
        {
            item_t *result = _result(resolve, id);
            if (!result)
            {
                return false;
            }
            result->wheel = zoom ? wheel.unglided_wheel : wheel.wheel; // as the OS said it: a zoom reads it
            // The distance in the item's own points, what an item that scrolls
            // for itself moves by: the window's travel over its element's share of the scale.
            vector2_t points = zoom ? wheel.unglided_points : wheel.points;
            uint32_t element = _id_set_find(&resolve->previous->ids, id);
            float32_t into = element ? resolve->scale / resolve->previous->elements[element].scale : 1.0f;
            result->wheel_points = {points.x * into, points.y * into};
            return true;
        }

        struct _wheel_taken_t
        {
            uint64_t id; // what took it; 0 = nothing
            bool item;   // ... an item, handed it; else a container, scrolled
            bool zoom;   // ... an item, under a modifier it asks for
        };

        // **The walk**: where the pointer is, which item or container a frame's wheel belongs to -
        // every frame of a wheel that is no swipe's, and the first frame of a swipe that anything
        // takes.
        static _wheel_taken_t _wheel_walk(_resolve_t *resolve, const _hit_t &hit, const _wheel_frame_t &wheel)
        {
            const _frame_t *frame = resolve->previous;
            bool notched = _wheel_is_notched(wheel.wheel, wheel.source);
            uint32_t modifiers = wheel.modifiers;

            // **A modifier-gated wheel is a claim and not a fallback.** An item that asks for the
            // wheel only while Control or Super is held is saying that the modifier changes what
            // the gesture *is* - a zoom rather than a scroll - so it must not be swallowed by a
            // scroll container that happens to sit inside it. The ordinary walk checks the item
            // and then the container **at each node**, so a container deeper than the item always
            // won: a data grid whose panes are scroll containers inside its shell could never see
            // Control+wheel at all, and neither could any other component built that way round.
            //
            // An ungated wheel is unchanged and still loses to a deeper container, which is what
            // keeps a page of charts scrollable: there the modifier is what says "not this time".
            //
            // **And it stops at the layer it was over**, exactly as the ordinary walk below does.
            // A parent chain runs *through* a floating root by design - a popup's scope is the
            // scope of the element that declared it - so without that break this pass walks out of
            // an open menu into the tree behind it: Control+wheel with the pointer on a context
            // menu row would zoom the grid underneath it. The ordinary walk has been immune since
            // it was written, and this pass is exposed precisely because it was written to reach
            // *further* than that one does.
            for (uint32_t node = hit.deepest; node; node = frame->elements[node].parent)
            {
                const _element_t *element = &frame->elements[node];
                const _item_record_t *claim = _frame_item(frame, node);
                if (claim && claim->options.wheel && !claim->disabled && claim->options.wheel_modifiers != 0 &&
                    (modifiers & claim->options.wheel_modifiers) != 0)
                {
                    if (_wheel_hand(resolve, claim->id, wheel, true))
                    {
                        return {claim->id, true, true};
                    }
                }
                if (element->root == node)
                {
                    break; // a claim does not leave the layer it was over either
                }
            }

            for (uint32_t node = hit.deepest; node; node = frame->elements[node].parent)
            {
                const _element_t *element = &frame->elements[node];
                const _item_record_t *record = _frame_item(frame, node);
                // `wheel_overflow` is the gate's other half: the claim above says "with the
                // modifier this gesture is mine", and this says "and what the containers inside me
                // could not use is mine too". They are different questions, so a gated item is
                // still skipped here unless it asks - a page of charts stays scrollable, which is
                // what the gate was added for - and an ungated item was always eligible, so the
                // flag says nothing there.
                //
                // `wheel_notched` is the third way through: a mouse's notch reaches the item exactly
                // as an ungated wheel would, here and not in the claim above, so it still loses to a
                // scroll container inside the item - and anything that is not a notch (a trackpad's
                // two-finger pan, a Magic Mouse, momentum) meets the gate and walks on to the
                // containers. That is the whole of the bare-wheel zoom flags: they once cleared the
                // gate, which made a laptop's pan a zoom a step at a time.
                bool wheel_gate = !record || record->options.wheel_modifiers == 0 || record->options.wheel_overflow ||
                                  (modifiers & record->options.wheel_modifiers) != 0 || (record->options.wheel_notched && notched);
                if (record && record->options.wheel && !record->disabled && wheel_gate)
                {
                    if (_wheel_hand(resolve, record->id, wheel, false))
                    {
                        return {record->id, true, false};
                    }
                }
                if (_wheel_scroll(resolve, node, wheel, notched))
                {
                    return {element->id, false, false};
                }
                if (element->root == node)
                {
                    break; // the wheel does not leave the layer it was over
                }
            }
            return {};
        }

        // **A swipe's later frames**: to what took its first, wherever the
        // pointer has gone since, and outward from there only as far as the item around it that
        // takes what the containers in it decline (`wheel_overflow`) - the same surface: a sheet's
        // pane and the shell that scrolls on past its data. A container at its end stops the
        // swipe there, its glide too: it does not walk out into the page around it.
        static void _wheel_held(_resolve_t *resolve, const _wheel_latch_t &latch, const _wheel_frame_t &wheel)
        {
            const _frame_t *frame = resolve->previous;
            uint32_t node = _id_set_find(&frame->ids, latch.target);
            if (!node)
            {
                return; // never so: the sweep at `begin` stops a swipe whose target went, against this very frame. What keeps the lookup defined
            }
            if (latch.item)
            {
                _wheel_hand(resolve, latch.target, wheel, latch.zoom);
                return;
            }
            if (_wheel_scroll(resolve, node, wheel, _wheel_is_notched(wheel.wheel, wheel.source)))
            {
                return;
            }
            for (uint32_t up = frame->elements[node].parent; up; up = frame->elements[up].parent)
            {
                const _item_record_t *record = _frame_item(frame, up);
                if (record && record->options.wheel && record->options.wheel_overflow && !record->disabled)
                {
                    _wheel_hand(resolve, record->id, wheel, false);
                    return;
                }
                if (frame->elements[up].root == up)
                {
                    break;
                }
            }
        }

        // A frame's wheel, routed: a wheel that is no swipe's by the walk, where the pointer is;
        // a swipe by the walk until something takes it, and then to that alone (`_wheel_latch_t`).
        // **A frame holding two swipes goes where its last does**: one frame's wheel is one sum.
        static void _resolve_wheel(_resolve_t *resolve, const _hit_t &hit, const _wheel_frame_t &wheel)
        {
            _wheel_latch_t *latch = &resolve->state->interaction.wheel_latch;
            if (wheel.gesture == 0)
            {
                *latch = {}; // a wheel that is no swipe's ends the swipe before it
                _wheel_walk(resolve, hit, wheel);
                return;
            }
            if (wheel.gesture != latch->gesture)
            {
                *latch = {wheel.gesture, _wheel_latch_state_t::looking, 0, false, false};
            }
            switch (latch->state)
            {
            case _wheel_latch_state_t::looking:
            {
                _wheel_taken_t taken = _wheel_walk(resolve, hit, wheel);
                if (taken.id)
                {
                    *latch = {wheel.gesture, _wheel_latch_state_t::held, taken.id, taken.item, taken.zoom};
                }
                return;
            }
            case _wheel_latch_state_t::held:
                _wheel_held(resolve, *latch, wheel);
                return;
            case _wheel_latch_state_t::stopped:
            case _wheel_latch_state_t::none:
                return;
            }
        }

        // Who a pinch belongs to, decided **at the begin** and for the whole gesture. It has no
        // place of its own - two fingers on a pad are on nothing that is drawn - so the pointer
        // picks the item, the innermost one under it that asked for a pinch, exactly as the wheel
        // is picked. Nothing takes one without asking, unlike the wheel, whose scroll containers
        // stand behind every item that declines it: a pinch scrolls nothing, and a container that
        // swallowed one would stop it ever reaching the view inside it. It does not leave its
        // layer either, for the wheel's reason. 0 when nothing under the pointer wants it, and
        // the gesture is then nobody's until it ends - a pinch begun over a view that does not
        // zoom must not grab one halfway through because the pointer drifted a pixel.
        static uint64_t _pinch_target(_resolve_t *resolve, const _hit_t &hit)
        {
            const _frame_t *frame = resolve->previous;
            for (uint32_t node = hit.deepest; node; node = frame->elements[node].parent)
            {
                const _element_t *element = &frame->elements[node];
                const _item_record_t *record = _frame_item(frame, node);
                if (record && record->options.pinch && !record->disabled)
                {
                    return record->id;
                }
                if (element->root == node)
                {
                    break;
                }
            }
            return 0;
        }

        // Where a thumb held `grab` pixels from its own start is with the pointer at `point`: the
        // fraction of its travel, which is the fraction of what its container can scroll, and
        // where that puts its start on the track. One rule for the thumb a hand drags and the one
        // a press jumps (`scrollbar_press_t::jump`), so a jump lands exactly where a drag to the
        // same point would have. False where the thumb has no travel: it fills its track.
        struct _thumb_place_t
        {
            float32_t fraction; // 0..1 of the travel
            float32_t start;    // the thumb's start at that fraction, pixels
        };

        static bool _thumb_place(const _frame_t *frame, uint32_t track, const _thumb_t *thumb, uint32_t axis, float32_t point, float32_t grab, _thumb_place_t *place)
        {
            rectangle_t track_rectangle = frame->elements[track].rectangle;
            float32_t track_start = axis == 0 ? track_rectangle.x : track_rectangle.y;
            float32_t track_length = axis == 0 ? track_rectangle.width : track_rectangle.height;
            float32_t thumb_length = axis == 0 ? thumb->rectangle.width : thumb->rectangle.height;
            float32_t travel = track_length - thumb_length;
            if (travel <= 0.0f)
            {
                return false;
            }
            place->fraction = clamp((point - grab - track_start) / travel, 0.0f, 1.0f);
            place->start = track_start + travel * place->fraction;
            return true;
        }

        // A press on a scrollbar track: on the thumb it grabs it; off it, it pages once or it
        // brings the thumb to the pointer and holds it, as the group was told (`set_scrollbar_press`).
        static void _press_track(_resolve_t *resolve, const _hit_t &hit, vector2_t position)
        {
            const _frame_t *frame = resolve->previous;
            const _element_t *track = &frame->elements[hit.track];
            uint32_t axis = (track->flags & ELEMENT_TRACK_X) ? 0 : 1;
            const _element_t *container = &frame->elements[hit.track_parent];
            const _scroll_result_t *scroll = _scroll_of(frame, hit.track_parent);
            const _thumb_t *thumb = _thumb_of(frame, hit.track);
            if (!scroll || !container->id || !thumb)
            {
                return;
            }
            _interaction_t *interaction = &resolve->state->interaction;
            float32_t point = axis == 0 ? position.x : position.y;
            float32_t thumb_start = axis == 0 ? thumb->rectangle.x : thumb->rectangle.y;
            float32_t thumb_length = axis == 0 ? thumb->rectangle.width : thumb->rectangle.height;
            if (point >= thumb_start && point < thumb_start + thumb_length)
            {
                interaction->track_id = container->id;
                interaction->track_axis = axis;
                interaction->track_grab = point - thumb_start;
                return;
            }
            switch (resolve->state->share->scrollbar_press)
            {
            case scrollbar_press_t::page:
            {
                // From where the store holds the container, in points: the pixels
                // are float32, and far enough down a page went from the place the drawing was
                // rounded to. A page is the viewport in the container's own points, a zoom's
                // included.
                float32_t page = scroll->viewport[axis] / container->scale;
                float64_t offset = scroll->offset_points[axis];
                _scroll_to(resolve, container->id, scroll, axis, point < thumb_start ? offset - page : offset + page);
                break;
            }
            case scrollbar_press_t::jump:
            {
                // The thumb's middle to the pointer, as far as its travel lets it go - and then
                // **held where the pointer is in the thumb as it landed**, not by its middle: at
                // an end of the track the two differ, and a thumb held by a middle the pointer is
                // not on would stand still for half its length before it followed the hand back.
                _thumb_place_t place = {};
                if (_thumb_place(frame, hit.track, thumb, axis, point, thumb_length * 0.5f, &place))
                {
                    interaction->track_id = container->id;
                    interaction->track_axis = axis;
                    interaction->track_grab = point - place.start;
                    _scroll_to(resolve, container->id, scroll, axis, scroll->limit_points[axis] * (float64_t)place.fraction); // the thumb at its end is the solve's own limit
                }
                break;
            }
            }
        }

        // The thumb follows the pointer: the travel it has maps onto the content it hides.
        static void _drag_track(_resolve_t *resolve, vector2_t position)
        {
            const _frame_t *frame = resolve->previous;
            _interaction_t *interaction = &resolve->state->interaction;
            uint32_t container = _id_set_find(&frame->ids, interaction->track_id);
            const _scroll_result_t *scroll = container ? _scroll_of(frame, container) : nullptr;
            if (!scroll)
            {
                _release_gesture(resolve); // the container it was dragging is gone: the button is not still held on anything
                return;
            }
            uint32_t axis = interaction->track_axis;
            uint32_t track = 0;
            for (uint32_t child = frame->elements[container].first_child; child; child = frame->elements[child].next_sibling)
            {
                uint32_t wanted = axis == 0 ? ELEMENT_TRACK_X : ELEMENT_TRACK_Y;
                if (frame->elements[child].flags & wanted)
                {
                    track = child;
                }
            }
            const _thumb_t *thumb = track ? _thumb_of(frame, track) : nullptr;
            if (!track || !thumb)
            {
                return;
            }
            _thumb_place_t place = {};
            if (!_thumb_place(frame, track, thumb, axis, axis == 0 ? position.x : position.y, interaction->track_grab, &place))
            {
                return;
            }
            _scroll_to(resolve, interaction->track_id, scroll, axis, scroll->limit_points[axis] * (float64_t)place.fraction); // the thumb at its end is the solve's own limit
        }

        // ---- presses and releases -----------------------------------------------------------

        // A press outside a popup or a menu - and outside its children and its anchor - closes
        // it, and is not delivered to whatever is beneath: closing is what the press was for. A
        // press on the anchor is delivered, so a second press on the control that opened the
        // layer is its own toggle. `close` false only asks: would a press here close one.
        static bool _dismiss_layers(_resolve_t *resolve, vector2_t position, bool close)
        {
            _context_t *state = resolve->state;
            const _frame_t *frame = resolve->previous;
            bool dismissed = false;
            for (uint32_t position_index = frame->root_layer_count; position_index > 1; position_index--)
            {
                uint32_t layer_index = resolve->order[position_index - 1];
                if (!layer_index || resolve->closed[layer_index])
                {
                    continue;
                }
                const _root_layer_t *root = &frame->root_layers[layer_index];
                _layer_state_t *layer = _layer(state, root->layer);
                if (!layer || !_layer_closes_on_outside_press(layer))
                {
                    continue;
                }
                bool inside = _inside_layer(frame, layer_index, position);
                for (uint32_t child_index = 1; child_index < frame->root_layer_count && !inside; child_index++)
                {
                    const _layer_state_t *child = _layer(state, frame->root_layers[child_index].layer);
                    for (uint64_t parent = child ? child->parent : 0; parent && !inside;)
                    {
                        if (parent == layer->id)
                        {
                            inside = _inside_layer(frame, child_index, position);
                            break;
                        }
                        const _layer_state_t *above = _layer(state, parent);
                        parent = above ? above->parent : 0;
                    }
                }
                if (!inside && layer->options.anchor_id)
                {
                    uint32_t anchor = _id_set_find(&frame->ids, layer->options.anchor_id);
                    inside = anchor && _point_in(frame->elements[anchor].rectangle, position) && _point_in(frame->elements[anchor].clip, position);
                }
                if (inside)
                {
                    continue;
                }
                if (!close)
                {
                    return true;
                }
                _layer_close(state, layer->id, true);
                _mark_closed(resolve);
                dismissed = true;
            }
            return dismissed;
        }

        // **What a press at the pointer, now, would be before any item saw it**:
        // the core's own uses of a press, in the order it asks them. One function with two
        // askers, so they cannot part. The press carries the answer out and stops there. And a
        // carried drag at the pointer is over nothing wherever the answer is not `none`: a press
        // there is no put-down, so a target lit there would promise one - a row lit under its
        // list's own scrollbar, and the click that pages the list. Not asked of a held drag,
        // whose release is no press and drops on what is beneath, as it always did; nor of the
        // place on the focus, which a key puts down; and a button already down is not among the
        // answers - under it a press is nothing at all, which is the person in the middle of the
        // chord that refuses it and nothing the place could say.
        enum class _press_use_t : uint32_t
        {
            none = 0, // an item's, or nobody's - and a carried drag's put-down
            pick,     // pick mode takes it, off the inspector's own panel
            dismiss,  // it closes a layer and stops there
            track,    // a scrollbar's: its thumb is grabbed, or its container pages
        };

        static _press_use_t _press_use(_resolve_t *resolve)
        {
            _context_t *state = resolve->state;
            const _frame_t *frame = resolve->previous;
            vector2_t position = state->interaction.pointer;
            bool on_inspector = _inspector_contains(frame, position);
            if (state->inspector.picking && !on_inspector)
            {
                return _press_use_t::pick;
            }
            if (!on_inspector && _dismiss_layers(resolve, position, false))
            {
                return _press_use_t::dismiss; // (a press on the inspector closes nothing, or a popup could never be inspected)
            }
            _rehit(resolve); // under the pointer as things stand now: a layer the same events closed is no longer in the way
            return resolve->hit.track ? _press_use_t::track : _press_use_t::none;
        }

        // The pointer in a target's own space, as a held item reads it: a drop target is neither
        // hot nor held while another item drags, and without this it read zero - so the movable
        // tree could only ever drop a row *before* another, whatever part of the row it was over.
        //
        // **On the focus it is the item's middle and names no place in it**: a carried
        // drag put on the cursor's item is on the item, not at a point of it, which is what
        // `drop_t::on_focus` tells a target that would otherwise decide by where.
        static vector2_t _target_pointer(_resolve_t *resolve, uint32_t element, const item_t *target, bool on_focus)
        {
            if (on_focus)
            {
                return {target->rectangle.width * 0.5f, target->rectangle.height * 0.5f};
            }
            vector2_t local = _element_local(resolve->previous, element, resolve->state->interaction.pointer);
            return {local.x - target->rectangle.x, local.y - target->rectangle.y};
        }

        // **Is the pointer in this window?** One answer for everything a payload drag does under
        // the pointer - the target it lights and is dropped on, the item it dwells on, the
        // container it scrolls, the highlight and the image - so that no two of them can disagree:
        // a target still lit under a pointer that has gone, with no image beside it, is exactly
        // that disagreement. A held button keeps the pointer captured, so its position goes on
        // arriving from outside the window with `pointer_inside` still set, and the position is
        // asked as well.
        static bool _pointer_in_window(const _resolve_t *resolve)
        {
            const _interaction_t *interaction = &resolve->state->interaction;
            const _frame_t *frame = resolve->previous;
            return interaction->pointer_inside && interaction->pointer.x >= 0.0f && interaction->pointer.y >= 0.0f && interaction->pointer.x < (float32_t)frame->width &&
                   interaction->pointer.y < (float32_t)frame->height;
        }

        // **A payload in flight under this context that no gesture of its own holds**: a carried
        // one - and, when the OS's drags reach the ui, one dragged in from
        // outside. What "nothing is hot" and `wants_mouse` / `wants_keyboard` / `wants_gamepad`
        // ask, being about the pointer and the keys belonging to a drag and not to an item. What
        // is a carried drag's **alone** - the put-down, the hand, what typing is, the sleep
        // through lost input - asks `_drag_carried`.
        static bool _payload_unheld(const _context_t *state)
        {
            return _drag_carried(state) || _drag_external(state) || _drag_held_elsewhere(state) || state->interaction.os_drag != 0; // (an OS drag over the window with nothing known of what it carries is the pointer's owner all the same; and one held in another window of the group is held, there as here, by nothing of this window's)
        }

        // Does the item the keyboard is on take what is typed **as its value** - a field, an
        // editor - rather than to find something (`item_options_t::type_ahead`) or not at all?
        // One predicate with three askers, all of them a carried drag's: the
        // keyboard's Enter and Space are such an item's own and no put-down; they move no hand
        // there, carried or not, being typing; and what is typed while a payload is carried is
        // such an item's or nobody's. Asked of the focused element and not of whoever takes the
        // chord in the end: a single-line field hands its Enter on to a dialog's default button,
        // and it is still what was typed.
        static bool _focus_takes_value(_resolve_t *resolve)
        {
            const _item_record_t *record = _record_of(resolve, resolve->state->interaction.focused);
            return record && !record->disabled && record->options.text_input && !record->options.type_ahead;
        }

        // **Where the payload drag is**: one answer for the walk - the
        // highlight's, the release's and the put-down's - the dwell, the image and `drag_place`.
        // A held drag is at the pointer, always: a button is down and the pointer is the
        // gesture's. A carried one is where the **hand** is (`_interaction_t::hand_on_focus`):
        // at the pointer, or on the focused element. It is *inside* this window when the pointer
        // is (`_pointer_in_window`, both of its halves) or, on the focus, when something has the
        // focus and was declared in the frame the resolve reads; otherwise it is nowhere - nothing
        // is lit, nothing dwells, the image is not declared. **A carried drag is not captured**:
        // nothing is held to follow it out of the window, so "past the edge" has no carried form.
        struct _place_t
        {
            bool inside;      // somewhere in this window
            bool on_focus;    // on the focused element, not at the pointer
            uint32_t element; // where the walk starts, in the frame the resolve reads: the innermost element under the pointer, or the focused one; 0 = nowhere
            uint64_t id;      // on the focus: that element's id
        };

        // The place for a hand's word: on this window's focused element, or at its pointer.
        static _place_t _drag_where_as(_resolve_t *resolve, bool on_focus)
        {
            const _interaction_t *interaction = &resolve->state->interaction;
            _place_t place = {};
            if (on_focus)
            {
                uint32_t element = interaction->focused ? _id_set_find(&resolve->previous->ids, interaction->focused) : 0;
                place.on_focus = true;
                place.inside = element != 0;
                place.element = element;
                place.id = element ? interaction->focused : 0;
                return place;
            }
            place.inside = _pointer_in_window(resolve) && !interaction->drag.away; // `resolve->hit` is the caller's to have current: every motion re-hits, and so does a put-down - and a held drag that crosses is not here where `application` says it is in another window, or over one not of the group's
            place.element = place.inside ? resolve->hit.deepest : 0;
            return place;
        }

        static _place_t _drag_where(_resolve_t *resolve)
        {
            // A carried drag on the cursor is on the cursor of the window whose input last said so,
            // and nowhere in any other.
            const _share_t *share = resolve->state->share;
            if (_drag_carried(resolve->state) && share->hand_on_focus)
            {
                if (share->hand_member != resolve->state->member)
                {
                    return {};
                }
                return _drag_where_as(resolve, true);
            }
            return _drag_where_as(resolve, false);
        }

        // **Is the payload drag this context has in flight the one the frame's declarations
        // answer?** One answer for the two things an item says in view of a drag - "I take it"
        // and "tell me how long it is held over me" - since an item may declare either for what
        // is dragged, and neither is said about another drag. A drag begun in the same events as
        // another's end is in flight and is not answered until the frame that shows it has been
        // declared: until then it lights nothing, is dropped on nothing and is held over nothing.
        // What a drag does that is no item's answer - the container it scrolls, the image that
        // follows the pointer - asks only whether it is in flight.
        static bool _drag_is_answered(const _resolve_t *resolve)
        {
            const _context_t *state = resolve->state;
            return _drag_flying(state) && _drag_record(state)->session == resolve->drag_answered;
        }

        // The item this context's payload drag would be dropped on where it is: the walk, only with
        // the place in the window. Only the one drag the frame's declarations answer is asked of
        // the items that take it. **One they do not answer yet** - begun in the events after
        // another's end - meets its own source alone: what takes it declared in view of another
        // payload, and its source and `put_back` are its own from its begin, so let go or put down
        // on the item it came from it is put back whether the frame answers it or not. The running
        // drag, the release and the put-down all ask here, so what lights is what a release or a
        // put-down takes - which for a carried drag at the pointer is nothing, where a press would
        // be the core's own and no put-down (`_press_use`).
        static _drop_answer_t _find_drop_target(_resolve_t *resolve, const _place_t &place, _drop_match_t *match)
        {
            const _interaction_t *interaction = &resolve->state->interaction;
            if (!_drag_flying(resolve->state) || !place.inside)
            {
                return _drop_answer_t::nothing;
            }
            if (_drag_carried(resolve->state) && !place.on_focus && _press_use(resolve) != _press_use_t::none)
            {
                return _drop_answer_t::nothing; // at the pointer, where a press would be the core's own: no put-down, so nothing to light
            }
            const _group_drag_t *drag = _drag_record(resolve->state);
            return _drop_walk(resolve->previous, place.element, drag->session, _drag_own_item(resolve->state), _drag_owned(resolve->state) && drag->put_back, _drag_is_answered(resolve),
                              interaction->modifiers, match);
        }

        // **The dwell**: the innermost item that asked for `drag_hover` on the walk the target is
        // found on, whether it takes the drag or not - a tab is no target, and comes forward for
        // one. Never the drag's own source, which would spring open the very folder being carried,
        // and never a disabled item. It is told for how long - since the drag came onto it, from 0
        // again when it leaves and comes back - and where the pointer is on it; what that opens,
        // and after how long, is the component's (DRAG_SPRING_DELAY), and the core opens nothing.
        //
        // **Only for the drag the frame's declarations answer**, the walk's rule and for the
        // walk's reason: an item may ask for `drag_hover` in view of what is dragged. A drag that
        // is not answered yet is held over nothing, so its clock starts on the frame it is - and
        // an item can never be `dropped` and `drag_hovered` at once, which is what keeps a drop's
        // pointer the release's: the dwell writes the pointer too, and written for a drag begun
        // in the events after that release it would move the drop to where the *next* drag is.
        //
        // **From the place outward**: a tab the cursor rests on comes forward as one
        // the pointer rests on does. And its clock stands while a carried drag is asleep - input
        // was lost, and nothing has come back.
        static void _drag_dwell(_resolve_t *resolve, const _place_t &place)
        {
            _drag_t *drag = &resolve->state->interaction.drag;
            uint64_t source = _drag_own_item(resolve->state);
            const _frame_t *frame = resolve->previous;
            uint64_t over = 0;
            uint32_t over_element = 0;
            for (uint32_t node = place.inside && _drag_is_answered(resolve) ? place.element : 0; node; node = frame->elements[node].parent)
            {
                const _item_record_t *record = _frame_item(frame, node);
                if (record && record->options.drag_hover && record->id && !record->disabled && record->id != source)
                {
                    over = record->id;
                    over_element = node;
                    break;
                }
                if (frame->elements[node].root == node)
                {
                    break;
                }
            }
            if (over != drag->hover || _drag_record(resolve->state)->asleep)
            {
                drag->hover = over;
                drag->hover_since = resolve->time;
            }
            item_t *result = over ? _result(resolve, over) : nullptr;
            if (result)
            {
                result->drag_hovered = true;
                result->drag_hover_time = (float32_t)(resolve->time - drag->hover_since);
                result->drag_hover_since = drag->hover_since;
                result->pointer = _target_pointer(resolve, over_element, result, place.on_focus);
            }
        }

        // How far inside one edge of a rectangle a point is along one axis, in points: 0 on the
        // edge, negative past it. The window's points, a zoom's included, being the hand's
        // distance: the band, the tolerance and the reach are the window's.
        static float32_t _edge_depth(rectangle_t rectangle, vector2_t local, uint32_t axis, int32_t side, float32_t scale)
        {
            float32_t start = axis == 0 ? rectangle.x : rectangle.y;
            float32_t extent = axis == 0 ? rectangle.width : rectangle.height;
            float32_t at = axis == 0 ? local.x : local.y;
            return (side < 0 ? at - start : start + extent - at) / scale;
        }

        // **A payload's edge scroll passes over a container in which no drop can land**
        // (`_drop_lands_round`): the drag at the pointer taken by an item strictly
        // round it, and nothing inside it taking the drag - a dock tab resting at a panel's edge
        // scrolls nothing in the panel. Asked only of a frame whose declarations answer this drag,
        // as the walk is; a gesture has no drop to land and asks nothing of it.
        static bool _edge_passes_over(_resolve_t *resolve, uint32_t container, uint32_t from, bool gesture)
        {
            const _interaction_t *interaction = &resolve->state->interaction;
            return !gesture && _drag_is_answered(resolve) &&
                   _drop_lands_round(resolve->previous, container, from, _drag_record(resolve->state)->session, _drag_own_item(resolve->state), _drag_owned(resolve->state) && _drag_record(resolve->state)->put_back, interaction->modifiers);
        }

        // **The edge scroll**: a drag that rests at the edge of a scroll container scrolls it,
        // which is how a person reaches a row that is not on screen. **Resting at the edge is the
        // trigger and the band inside it is the steering** (DRAG_SCROLL_*, where the reasons are).
        //
        // What a drag is *resting at* is asked afresh each frame: the innermost container on the
        // walk that can still scroll towards an edge the pointer is within the tolerance of. It
        // is **armed** once the pointer has rested there for DRAG_SCROLL_DELAY, and the wait
        // starts again whenever the answer changes - another container, the other side, deeper
        // than the tolerance, out of the container or the window. A drag that only crosses an
        // edge on its way in or out is asking for nothing, and neither is one that begins with
        // the pointer already there: armed on arrival, a list lurched by a frame or two of
        // travel every time a drag passed through its edge.
        //
        // Armed, it is that container's until it lets go: it scrolls from the frame after the one
        // it arms in, at a rate that rises with the square of how deep into the band the pointer
        // is; the seconds held within the tolerance since the arming raise the rate the edge
        // itself stands for; and it lets go at the band's inner boundary, when the pointer leaves
        // the container, when there is nothing left to scroll to, and with the drag. **Each of its
        // clocks begins at nothing**: a frame's delta is the time that passed
        // before it, so the wait takes none of the frame an edge is first rested at, and the
        // frame it arms in takes none either - neither the seconds held nor the travel - or its
        // two clocks would be a frame out of step. **A container that has reached its end
        // hands the edge to the one around it after that one's own wait** - a beat between the
        // two, and right: it is a second container, which the person has not asked yet. Each axis
        // has its own edge and its own clocks - two axes are two legs.
        //
        // The travel is the rate against `ui::delta`, the clamped one, so a hitch does not
        // teleport the list, and a held clock neither arms an edge nor scrolls from one. It is
        // added to the offset the **store** holds, for two reasons. That is where the container
        // *is*: a wheel notch routed in this same resolve has already moved it, and the solved
        // offset is where it was a frame ago. And it is exact: the store's number is a float64 of
        // points, the solved one a float32 of pixels, which twenty million points down steps by
        // whole points - a scroll of a few points a frame added to that stalls, or leaps.
        //
        // **Two askers, one function**. A payload drag asks from what is under
        // the pointer, since a drop belongs to what it is over: its walk starts at the hit, the
        // pointer has to be inside the container, and one that leaves it has gone somewhere else
        // and lets go. A bare gesture whose item asks (`item_options_t::edge_scroll` - a marquee)
        // **belongs to the item it began on**: its walk starts at that item, so the container is
        // the gesture's own whatever the pointer has wandered over, and *past the edge counts as
        // at it* - carried out beyond its view, out of the window too, it is asking for more of
        // that view. Out there how far is the edge's second input beside the seconds held
        // (DRAG_SCROLL_REACH). Everything else is one rule: the stay that arms it, the band that
        // steers and brakes it, where it lets go. `from` is where the walk starts, 0 for nowhere.
        static void _edge_scroll(_resolve_t *resolve, _drag_scroll_t *edges, uint32_t from, bool gesture)
        {
            _context_t *state = resolve->state;
            const _frame_t *frame = resolve->previous;
            vector2_t pointer = state->interaction.pointer;
            for (uint32_t axis = 0; axis < 2; axis++)
            {
                _drag_scroll_t *edge = &edges[axis];
                uint32_t element = 0;
                const _scroll_result_t *scroll = nullptr;
                bool armed_now = false;
                if (edge->armed)
                {
                    element = from ? _id_set_find(&frame->ids, edge->container) : 0;
                    scroll = element ? _scroll_of(frame, element) : nullptr;
                    bool keeps = false;
                    if (scroll)
                    {
                        // Kept by the question it was armed by - is this container on the walk
                        // from where the asker starts - and not by where its rectangle is: a
                        // layer opened over an armed list mid-drag (a menu a dwell dropped down)
                        // is what a payload drag is over now, and the list under it lets go.
                        vector2_t local = _element_local(frame, element, pointer);
                        keeps = _is_within(frame, from, element) && _edge_depth(frame->elements[element].rectangle, local, axis, edge->side, resolve->scale) <= DRAG_SCROLL_BAND &&
                                _can_scroll(scroll, axis, (float32_t)edge->side, frame->elements[element].scale) && !_edge_passes_over(resolve, element, from, gesture);
                    }
                    if (!keeps)
                    {
                        *edge = {};
                    }
                }
                if (!edge->armed)
                {
                    uint64_t resting = 0;
                    int32_t resting_side = 0;
                    for (uint32_t node = from; node && !resting; node = frame->elements[node].parent)
                    {
                        const _element_t *candidate = &frame->elements[node];
                        const box_t *box = candidate->box ? &frame->boxes[candidate->box] : nullptr;
                        const _scroll_result_t *found = box && candidate->id && _scrolls_axis(box, axis) ? _scroll_of(frame, node) : nullptr;
                        vector2_t local = found ? _element_local(frame, node, pointer) : vector2_t{};
                        for (int32_t side = -1; found && side <= 1 && !resting; side += 2)
                        {
                            // the innermost that can still go that way: one at its end is passed over for the container around it.
                            // A drop's pointer has to be in it; a gesture's may be past its edge, which is at it
                            if ((gesture || _point_in(candidate->rectangle, local)) && _edge_depth(candidate->rectangle, local, axis, side, resolve->scale) <= DRAG_SCROLL_TOLERANCE &&
                                _can_scroll(found, axis, (float32_t)side, candidate->scale) && !_edge_passes_over(resolve, node, from, gesture))
                            {
                                resting = candidate->id;
                                resting_side = side;
                                element = node;
                                scroll = found;
                            }
                        }
                        if (candidate->root == node)
                        {
                            break;
                        }
                    }
                    bool first = resting != edge->container || resting_side != edge->side;
                    if (first)
                    {
                        *edge = {resting, resting_side}; // another edge, or none: the wait starts again
                    }
                    if (!edge->container || first)
                    {
                        continue; // ... and at nothing: the frame an edge is first rested at takes none of the time that passed before it
                    }
                    edge->waited += state->delta;
                    if (edge->waited < DRAG_SCROLL_DELAY)
                    {
                        continue;
                    }
                    edge->armed = true; // rested long enough: it is this container's from here
                    armed_now = true;
                }
                vector2_t local = _element_local(frame, element, pointer);
                float32_t signed_depth = _edge_depth(frame->elements[element].rectangle, local, axis, edge->side, resolve->scale);
                float32_t depth = maximum(signed_depth, 0.0f);
                // The band never accelerates: only at the edge do the seconds count, and being
                // back in the band puts that clock back, so the band is the brake as well. They
                // count from the frame after the one it is first at the edge in: seconds that took
                // nothing of their first frame are the seconds of an edge not yet reached, so the
                // edge keeps where the frame began and its own value is not asked.
                bool at_edge = depth <= DRAG_SCROLL_TOLERANCE;
                edge->held = at_edge && edge->at_edge ? edge->held + state->delta : 0.0f;
                edge->at_edge = at_edge;
                if (armed_now)
                {
                    continue; // armed in this frame, it takes nothing of it - neither the seconds held nor the travel - and both from the next: its two clocks in step
                }
                float32_t reach = clamp(1.0f - depth / DRAG_SCROLL_BAND, 0.0f, 1.0f);
                // What raises the edge's own rate: the seconds held there - and, for a gesture
                // carried past it, the points past, the larger of the two winning.
                float32_t urgency = edge->held / DRAG_SCROLL_DWELL;
                if (gesture)
                {
                    urgency = maximum(urgency, maximum(-signed_depth, 0.0f) / DRAG_SCROLL_REACH);
                }
                float32_t edge_rate = DRAG_SCROLL_EDGE + (DRAG_SCROLL_FASTEST - DRAG_SCROLL_EDGE) * clamp(urgency, 0.0f, 1.0f);
                float64_t travel = (float64_t)(DRAG_SCROLL_SLOWEST + (edge_rate - DRAG_SCROLL_SLOWEST) * reach * reach) * (float64_t)state->delta;
                // A speed on the screen, the window's points a second, entering the container in
                // its own as the wheel's travel does; the depth, the band, the
                // tolerance and the reach above are the hand's, the window's points.
                travel *= (float64_t)(resolve->scale / frame->elements[element].scale);
                if (travel > 0.0)
                {
                    const _scroll_state_t *stored = (const _scroll_state_t *)_store_value(state, edge->container, state->scroll_kind, false);
                    // The store's number, which the wheel may have moved in these very events, else
                    // the container's as the solve left it, in points - the one road every reader
                    // takes. With no entry there is no scroll, so the two roads are 0 alike here and
                    // no row can tell them apart.
                    float64_t offset = stored ? (axis == 0 ? stored->x : stored->y) : scroll->offset_points[axis];
                    _scroll_to(resolve, edge->container, scroll, axis, offset + (float64_t)edge->side * travel);
                }
            }
            // **An edge rested at, and one armed, is a clock that is running**:
            // the wait that arms it and the travel while it is armed are both time passing
            // with the pointer still, so each asks for the next frame for as long as it stands -
            // and for none once it has let go, or was never an edge. A carried drag asleep has
            // no edge: it was asked from nowhere, above. **Neither is a time**: the rest
            // that arms it and the seconds held are added up from the frames' deltas, so what it
            // asks for is the next frame and never a time that could be late.
            if (edges[0].container || edges[1].container)
            {
                _frame_ask(state, 0.0f, FRAME_ASKED_CLOCK, "an edge scroll");
            }
        }

        // A payload drag let go of: the walk at the release point, and on the item that takes it
        // `dropped`, `drop` and its pointer. Its `drop` points **into the drag's own bytes**, as it
        // did while the drag was over it: the session ends with the drop, and the block is handed
        // to the context instead of freed and kept for this frame (`_drag_stop`), so nothing is
        // copied and no pointer moves. Only the drag the declarations answer can find a target, and
        // that is the one whose bytes are kept. The operation it was taken with; 0 when nothing
        // took it.
        //
        // **Let go, or put down**: one function for a held drag's release and a carried
        // one's put-down, asked at the place, so a target cannot tell which it was. What the walk
        // answered comes back with it - over its own source, for a source that says `put_back`,
        // is neither taken nor nothing.
        static _drop_answer_t _drop(_resolve_t *resolve, const _place_t &place, uint32_t *operation)
        {
            *operation = 0;
            _drop_match_t match = {};
            _drop_answer_t answer = _find_drop_target(resolve, place, &match);
            if (answer != _drop_answer_t::takes)
            {
                return answer;
            }
            item_t *target = _result(resolve, match.id);
            if (!target)
            {
                return _drop_answer_t::nothing;
            }
            target->dropped = true;
            target->drop = {match.flavor->mime_type, match.flavor->data, match.flavor->size, match.operation, _drag_source_here(resolve->state), place.on_focus};
            target->pointer = _target_pointer(resolve, match.element, target, place.on_focus);
            resolve->state->resolved.dropped_on = match.id;
            *operation = match.operation;
            return _drop_answer_t::takes;
        }

        // **A carried drag put down**, where the hand is - which the input that
        // made the put-down wrote first, so there is one walk, from the place, and no second one
        // "from the focus, whatever the place says". By the walk's answer:
        //
        // - *over its own source*, for a source that says `put_back`: put back - the drag ends
        //   with operation 0 and `released`, and whatever lies behind the source is not asked;
        // - *something takes it*: that item is `dropped` exactly as at a release, the source is
        //   told, and the session ends with its block handed to the context, as every end;
        // - *nothing does*: it is **still carried**. The put-down has changed nothing but the
        //   hand - not the session, whose serial is what it was - and the source reads
        //   `drag_refused`: what a game buzzes for.
        //
        // `somewhere` false is a key with nothing focused: it arrives at no item, asks nowhere,
        // and is refused. And where the frame's declarations do not answer this drag - it was
        // picked up in the frame another ended in - nothing that takes it is asked and so nothing
        // is refused; over its own source it is put back all the same, that answer being the
        // drag's own (`_find_drop_target`).
        enum class _put_down_t : uint32_t
        {
            unasked = 0,
            refused,
            taken,
            put_back,
        };

        // **What is put down is never late**: the place is the one the
        // put-down's own input says - the pointer for a press, the focus for a key - and not the hand
        // as the group holds it, which another window's input stamped later may have moved by the
        // time this window resolves.
        static _put_down_t _put_down(_resolve_t *resolve, bool somewhere, bool on_focus)
        {
            _context_t *state = resolve->state;
            if (!_drag_flying(state))
            {
                return _put_down_t::unasked;
            }
            bool answered = _drag_is_answered(resolve);
            uint64_t source_id = _drag_source_here(state);
            item_t *source = source_id ? _result(resolve, source_id) : nullptr;
            uint32_t operation = 0;
            _rehit(resolve); // under the pointer as things stand now: a layer the same events closed is no longer in the way
            _drop_answer_t answer = somewhere ? _drop(resolve, _drag_where_as(resolve, on_focus), &operation) : _drop_answer_t::nothing;
            if (answer == _drop_answer_t::nothing && !answered)
            {
                return _put_down_t::unasked; // nothing that takes it was asked: nothing is refused
            }
            if (answer == _drop_answer_t::nothing)
            {
                if (source)
                {
                    source->drag_refused = true;
                }
                else if (!_drag_owned(state))
                {
                    _drag_record(state)->refused = true; // put down in another window than the one it began in: its source is told there ...
                    _context_t *began = _group_member(state->share, _drag_record(state)->member);
                    if (began)
                    {
                        _ask_between_frames(began, "the group's drag: refused in another window"); // ... at its next resolve, asked for
                    }
                }
                return _put_down_t::refused;
            }
            _report_drag_end(resolve, source_id, operation, answer == _drop_answer_t::own_source);
            if (source)
            {
                source->released = true; // let go and not cancelled: what tells a put-down that ended it from Escape
            }
            _drag_stop(state, operation, resolve->drag_answered, true);
            return answer == _drop_answer_t::takes ? _put_down_t::taken : _put_down_t::put_back;
        }

        // ---- a drag from another application ---------------------------
        // The context whose window the OS's drag is over follows its records. `application`
        // holds what the drag carries; the session is begun from that here, in the resolve, and
        // ended here - so it is this context's own in everything but who holds it, and the drag's
        // rules are its rules: a frame's declarations answer one drag, its end hands its bytes to
        // the frame that reports it, and where one ends and another begins inside one frame's
        // events that frame shows the one that ended.
        //
        // **The position is the pointer** while such a drag is over the window - no mouse_move
        // arrives - so the walk, a target's `pointer`, the highlight, the dwell and the edge
        // scroll run from it unchanged. **Not while a drag of this context's own is in flight**:
        // something carried when a file is dragged in stays where it was, the file being
        // `application`'s events and nothing to the ui (first come; one hand).

        // Begins this context's session of that OS drag from what `application` holds of it:
        // what was read ahead, or - `dropped` - what SDL sent at its drop. False, and nothing
        // begun, where there is none to begin: nothing is known of the drag yet, application no
        // longer knows it, or a session is in flight. **Never answered by declarations made
        // before it**: where an internal drag is answered by a frame that saw none, a drop from
        // outside is resolved only against declarations that saw its session.
        static bool _external_begin(_resolve_t *resolve, uint64_t drop, bool dropped)
        {
            _interaction_t *interaction = &resolve->state->interaction;
            _group_drag_t *drag = _drag_record(resolve->state);
            if (drag->session)
            {
                return false;
            }
            uint64_t session = application::_drop_session(drop, dropped);
            if (!session)
            {
                return false;
            }
            interaction->drag.session = session; // this member's view is of it from here: a view of another was let go as this resolve began
            *drag = {};
            drag->session = session;
            drag->member = resolve->state->member;
            drag->external = true;
            drag->drop = drop;
            drag->image.count = application::_drop_count(drop, dropped); // how many things: what `drag_payload_t::count` says. Nothing is drawn of it
            return true;
        }

        // An OS drag is over the window: the one this context follows from here on. A session
        // of an older one whose end never arrived - its complete lost with a full queue - ends
        // with nothing taking it, and one is begun for this drag as soon as anything is known
        // of it - at its begin where it was read ahead, at any later record where the begin's
        // own was lost.
        static void _external_follow(_resolve_t *resolve, uint64_t drop)
        {
            _context_t *state = resolve->state;
            _interaction_t *interaction = &state->interaction;
            resolve->external_seen = true;
            if (_drag_external(state) && _drag_record(state)->drop != drop && !interaction->drag.drop_pending)
            {
                _drag_stop(state, 0, resolve->drag_answered);
            }
            if (interaction->os_drag != drop)
            {
                interaction->os_drag = drop;
                if (!_drag_record(state)->session)
                {
                    interaction->pointer_inside = false; // it is nowhere until the OS says where: a begin carries no position
                }
            }
            _external_begin(resolve, drop, false);
        }

        static void _rehit(_resolve_t *resolve);
        static _drop_answer_t _drop(_resolve_t *resolve, const _place_t &place, uint32_t *operation);
        static void _drag_pointer_back(_interaction_t *interaction);

        // The OS's own position is the pointer, unless a drag of this context's own is in flight.
        static void _external_at(_resolve_t *resolve, float32_t x, float32_t y)
        {
            _interaction_t *interaction = &resolve->state->interaction;
            const _group_drag_t *drag = _drag_record(resolve->state);
            if (drag->session && !drag->external)
            {
                return;
            }
            interaction->pointer = _window_pixels(resolve->state, x, y);
            interaction->pointer_inside = true;
            _rehit(resolve);
        }

        // **The OS's drag is over**: it left the window or was cancelled, and a session of it
        // ends with nothing taking it - or it was dropped. A drop is resolved at once where the
        // session in flight is of what was dropped (`_drop_agrees`: the drop is SDL's, always)
        // and the frame before was declared in view of it. Otherwise it is **published for a
        // frame first**: in flight, at the place it was dropped, over nothing - lighting nothing,
        // dwelling on nothing, scrolling nothing - while every target declares its verdict, and
        // resolved at the top of the next resolve, before that frame's events. (Over nothing
        // with no guard written for it: the walk and the dwell ask whether the frame's
        // declarations answer the drag, and a published one is taken at the top of the very
        // resolve that first answers it; an edge is armed by a rest, and it rests for a frame.) One rule for the
        // three ways there is no such frame yet: the content came with the drop; what was read
        // ahead was not what was dropped, so the session of the read ends here and the drop's own
        // begins - this frame shows the first, ended, the next publishes the second, and the one
        // after is the drop; and a stalled frame held the whole drag in its events.
        static void _external_complete(_resolve_t *resolve, const _queued_event_t *queued)
        {
            _context_t *state = resolve->state;
            _interaction_t *interaction = &state->interaction;
            resolve->external_seen = true;
            if (interaction->os_drag == queued->drop)
            {
                interaction->os_drag = 0;
            }
            const _group_drag_t *drag = _drag_record(state);
            bool own = drag->session && !drag->external; // first come: a drag of the group's own is in flight, and this one is nothing to it
            bool mine = _drag_external(state) && drag->drop == queued->drop && !interaction->drag.drop_pending;
            if (!queued->dropped)
            {
                if (mine)
                {
                    _drag_stop(state, 0, resolve->drag_answered);
                }
                if (!own)
                {
                    interaction->pointer_inside = false; // gone from the window: the OS says so, where no mouse leave arrives under a drag
                    _rehit(resolve);
                }
                return;
            }
            if (own)
            {
                return;
            }
            if (queued->placed)
            {
                _external_at(resolve, queued->event.x, queued->event.y);
            }
            bool agrees = mine && application::_drop_agrees(queued->drop);
            if (agrees && _drag_is_answered(resolve))
            {
                uint32_t operation = 0;
                _drop(resolve, _drag_where(resolve), &operation);
                _drag_stop(state, operation, resolve->drag_answered, true); // dropped: let go (drag_payload_t::released)
                return;
            }
            if (mine && !agrees)
            {
                _drag_stop(state, 0, resolve->drag_answered); // what was read is not what was dropped: it ends with nothing taking it
            }
            if (agrees || _external_begin(resolve, queued->drop, true))
            {
                interaction->drag.drop_pending = true;
                interaction->drag.drop_point = interaction->pointer;
                interaction->drag.drop_placed = queued->placed;
            }
        }

        // A published drop whose frame has been declared: every target has said its verdict
        // about this very session, and it is dropped where it was dropped - before this frame's
        // events, the OS having finished its side a frame ago. **And a drag of the group's let go
        // over this window** before its declarations had seen it in flight,
        // published here by the same rule: the button that held it came up a frame ago.
        static void _published_take(_resolve_t *resolve)
        {
            _context_t *state = resolve->state;
            _interaction_t *interaction = &state->interaction;
            if (!(_drag_external(state) || _drag_held_elsewhere(state)) || !interaction->drag.drop_pending || !_drag_is_answered(resolve))
            {
                return;
            }
            _drag_pointer_back(interaction); // a drag held in another window let go here: the window's own pointer is what goes on after the drop
            vector2_t pointer = interaction->pointer;
            bool inside = interaction->pointer_inside;
            interaction->pointer = interaction->drag.drop_point;
            interaction->pointer_inside = interaction->drag.drop_placed;
            _rehit(resolve);
            uint32_t operation = 0;
            _drop(resolve, _drag_where(resolve), &operation);
            _drag_stop(state, operation, resolve->drag_answered, true);
            interaction->pointer = pointer;
            interaction->pointer_inside = inside;
            _rehit(resolve);
        }

        // ---- a drag between the windows of a group ---------------------
        // A window's pointer, lent to a drag held in another, given back (`_drag_t::pointer_lent`).
        static void _drag_pointer_back(_interaction_t *interaction)
        {
            if (interaction->drag.pointer_lent)
            {
                interaction->pointer = interaction->drag.own_pointer;
                interaction->pointer_inside = interaction->drag.own_inside;
                interaction->drag.pointer_lent = false;
            }
        }

        // **A member's view is of one drag** (`_drag_t::session`), asked as its resolve begins: a
        // view of a drag the group's record no longer names - stopped in another window's resolve,
        // and the next perhaps begun there, before this one resolved again - is let go as a stop
        // lets it go, its pointer given back and nothing kept but what a frame last showed. Left,
        // it is the next drag's: a place `away` from this window for the whole of it, a dwell's
        // clock already run.
        static void _drag_view_follow(_context_t *state)
        {
            _interaction_t *interaction = &state->interaction;
            uint64_t session = _drag_record(state)->session;
            if (interaction->drag.session == session)
            {
                return;
            }
            _drag_pointer_back(interaction);
            uint64_t shown = interaction->drag.shown;
            interaction->drag = {};
            interaction->drag.shown = shown;
            interaction->drag.session = session;
        }

        // A held drag that crosses windows is followed by `application`'s records of where it is,
        // queued in the order they stand among the events. **The window that holds it** hears
        // only whether the place is in it - its own events say where - and a release there with
        // the place elsewhere is that window's to decide (`_release`). **Every other window** is
        // under a drag held elsewhere: the record's point is the pointer
        // while the place is in it, nothing of it is hot, and a release record is a drop it
        // decides by its own resolve against its own last frame - or, where its declarations have
        // not yet seen the drag, publishes there for a frame first. A record of a drag that is
        // over, or of another, is nothing.
        static void _drag_place_follow(_resolve_t *resolve, const _queued_event_t *queued)
        {
            _context_t *state = resolve->state;
            _interaction_t *interaction = &state->interaction;
            _group_drag_t *drag = _drag_record(state);
            if (!_drag_flying(state) || queued->place_session != drag->session)
            {
                return;
            }
            bool release = queued->place_kind == 1 + (uint32_t)application::_drag_place_kind_t::release;
            if (_drag_owned(state))
            {
                interaction->drag.away = !queued->place_inside;
                interaction->drag.elsewhere = queued->place_other;
                return;
            }
            if (!interaction->drag.pointer_lent)
            {
                interaction->drag.own_pointer = interaction->pointer;
                interaction->drag.own_inside = interaction->pointer_inside;
                interaction->drag.pointer_lent = true;
            }
            interaction->pointer = _window_pixels(state, queued->event.x, queued->event.y);
            interaction->pointer_inside = queued->place_inside;
            if (!queued->place_inside)
            {
                _drag_pointer_back(interaction); // left this window: what its own events last said is what the OS goes on from
            }
            _rehit(resolve);
            if (!release || interaction->drag.drop_pending)
            {
                return;
            }
            drag->released = true;
            if (_drag_is_answered(resolve))
            {
                uint32_t operation = 0;
                _drop(resolve, _drag_where(resolve), &operation);
                _drag_stop(state, operation, resolve->drag_answered, true);
                return;
            }
            interaction->drag.drop_pending = true;
            interaction->drag.drop_point = interaction->pointer;
            interaction->drag.drop_placed = true;
        }

        // **A cancel, from any window of the group**: Escape there, or
        // `drag_cancel` through its builder. In the window that began the drag its source is told
        // at once and its gesture goes, as ever; in any other the session ends through its cancel
        // and the source is told by its own window's next resolve, whose gesture still holding the
        // drag is let go there with nothing said.
        static void _drag_cancel_here(_resolve_t *resolve)
        {
            _context_t *state = resolve->state;
            if (!_drag_owned(state))
            {
                _drag_stop(state, 0, resolve->drag_answered, false, true);
                return;
            }
            _report_drag_end(resolve, _drag_source_here(state), 0);
            bool carried = _drag_carried(state); // asked before the session ends, which can no longer say
            if (carried || _drag_held(state))
            {
                _drag_stop(state, 0, resolve->drag_answered, false, true);
            }
            if (!carried)
            {
                _release_gesture(resolve);
            }
        }

        // **What became of a drag this window began, decided in another**,
        // told to its source here, the first time this window's resolve runs after the decision:
        // `drag_ended` and the operation, and `released` with the gesture's button where it was
        // let go or put down rather than cancelled. A gesture still holding it - its button not yet
        // up in this window's events, the decision having been made first - is over with nothing
        // said, and the release that follows lands on nothing. And a put-down refused there:
        // `drag_refused`, the drag going on.
        static void _drag_told(_resolve_t *resolve)
        {
            _context_t *state = resolve->state;
            _drag_outcome_t *outcome = &state->interaction.outcome;
            if (outcome->session)
            {
                item_t *source = _result(resolve, outcome->source);
                if (source)
                {
                    source->drag_ended = true;
                    source->drop_operation = outcome->operation;
                    if (outcome->released)
                    {
                        source->released = true;
                        source->button = outcome->button;
                    }
                    source->drag_started = source->drag_started || outcome->start_pending; // picked up and ended elsewhere before this window said its start: both, in one frame, as one window says them
                }
                if (state->interaction.held_session == outcome->session)
                {
                    _gesture_over(state);
                }
                *outcome = {};
            }
            _group_drag_t *drag = _drag_record(state);
            if (drag->refused && _drag_owned(state))
            {
                item_t *source = _result(resolve, drag->source);
                if (source)
                {
                    source->drag_refused = true;
                }
                drag->refused = false;
            }
        }

        // The nearest item the element stands in - not the element itself - that takes the keyboard,
        // inside the tree the element is in: where a press on something that takes none gives it.
        // 0 where nothing round it takes one.
        static uint64_t _focusable_ancestor(const _frame_t *frame, uint32_t element)
        {
            uint32_t node = element;
            while (node && frame->elements[node].root != node)
            {
                node = frame->elements[node].parent;
                const _item_record_t *record = _frame_item(frame, node);
                if (_item_is_focusable(record))
                {
                    return record->id;
                }
            }
            return 0;
        }

        // **Whose a press of `button` at an element is** (item_options_t::enclosed_buttons): the item
        // under the pointer where it takes the button, else the nearest item round it - inside the
        // tree it stands in, never out of its layer - that takes the button for a press inside it,
        // else the item under the pointer, which then takes nothing. An element index, 0 for none, and
        // `*taken` (where asked) whether the press is that item's to take - said here, never inferred from
        // which element came back. One function for the press and for the release that asks whether the
        // button came up over the item it pressed. **A hover-only item is as if it were not hit**:
        // the press is resolved from the nearest enabled item round it that is not hover-only, by
        // the same rule, as a press on that item's own ground - and is nobody's where there is none,
        // never the hover-only item's.
        static uint32_t _press_element(const _frame_t *frame, uint32_t element, uint32_t button, bool *taken)
        {
            if (taken)
            {
                *taken = false;
            }
            const _item_record_t *record = element ? _frame_item(frame, element) : nullptr;
            if (record && record->options.hover_only)
            {
                uint32_t node = element;
                element = 0;
                // Enabled by the scope's own rule: a box's `disabled` is its descendants' too, so a hover-only item
                // that is hit has nothing disabled round it. An item with no id is passed over, as the hit walk
                // passes it.
                while (frame->elements[node].root != node)
                {
                    node = frame->elements[node].parent;
                    const _item_record_t *round = _frame_item(frame, node);
                    if (round && round->id && !round->options.hover_only)
                    {
                        element = node;
                        break;
                    }
                }
                if (!element)
                {
                    return 0;
                }
                record = _frame_item(frame, element);
            }
            if (!record || (_accepted_buttons(record) & button))
            {
                if (taken)
                {
                    *taken = record != nullptr;
                }
                return element;
            }
            // Outward to an item that takes the button for a press inside it - never a hover-only one: a press is never
            // a hover-only item's, here as in the step-out above, so its `enclosed_buttons` take nothing.
            for (uint32_t node = element; frame->elements[node].root != node;)
            {
                node = frame->elements[node].parent;
                const _item_record_t *round = _frame_item(frame, node);
                if (round && !round->disabled && !round->options.hover_only && (round->options.enclosed_buttons & button))
                {
                    if (taken)
                    {
                        *taken = true;
                    }
                    return node;
                }
            }
            return element;
        }

        static void _press(_resolve_t *resolve, uint32_t button, vector2_t position, uint32_t modifiers)
        {
            PYCO_UNUSED(modifiers);
            _context_t *state = resolve->state;
            _interaction_t *interaction = &state->interaction;
            const _frame_t *frame = resolve->previous;
            if (interaction->active_button)
            {
                return; // a button is already down: the gesture it started owns the pointer until it ends
            }
            // The core's own uses of a press come first, and each stops there: `_press_use`
            // says which, and here it is carried out.
            switch (_press_use(resolve))
            {
            case _press_use_t::pick:
                _inspector_pick(state, frame, _pick_target(resolve, position)); // the press was for picking: it reaches nothing else
                return;
            case _press_use_t::dismiss:
                _dismiss_layers(resolve, position, true); // the press closed a layer and stops there
                return;
            case _press_use_t::track:
                _press_track(resolve, resolve->hit, position);
                interaction->active_button = button;
                return;
            case _press_use_t::none:
                break;
            }
            _hit_t hit = resolve->hit; // as the question left it: under the pointer as things stand now
            // the item the press is for: the one under the pointer, or the item round it that takes
            // a press of this button inside it (enclosed_buttons) - which is then pressed as if on
            // its own ground, the keyboard following it
            bool taken = false;
            uint32_t pressed = _press_element(frame, hit.element, button, &taken);
            const _item_record_t *record = pressed ? _frame_item(frame, pressed) : nullptr;

            // **A carried drag's put-down**: the next press of the left button,
            // at the pointer - after the core's own uses of a press, above, which spend it and put
            // nothing down, and before any item's. The press is the drag's whole: no item is
            // pressed by it, nothing becomes active, the release that follows clicks nothing, and
            // it breaks the run of clicks, or pick up, put back, pick up inside the interval is a
            // double click on the slot. One that took nothing does not move the keyboard either;
            // one that was taken or put back moves it as any press does. **The other buttons are
            // not the drag's**: they press what they would have pressed - which is the gesture
            // beside a carry that "held" in the session is for.
            bool put_down = button == POINTER_BUTTON_LEFT && _drag_carried(state);
            if (put_down)
            {
                _put_down_t outcome = _put_down(resolve, true, false);
                interaction->last_click_id = 0;
                interaction->last_click_count = 0;
                if (outcome == _put_down_t::unasked || outcome == _put_down_t::refused)
                {
                    return;
                }
            }

            // focus follows the press: onto a focusable item, off everything else unless the
            // item or the context asked to keep it - and a press a layer swallowed (a modal's
            // dimmer, a popup's own body) leaves it where it was
            if (record && _item_is_focusable(record))
            {
                interaction->focused = record->id;
                interaction->show_focus = false; // a click never shows the ring
            }
            else if (!record && (hit.blocked || hit.inside_layer))
            {
                return;
            }
            // A press **inside a floating layer** never blurs by itself: the layer's own rules
            // say what happens to the keyboard, and a layer that took none
            // (layer_focus_t::leave, and every popup by default) must not take one away either.
            // Without this the calendar behind a date field closed itself the moment its month
            // button was pressed - a non-focusable item, so the press blurred the field's
            // segments, and the field closes its picker when it loses the keyboard. Focus still
            // moves onto a focusable item inside the layer, which is the branch above.
            // **Where a press would take the keyboard away, it goes to the nearest item the pressed
            // one stands in that takes the keyboard** - the browser's rule: a press
            // on a chart, a label that scrubs or a divider inside a dock's panel gives the keyboard to
            // the panel, where it took it from everything. Only the blur changes. A press that hits no
            // item at all still blurs, one on a `no_blur` item or inside a layer is the branch above,
            // and one on a scrollbar's track never comes here - it is spent before (`_press_use_t::
            // track`), so a press on another panel's bar scrolls it and leaves its keyboard where it
            // was, as on macOS.
            else if (!state->no_blur_on_click_outside && !(record && record->options.no_blur) && !hit.inside_layer)
            {
                interaction->focused = record ? _focusable_ancestor(frame, pressed) : 0;
                interaction->show_focus = false;
            }

            if (put_down || !record || !taken)
            {
                return;
            }
            item_t *result = _result(resolve, record->id);
            interaction->active = record->id;
            interaction->active_button = button;
            interaction->repeat_time = resolve->time + REPEAT_DELAY;
            interaction->drag_total = {};
            // **An item's drag is its left button's, unless it says which buttons drag.** This is
            // the one place a gesture is armed - the bare one, the one re-keyed onto another
            // element and the payload's, a source having set `drag` at its declaration - so it is
            // the one place the button is asked. A press by a button the item takes and does not
            // drag by goes on as the item's press and nothing more: held, with its `button`, the
            // one gesture at a time that any press is, and at its release a click by the rule an
            // item that does not drag has always had.
            if (record->options.drag && (_drag_buttons(record) & button))
            {
                interaction->drag_pending = true;
                interaction->drag_source = record->id;
                interaction->drag_id = record->options.drag_target ? record->options.drag_target : record->id;
            }
            // The run of clicks is counted at the **press**, which is where every platform counts
            // it (AppKit's clickCount is on the mouse-down) and where a code editor needs it: the
            // second press of a double click takes the word and the drag that follows extends by
            // words, long before the release. Counted at the release it was always 1 on the press
            // that mattered, and only a synthetic click - a press and a release in one frame -
            // ever saw it otherwise. Its distance is the hand's, the window's points at any zoom.
            bool inside = fabsf(position.x - interaction->last_click_position.x) <= DOUBLE_CLICK_DISTANCE * resolve->scale &&
                          fabsf(position.y - interaction->last_click_position.y) <= DOUBLE_CLICK_DISTANCE * resolve->scale;
            bool soon = resolve->time - interaction->last_click_time <= DOUBLE_CLICK_INTERVAL;
            if (button == POINTER_BUTTON_LEFT)
            {
                bool continued = interaction->last_click_id == record->id && soon && inside;
                interaction->last_click_count = continued ? interaction->last_click_count + 1 : 1;
                interaction->last_click_id = record->id;
                interaction->last_click_time = resolve->time;
                interaction->last_click_position = position;
            }
            if (result)
            {
                result->pressed = true;
                result->button = button;
                result->click_count = button == POINTER_BUTTON_LEFT ? interaction->last_click_count : 0;
            }
        }

        static void _release(_resolve_t *resolve, uint32_t button, vector2_t position)
        {
            _context_t *state = resolve->state;
            _interaction_t *interaction = &state->interaction;
            if (interaction->active_button != button)
            {
                return;
            }
            if (interaction->track_id)
            {
                interaction->track_id = 0;
                interaction->active_button = 0;
                return;
            }
            uint64_t active = interaction->active;
            if (!active)
            {
                interaction->active_button = 0;
                return;
            }
            // **Let go over another window of the group**: `application` has
            // told the window the drag is in that its button came up there, and that window's
            // resolve decides the drop, against its own frame. Here the gesture is over and nothing
            // is said: its source hears what became of the drag when it has been decided, and no
            // click of anything comes of the release.
            _group_drag_t *held = _drag_record(state);
            if (interaction->dragging && interaction->held_session && interaction->held_session == held->session && _drag_owned(state) && interaction->drag.elsewhere)
            {
                held->released = true; // (the window it went to may have said so first, having resolved first)
                _rehit(resolve);
                _release_gesture(resolve);
                return;
            }
            item_t *result = _result(resolve, active);
            _rehit(resolve);
            _hit_t hit = resolve->hit;
            // over the item it pressed: where a press of this button there would be its again - the
            // item itself, or one inside it it took the press for (enclosed_buttons)
            uint32_t released_on = _press_element(resolve->previous, hit.element, button, nullptr);
            bool over = released_on && resolve->previous->elements[released_on].id == active;
            if (result)
            {
                result->released = true; // the button came up: what tells a drag let go from one cancelled
                result->button = button; // ... and which: the gesture's button through the frame that reports its end, as a drag's bytes are kept
            }
            // **A payload drag's drop does not need its source.** The payload is a copy and the
            // gesture is the pointer's, so a source that is no longer declared - it has no slot to
            // be told `released` in - changes nothing about where the drag lands: the walk, the
            // drop and the session's end are the same, and the source hears what became of it only
            // if it has a slot this frame (`_report_drag_end`).
            // **Only the payload this gesture holds**: a carried one is put down, not
            // let go, and a bare gesture's release beside it - the right button's - drops nothing.
            if (interaction->dragging && _drag_held(state))
            {
                uint32_t operation = 0;
                _drop_answer_t answer = _drop(resolve, _drag_where(resolve), &operation); // over its own source, for one that says `put_back`, is let go with nothing taking it
                _report_drag_end(resolve, _drag_source_here(state), operation, answer == _drop_answer_t::own_source);
                _drag_stop(state, operation, resolve->drag_answered, true); // let go, over whatever took it or nothing (drag_payload_t::released)
            }
            else if (result && interaction->dragging)
            {
                _report_drag_end(resolve, interaction->drag_id, 0);
            }
            else if (result && over)
            {
                if (button == POINTER_BUTTON_LEFT)
                {
                    result->clicked = true;
                    result->activated = true;
                    // The run of clicks, not a pair: a third and a fourth press that keep
                    // coming inside the interval and the distance are 3 and 4, which is what
                    // every platform reports and what a code editor's triple click needs.
                    // Counted at the press (above); the release reports the run it ends. Two
                    // is still a double click, so nothing that reads that flag changes.
                    result->click_count = interaction->last_click_count;
                    result->double_clicked = interaction->last_click_count == 2;
                }
                else if (button == POINTER_BUTTON_RIGHT)
                {
                    result->right_clicked = true;
                }
                else if (button == POINTER_BUTTON_MIDDLE)
                {
                    result->middle_clicked = true;
                }
            }
            _release_gesture(resolve);
        }

        // ---- key routing ---------------------------------------------------------------------

        static bool _chord_matches(chord_t chord, application::key_t key, uint32_t modifiers)
        {
            if (chord.key != key)
            {
                return false;
            }
            return chord.modifiers == MODIFIER_ANY || chord.modifiers == modifiers;
        }

        // Which of an item's chord lists is asked: `keys` on the focus walk and for the top items, `focus_keys` of the
        // focused item alone, `hot_keys` of the hot item.
        enum class _chord_list_t : uint32_t
        {
            keys,
            focus_keys,
            hot_keys,
        };

        static bool _declares_chord(const _item_record_t *record, _chord_list_t list, application::key_t key, uint32_t modifiers)
        {
            const chord_t *chords = record->options.keys;
            uint32_t count = record->options.key_count;
            switch (list)
            {
            case _chord_list_t::keys:
                break;
            case _chord_list_t::focus_keys:
                chords = record->options.focus_keys;
                count = record->options.focus_key_count;
                break;
            case _chord_list_t::hot_keys:
                chords = record->options.hot_keys;
                count = record->options.hot_key_count;
                break;
            }
            for (uint32_t chord_index = 0; chord_index < count; chord_index++)
            {
                if (_chord_matches(chords[chord_index], key, modifiers))
                {
                    return true;
                }
            }
            return false;
        }

        bool _menu_role_takes(context_t context, application::menu_role_t role)
        {
            _context_t *state = _context(context);
            chord_t chord = {};
            if (!_menu_role_chord(role, &chord))
            {
                return true; // no Edit role: not the ui's to say
            }
            const _frame_t *frame = state && !state->frame_open ? _last_ended(state) : nullptr; // the last frame, between frames
            uint64_t focused = state ? state->interaction.focused : 0;
            uint32_t element = frame && frame->ended && focused ? _id_set_find(&frame->ids, focused) : 0;
            const _item_record_t *record = element ? _frame_item(frame, element) : nullptr;
            return record && (_declares_chord(record, _chord_list_t::keys, chord.key, chord.modifiers) || _declares_chord(record, _chord_list_t::focus_keys, chord.key, chord.modifiers));
        }

        // A press a key event, and the held pad direction's one repeat a resolve: the room the resolve had.
        static void _route_to(_resolve_t *resolve, uint64_t id, application::key_t key, uint32_t modifiers, bool repeat)
        {
            list_push_reserved(&resolve->routed) = {id, {key, modifiers, repeat}};
        }

        // The three keys that activate the focused item, and that put a carried payload down on
        // it: Enter - which is what the pad's south is by the time it gets here - keypad Enter
        // and Space.
        static bool _is_put_down_key(application::key_t key)
        {
            return key == application::key_t::enter || key == application::key_t::space || key == application::key_t::keypad_enter;
        }

        // A layer that holds back what is beneath it now (_layer_blocks_beneath), among those the
        // input reaches.
        static bool _holds_back(const _resolve_t *resolve, uint32_t layer_index)
        {
            const _root_layer_t *layer = &resolve->previous->root_layers[layer_index];
            return layer_index && _layer_in_reach(resolve->closed, layer, layer_index) && _layer_blocks_beneath(layer->kind);
        }

        // The root of the topmost layer that holds back what is beneath it, in the hit test's order;
        // 0 for none.
        static uint32_t _holding_root(const _resolve_t *resolve)
        {
            const _frame_t *frame = resolve->previous;
            for (uint32_t position = frame->root_layer_count; position > 1; position--)
            {
                uint32_t layer_index = resolve->order[position - 1];
                if (_holds_back(resolve, layer_index))
                {
                    return frame->root_layers[layer_index].element;
                }
            }
            return 0;
        }

        // Where a chord's walk out from `element` through `parent` ends: the first root on the way of
        // a layer that holds back what is beneath it, whose declarer is beneath it; 0 for none.
        static uint32_t _walk_end(const _resolve_t *resolve, uint32_t element)
        {
            const _frame_t *frame = resolve->previous;
            for (uint32_t node = element; node; node = frame->elements[node].parent)
            {
                if (frame->elements[node].root == node && _holds_back(resolve, _layer_index(frame, node)))
                {
                    return node;
                }
            }
            return 0;
        }

        // Innermost first: the focused item's own chords and its Enter / Space activation, then
        // each ancestor's, outward - which is why a combo's list inside a dialog takes Escape
        // before the dialog does - then the hot item's hot keys. **The walk ends at a modal**:
        // a floating root keeps its declarer as its parent, so from a dialog's button
        // the walk went on into the app's global accelerators behind it - a save behind a "Save
        // changes?" sheet. It ends at the first root on the way that holds back what is beneath it,
        // and an item focused beneath the topmost such layer - an app's own `focus` puts it anywhere
        // - is routed as with nothing focused: neither its chords nor its activation. A hot item
        // beneath it hears no hot key.
        static bool _route_key(_resolve_t *resolve, const _key_press_t &press)
        {
            _context_t *state = resolve->state;
            const _frame_t *frame = resolve->previous;
            uint64_t focused = state->interaction.focused;
            uint32_t start = focused ? _id_set_find(&frame->ids, focused) : 0;
            uint32_t end = start ? _walk_end(resolve, start) : 0;
            if (start && end != _holding_root(resolve))
            {
                start = 0; // beneath what holds the keys back
            }
            if (!start)
            {
                // nothing focused: the outermost items of the innermost layer that owns the
                // keyboard, else of the frame - where an app declares its global accelerators
                list_t<uint32_t> top = {};
                list_init(&top, resolve->allocator, 8);
                if (!_collect_top_items(frame, _focus_default_scope(state, frame), &top))
                {
                    return false; // said: the chord goes to none
                }
                for (uint32_t top_index = 0; top_index < top.length; top_index++)
                {
                    const _item_record_t *record = _frame_item(frame, top.data[top_index]);
                    if (record && !record->disabled && record->id && _declares_chord(record, _chord_list_t::keys, press.key, press.modifiers)) // `keys` alone: a top item's `focus_keys` are never its while it is not focused
                    {
                        _route_to(resolve, record->id, press.key, press.modifiers, press.repeat);
                        return true;
                    }
                }
            }
            // **Enter, Space or south arriving at the focused item - as its chord, an ancestor's
            // or its activation - writes the hand**: the person acted on the
            // cursor. Not where the keyboard's two are typing - the focus on an item that takes
            // text as its value - and not a repeat, which does nothing new.
            bool acts = _is_put_down_key(press.key) && !press.repeat && (press.pad || !_focus_takes_value(resolve));
            for (uint32_t node = start; node; node = node == end ? 0 : frame->elements[node].parent)
            {
                const _item_record_t *record = _frame_item(frame, node);
                if (!record || record->disabled || !record->id)
                {
                    continue;
                }
                // its `focus_keys` only where it is the focused item itself - never an ancestor's
                bool declared = _declares_chord(record, _chord_list_t::keys, press.key, press.modifiers) ||
                                (record->id == focused && _declares_chord(record, _chord_list_t::focus_keys, press.key, press.modifiers));
                if (declared)
                {
                    if (acts)
                    {
                        _hand(resolve, true);
                    }
                    _route_to(resolve, record->id, press.key, press.modifiers, press.repeat);
                    return true;
                }
                bool activation = record->id == focused && !record->options.no_activation_keys && press.modifiers == 0 && _is_put_down_key(press.key);
                if (activation)
                {
                    item_t *result = _result(resolve, record->id);
                    if (result && !press.repeat)
                    {
                        result->activated = true; // the press activates, the OS repeating it under a held finger does not: holding Enter on Delete must delete once
                    }
                    if (acts)
                    {
                        _hand(resolve, true);
                    }
                    _route_to(resolve, record->id, press.key, press.modifiers, press.repeat);
                    return true;
                }
            }
            // The hot item's hot keys, under the same rule: `hot` is not taken again while the pointer rests, so the item
            // under it as a modal opened stays hot beneath the modal - and heard nothing there.
            uint64_t hot = state->interaction.hot;
            const _item_record_t *hot_record = _record_of(resolve, hot);
            if (hot_record && _walk_end(resolve, hot_record->element) == _holding_root(resolve) && _declares_chord(hot_record, _chord_list_t::hot_keys, press.key, press.modifiers))
            {
                _route_to(resolve, hot_record->id, press.key, press.modifiers, press.repeat);
                return true;
            }
            return false;
        }

        // Escape closes the innermost layer that says it should, once nothing deeper consumed it.
        static bool _escape_layer(_resolve_t *resolve)
        {
            _context_t *state = resolve->state;
            const _frame_t *frame = resolve->previous;
            for (uint32_t position = frame->root_layer_count; position > 1; position--)
            {
                uint32_t layer_index = resolve->order[position - 1];
                if (!layer_index || resolve->closed[layer_index])
                {
                    continue;
                }
                _layer_state_t *layer = _layer(state, frame->root_layers[layer_index].layer);
                if (!layer || !_layer_closes_on_escape(layer))
                {
                    continue;
                }
                _layer_close(state, layer->id, true);
                _mark_closed(resolve);
                return true;
            }
            return false;
        }

        // The menu layer the keyboard is in: the focused element's, or with nothing focused the
        // innermost layer that owns the keyboard, when that is a menu.
        static const _layer_state_t *_menu_around_focus(_resolve_t *resolve)
        {
            _context_t *state = resolve->state;
            const _frame_t *frame = resolve->previous;
            uint64_t focused = state->interaction.focused;
            uint32_t element = focused ? _id_set_find(&frame->ids, focused) : 0;
            uint32_t root = element ? frame->elements[element].root : _focus_default_scope(state, frame);
            uint32_t layer_index = root ? _layer_index(frame, root) : 0;
            if (!layer_index)
            {
                return nullptr;
            }
            const _layer_state_t *layer = _layer(state, frame->root_layers[layer_index].layer);
            return layer && layer->options.kind == layer_kind_t::menu ? layer : nullptr;
        }

        // True when the press was taken by something: an item (it is in `routed`) or the core
        // itself - Tab moving focus, Escape closing a layer, an arrow walking a menu.
        static bool _route_press(_resolve_t *resolve, const _key_press_t &press)
        {
            _context_t *state = resolve->state;
            const _frame_t *frame = resolve->previous;
            if (_route_key(resolve, press))
            {
                state->interaction.wants_keyboard = true;
                return true;
            }
            if (press.key == application::key_t::escape && _escape_layer(resolve))
            {
                state->interaction.wants_keyboard = true;
                return true;
            }
            // **What moves the cursor writes the hand** - Tab, a menu's arrows,
            // spatial navigation - whether or not the cursor had anywhere to go: the person
            // reached for it. An arrow an item took as its own chord, above, did not get here and
            // writes nothing: it may be nudging something else.
            if (press.key == application::key_t::tab)
            {
                _hand(resolve, true);
                _focus_move(state, frame, (press.modifiers & application::MODIFIER_SHIFT) == 0, resolve->allocator);
                state->interaction.wants_keyboard = true;
                return true;
            }
            // inside a menu the arrows walk its rows: Up / Down between the tab stops, Home /
            // End to the ends, Left back out of a submenu; Right is the row's own chord
            const _layer_state_t *menu = _menu_around_focus(resolve);
            if (menu)
            {
                bool vertical = press.key == application::key_t::up || press.key == application::key_t::down;
                bool ends = press.key == application::key_t::home || press.key == application::key_t::end;
                if (vertical || ends)
                {
                    _hand(resolve, true);
                    if (ends)
                    {
                        state->interaction.focused = 0; // from nothing, the first or the last
                    }
                    _focus_move(state, frame, press.key == application::key_t::down || press.key == application::key_t::home, resolve->allocator);
                    state->interaction.wants_keyboard = true;
                    return true;
                }
                if (press.key == application::key_t::left && menu->parent)
                {
                    const _layer_state_t *parent = _layer(state, menu->parent);
                    if (parent && parent->options.kind == layer_kind_t::menu)
                    {
                        _layer_close(state, menu->id, true);
                        _mark_closed(resolve);
                        state->interaction.wants_keyboard = true;
                        return true;
                    }
                }
            }
            bool arrow = press.key == application::key_t::left || press.key == application::key_t::right || press.key == application::key_t::up || press.key == application::key_t::down;
            if (arrow && state->spatial_navigation)
            {
                _hand(resolve, true); // at the edge of a grid too, where it moves nothing
                if (_focus_spatial(state, frame, press.key, resolve->allocator))
                {
                    state->interaction.wants_keyboard = true;
                    return true;
                }
            }
            return false;
        }

        // The inspector's chord wins over everything - it is the one key a person presses when
        // the UI is already misbehaving - and every other press is recorded for its Input pane:
        // which item took it, or that the core did (Tab moved focus, Escape closed a layer).
        // -> what became of it, which the caller needs for one thing: a keystroke that was
        // consumed as a chord must not also type. On macOS Option+letter produces a character
        // (Option+Z is an omega), and SDL delivers that text_input right after the key_down; an
        // editor that binds Option+Z to a command would otherwise carry it out *and* insert the
        // omega. A native app never types a bound shortcut, and neither does this.
        static _key_fate_t _resolve_key(_resolve_t *resolve, const _key_press_t &press)
        {
            _context_t *state = resolve->state;
            if (_inspector_shortcut(state, press.key, press.modifiers))
            {
                state->interaction.wants_keyboard = true;
                return _key_fate_t::core;
            }
            // **Escape is a payload drag's before any item or layer hears it** - the drag is the
            // innermost thing in play - and the pad's east with it, which reaches here as Escape.
            // The source is told it ended with nothing taking it, the gesture and the session go,
            // and the release when the button comes up lands on nothing. A bare gesture's Escape
            // is still its item's own: an authoring editor puts a cancelled drag back with it.
            // **In any window of the group**: the keyboard may be in either, and a
            // cancel that worked in one of them only would sometimes do nothing. A carried one is
            // held by nothing, so the session alone ends: a gesture running beside it - the right
            // button's - goes on, and its item hears no Escape, which was the drag's.
            bool held_elsewhere = _drag_held_elsewhere(state) && !_drag_let_go(state);                                    // (let go there already: its drop is being decided there)
            if (press.key == application::key_t::escape && (_drag_held(state) || _drag_carried(state) || held_elsewhere)) // (a drag from another application is the OS's to cancel: its Escape reaches this window as a complete)
            {
                _drag_cancel_here(resolve);
                state->interaction.wants_keyboard = true;
                _inspector_log_key(state, press.key, press.modifiers, press.repeat, 0, _key_fate_t::core);
                return _key_fate_t::core;
            }
            // **A carried payload is put down by Enter, keypad Enter or Space**
            // - Enter being also what the pad's south is by here - on the focused item, wherever
            // the pointer lies and whatever modifiers are held, since they pick the operation as
            // they do at a release. Taken before any item's chords, as Escape is, the drag being
            // the innermost thing in play; consumed whether or not anything took it; it activates
            // nothing and types nothing. **The key writes the hand first** - the focus, as the
            // activation it would have been - and the put-down is then asked at the place. With
            // nothing focused it arrives at no item and writes nothing: consumed all the same,
            // asked nowhere, refused. A repeat does nothing and writes nothing: Enter held a
            // moment longer than a tap would otherwise put back what it had just picked up.
            // **Not the keyboard's two while the focus is on an item that takes text as its
            // value**: a thing picked up with a click is not put down by the first space typed
            // into a search box. The pad's south still puts down there.
            if (_is_put_down_key(press.key) && _drag_carried(state) && (press.pad || !_focus_takes_value(resolve)))
            {
                _interaction_t *interaction = &state->interaction;
                if (!press.repeat)
                {
                    bool somewhere = interaction->focused && _id_set_has(&resolve->previous->ids, interaction->focused);
                    if (somewhere)
                    {
                        _hand(resolve, true);
                    }
                    _put_down(resolve, somewhere, true);
                }
                interaction->wants_keyboard = true;
                _inspector_log_key(state, press.key, press.modifiers, press.repeat, 0, _key_fate_t::core);
                return _key_fate_t::core;
            }
            uint32_t routed_before = resolve->routed.length;
            bool taken = _route_press(resolve, press);
            uint64_t consumer = resolve->routed.length > routed_before ? resolve->routed.data[routed_before].id : 0;
            _key_fate_t fate = consumer ? _key_fate_t::item : (taken ? _key_fate_t::core : _key_fate_t::unconsumed);
            _inspector_log_key(state, press.key, press.modifiers, press.repeat, consumer, fate);
            return fate;
        }

        // ---- the gamepad ------------------------------------------------------------------
        // The whole of it is: **a pad press is a keystroke**. South is Enter, east is Escape and
        // the four directions are the four arrows, put through `_resolve_key` exactly as a key
        // is - so a focused slider steps, a menu walks its rows, a dialog's primary action fires,
        // `no_activation_keys` opts out and a text field is not activated, none of which any
        // component had to be told about. That is what "a component never learns a pad exists"
        // buys, and it is why there is one mechanism here and not a second routing table for
        // three buttons. `pad_buttons` is the exception below, because north, west, the shoulders
        // and start have no key twin to be.

        static application::key_t _pad_key(application::gamepad_button_t button)
        {
            switch (button)
            {
            case application::gamepad_button_t::south:
                return application::key_t::enter;
            case application::gamepad_button_t::east:
                return application::key_t::escape;
            case application::gamepad_button_t::dpad_left:
                return application::key_t::left;
            case application::gamepad_button_t::dpad_right:
                return application::key_t::right;
            case application::gamepad_button_t::dpad_up:
                return application::key_t::up;
            case application::gamepad_button_t::dpad_down:
                return application::key_t::down;
            default:
                return application::key_t::none;
            }
        }

        static bool _pad_is_direction(application::key_t key)
        {
            return key == application::key_t::left || key == application::key_t::right ||
                   key == application::key_t::up || key == application::key_t::down;
        }

        // One of the focused item's own `pad_buttons`, innermost first and outward, as a chord in
        // `keys` is routed - and with none of `_route_key`'s three extras: there is no activation
        // branch (south is a key, above), no hot-item fallback, since a pad has no pointer and
        // therefore nothing hot, and no top items while nothing is focused, so a button pressed
        // then goes to no item.
        static bool _route_pad(_resolve_t *resolve, application::gamepad_button_t button)
        {
            _context_t *state = resolve->state;
            const _frame_t *frame = resolve->previous;
            uint64_t focused = state->interaction.focused;
            uint32_t start = focused ? _id_set_find(&frame->ids, focused) : 0;
            for (uint32_t node = start; node; node = frame->elements[node].parent)
            {
                const _item_record_t *record = _frame_item(frame, node);
                if (!record || record->disabled || !record->id)
                {
                    continue;
                }
                for (uint32_t index = 0; index < record->options.pad_button_count; index++)
                {
                    if (record->options.pad_buttons[index] != button)
                    {
                        continue;
                    }
                    item_t *result = _result(resolve, record->id);
                    if (result)
                    {
                        result->pad_button = button;
                        result->pad_pressed = true;
                    }
                    state->interaction.wants_keyboard = true;
                    state->interaction.wants_gamepad = true;
                    return true;
                }
            }
            return false;
        }

        // A direction, from the d-pad's edge or the stick's crossing: the matching arrow, put
        // through the key path. With nothing focused it puts a cursor on the page instead - what
        // every console menu does, and the rule a modal already uses for its first tab stop.
        static void _pad_navigate(_resolve_t *resolve, application::key_t direction, bool repeat)
        {
            _context_t *state = resolve->state;
            _interaction_t *interaction = &state->interaction;
            interaction->last_input = input_source_t::gamepad;
            // **A pad's direction always writes the hand**: whether or not the
            // cursor had anywhere to go, and whoever takes the arrow it becomes - the pad is the
            // cursor's device, where a keyboard's arrow an item takes for itself may be nudging
            // something else. And it is a hand on the pad: a carried drag that slept through lost
            // input wakes at it - the stick's direction is polled and is no event, so walking the
            // cursor with the stick alone would otherwise never run the dwell again.
            _hand(resolve, true);
            _drag_wake(resolve);
            if (!interaction->focused)
            {
                uint64_t first = _focus_first(resolve->previous, _focus_default_scope(state, resolve->previous), resolve->allocator);
                if (first)
                {
                    interaction->focused = first;
                    interaction->show_focus = true;
                    interaction->wants_keyboard = true;
                    interaction->wants_gamepad = true;
                    return;
                }
            }
            // A repeat says so, as a held key's does: an item reading the chord can tell a press
            // from the clock, and what walks the cursor cannot tell the two apart anyway.
            if (_resolve_key(resolve, {direction, 0, repeat, true}) != _key_fate_t::unconsumed)
            {
                interaction->wants_gamepad = true;
            }
            interaction->show_focus = true;
        }

        // Held: the direction repeats on the clock a held key does, and a release stops it only
        // when it is the direction still held - the stick may have latched another one meanwhile.
        static void _pad_direction(_resolve_t *resolve, application::key_t direction, bool pressed)
        {
            _interaction_t *interaction = &resolve->state->interaction;
            if (!pressed)
            {
                if (interaction->pad_direction == direction)
                {
                    interaction->pad_direction = application::key_t::none;
                }
                return;
            }
            interaction->pad_direction = direction;
            interaction->pad_repeat_time = resolve->time + REPEAT_DELAY;
            _pad_navigate(resolve, direction, false);
        }

        static void _pad_button(_resolve_t *resolve, application::gamepad_button_t button, bool pressed)
        {
            _context_t *state = resolve->state;
            _interaction_t *interaction = &state->interaction;
            interaction->last_input = input_source_t::gamepad;
            application::key_t key = _pad_key(button);
            if (!pressed)
            {
                if (_pad_is_direction(key))
                {
                    _pad_direction(resolve, key, false);
                }
                return;
            }
            // An item's own buttons first, so a row that declares north takes it before anything
            // else looks - the order `keys` are routed in.
            if (_route_pad(resolve, button))
            {
                return;
            }
            if (!state->gamepad_navigation)
            {
                return; // the pad moves nothing unless the app asked for it; `pad_buttons` still works
            }
            if (_pad_is_direction(key))
            {
                _pad_direction(resolve, key, true);
                return;
            }
            if (key == application::key_t::none)
            {
                return; // north, west, a shoulder: `pad_buttons` or nothing
            }
            // south and east, as Enter and Escape. With nothing focused, south puts the cursor on
            // the page rather than activating nothing - **and rather than putting down nothing**:
            // with something carried the first south gives the pad its cursor,
            // which is the cursor moving and so the hand is the focus, and the second puts down
            // on it.
            if (key == application::key_t::enter && !interaction->focused)
            {
                uint64_t first = _focus_first(resolve->previous, _focus_default_scope(state, resolve->previous), resolve->allocator);
                if (first)
                {
                    interaction->focused = first;
                    interaction->show_focus = true;
                    _hand(resolve, true);
                    interaction->wants_keyboard = true;
                    interaction->wants_gamepad = true;
                    return;
                }
            }
            if (_resolve_key(resolve, {key, 0, false, true}) != _key_fate_t::unconsumed)
            {
                interaction->wants_gamepad = true;
            }
            interaction->show_focus = true;
        }

        // The left stick, polled: there is no axis event on purpose, since a pad at rest would
        // fill the queue with jitter. The strongest of the connected pads drives, so a menu is
        // walked by whichever one a person picked up.
        static void _poll_stick(_resolve_t *resolve)
        {
            _context_t *state = resolve->state;
            _interaction_t *interaction = &state->interaction;
            float32_t axes[2] = {};
            if (!_stick_axes(state, _takes_gamepad(state), axes))
            {
                return;
            }
            const application::key_t DIRECTIONS[2][2] = {{application::key_t::left, application::key_t::right},
                                                         {application::key_t::up, application::key_t::down}};
            for (uint32_t axis = 0; axis < 2; axis++)
            {
                int32_t latched = _stick_direction(interaction->stick[axis], axes[axis]);
                if (latched == interaction->stick[axis])
                {
                    continue;
                }
                if (interaction->stick[axis] != 0)
                {
                    _pad_direction(resolve, DIRECTIONS[axis][interaction->stick[axis] > 0 ? 1 : 0], false);
                }
                interaction->stick[axis] = latched;
                if (latched != 0)
                {
                    _pad_direction(resolve, DIRECTIONS[axis][latched > 0 ? 1 : 0], true);
                }
            }
        }

        // Pointer motion, in order with the presses around it: the thumb being dragged follows,
        // a pending drag crosses its threshold, a running one accumulates its deltas.
        static void _motion(_resolve_t *resolve, vector2_t delta)
        {
            _context_t *state = resolve->state;
            _interaction_t *interaction = &state->interaction;
            resolve->motion.x += delta.x;
            resolve->motion.y += delta.y;
            if (interaction->track_id)
            {
                _drag_track(resolve, interaction->pointer);
            }
            if (!interaction->active)
            {
                return;
            }
            if (interaction->drag_pending || interaction->dragging)
            {
                interaction->drag_total.x += delta.x; // from the press, not from the threshold: the travel a scrub reads
                interaction->drag_total.y += delta.y;
            }
            if (interaction->drag_pending)
            {
                const _item_record_t *record = _record_of(resolve, interaction->drag_source);
                // The hand's distance: the window's points whatever zoom the item is in,
                // as the deltas it is summed from are.
                float32_t threshold = (record && record->options.drag_threshold > 0.0f ? record->options.drag_threshold : DRAG_THRESHOLD) * resolve->scale;
                float32_t travelled = interaction->drag_total.x * interaction->drag_total.x + interaction->drag_total.y * interaction->drag_total.y; // squared: the threshold is a distance, so a diagonal press must not cross it sooner
                if (travelled > threshold * threshold)
                {
                    interaction->drag_pending = false;
                    interaction->dragging = true;
                    item_t *result = _result(resolve, interaction->drag_id);
                    if (result)
                    {
                        result->drag_started = true;
                    }
                    // A payload makes the gesture a drag and drop, from this moment: the bytes are
                    // produced here, on the main thread, so no frame ever has a drag without them.
                    // Nothing to carry, or a drag already in flight, leaves it a bare gesture.
                    if (record && record->options.drag_source && _drag_start(state, record, resolve->allocator, false) && !resolve->drag_answered)
                    {
                        resolve->drag_answered = _drag_record(state)->session; // the first to begin under declarations that saw none
                    }
                    // **No capture is asked for.** A ui gesture is a held button, and SDL holds
                    // the pointer for exactly as long as one is held (SDL_HINT_MOUSE_AUTO_CAPTURE,
                    // on by default, re-evaluated at every button edge) - to the window the
                    // pointer is in, whatever has the keyboard focus. Asking again through
                    // capture_mouse added nothing where it was granted and was refused exactly where
                    // the automatic capture is not - a hidden window, a window that takes no
                    // focus, a click-through press into an inactive one - which every self-test's
                    // drag logged as "No window has focus".
                    // A rule "capture only with the focus" would be a copy of SDL's with a
                    // precondition SDL's own does not have.
                    if (handle_is_valid(state->window.handle))
                    {
                        if (record && record->options.relative_pointer)
                        {
                            interaction->relative_restore = application::mouse_position(state->window);
                            application::set_mouse_relative(state->window, true);
                            application::show_cursor(false);
                            interaction->relative = true;
                        }
                    }
                }
            }
            if (interaction->dragging)
            {
                resolve->drag_delta.x += delta.x;
                resolve->drag_delta.y += delta.y;
            }
        }

        // ---- the whole resolve -----------------------------------------------------------------

        // Without a tree to resolve against (the first frame) the queue still moves the pointer.
        static void _drain_only(_context_t *state)
        {
            for (uint32_t event_index = 0; event_index < state->events.length; event_index++)
            {
                const application::event_t &event = state->events.data[event_index].event;
                switch (event.type)
                {
                case application::event_type_t::mouse_move:
                case application::event_type_t::mouse_down:
                case application::event_type_t::mouse_up:
                    state->interaction.pointer = _window_pixels(state, event.x, event.y);
                    state->interaction.pointer_inside = true;
                    break;
                case application::event_type_t::window_mouse_left:
                    state->interaction.pointer_inside = false;
                    break;
                default:
                    break;
                }
            }
            list_clear(&state->events);
            list_clear(&state->event_text);
        }

        // **What of the interaction the next frame's declaration reads**, folded: the settle
        // asks it twice a frame, either side of the resolve and either side of what lands at
        // `end`, and a difference is a frame owed - the state moved after this frame's
        // declaration could have read it, or before it and the picture it makes is not the one
        // that stood. Named by field, and **none of it is a clock's value**: what is hot, held
        // and focused, the track and the pinch, the gesture and its drag, a pad's direction and
        // the stick's latch, the layer table, and of a payload drag its session, its place, what
        // it is over, what it dwells on and whether it sleeps. A hover's time, a dwell's, a
        // repeat's and the edge scroll's two are their clocks' own to ask for: folded in here, a
        // drag resting over a tab would never rest. A layer's `declared` is declaration's own
        // word of the frame and its weight a clock's, and neither is in it. Nor is the wheel's
        // latch or its lock: read by the next wheel and by no declaration, and moved only by an
        // event - which is the first term already - or by the sweep of an element gone, which the
        // solved tree says.
        static uint64_t _interaction_fold(const _context_t *state)
        {
            const _interaction_t *interaction = &state->interaction;
            const _drag_t *drag = &interaction->drag;
            const _group_drag_t *record = _drag_record(state);
            uint64_t fold = 0;
            const uint64_t values[] = {
                interaction->hot,
                interaction->active,
                interaction->focused,
                interaction->track_id,
                interaction->pinch_id,
                interaction->drag_id,
                interaction->drag_source,
                interaction->os_drag,
                state->share->cancel_session,
                record->session,
                drag->place,
                drag->over,
                drag->hover,
                (uint64_t)interaction->active_button,
                (uint64_t)interaction->track_axis,
                (uint64_t)drag->over_operation,
                (uint64_t)(uint32_t)interaction->pad_direction,
                (uint64_t)(uint32_t)interaction->stick[0],
                (uint64_t)(uint32_t)interaction->stick[1],
                (uint64_t)((interaction->show_focus ? 1u << 0 : 0) | (interaction->pinching ? 1u << 1 : 0) | (interaction->drag_pending ? 1u << 2 : 0) | (interaction->dragging ? 1u << 3 : 0) |
                           (interaction->relative ? 1u << 4 : 0) | (interaction->over_track ? 1u << 5 : 0) | (state->share->hand_on_focus && state->share->hand_member == state->member ? 1u << 6 : 0) | (interaction->pointer_inside ? 1u << 7 : 0) |
                           (drag->inside ? 1u << 8 : 0) | (drag->on_focus ? 1u << 9 : 0) | (record->asleep ? 1u << 10 : 0) | (drag->drop_pending ? 1u << 11 : 0) | (record->session && drag->shown == record->session ? 1u << 12 : 0) |
                           (record->external ? 1u << 13 : 0)),
                (uint64_t)state->layers.length,
            };
            for (uint32_t index = 0; index < PYCO_COUNT_OF(values); index++)
            {
                fold = hash_combine(fold, values[index]);
            }
            for (uint32_t layer_index = 0; layer_index < state->layers.length; layer_index++)
            {
                const _layer_state_t *layer = &state->layers.data[layer_index];
                fold = hash_combine(fold, layer->id);
                fold = hash_combine(fold, layer->parent);
                fold = hash_combine(fold, (uint64_t)layer->order << 2 | (layer->leaving ? 1u : 0u) | (layer->pending_focus ? 2u : 0u));
            }
            return fold;
        }

        // **The settle's first term: the resolve did something**. Its queue
        // was not empty, or it moved state of its own with nothing in the queue - the pointer
        // re-hit against a tree that moved under it, a session that ended under the context, a
        // drop published for a frame. (An edge it made by itself - a held press's repeat, a
        // pad's - says so where it is made.) Input is resolved against the frame before and
        // read by this frame's declaration, so what this frame did about it - a request that
        // lands at `end`, a solve - is seen only by the frame after: that frame is asked for.
        static void _resolved_something(_context_t *state, bool had_input, uint64_t state_before)
        {
            if (had_input)
            {
                _frame_ask(state, 0.0f, FRAME_ASKED_INPUT, "input");
            }
            else if (_interaction_fold(state) != state_before)
            {
                _frame_ask(state, 0.0f, FRAME_ASKED_INPUT, "the resolve's own state");
            }
        }

        void _resolve_input(_builder_t *builder)
        {
            _context_t *state = builder->state;
            _interaction_t *interaction = &state->interaction;
            allocator_t *allocator = &builder->allocator;
            // **Every room the resolve writes, had before it changes anything**: refused, the frame begins
            // abandoned and nothing is resolved - no item answers, not last frame's either - and the events stay queued,
            // so the next frame resolves them: a frame late, none lost. The bounds: a press a key event and the held pad
            // direction's one repeat; the text the queue holds; a transform root of the last frame a level of the hit stack.
            if (builder->abandoned)
            {
                state->resolved = {}; // begun abandoned: nothing resolves, and the events wait for the next frame
                return;
            }
            const _frame_t *last = _last_ended(state);
            bool resolves = last && last->root_layer_count;
            uint32_t item_count = resolves && last->item_count > 1 ? last->item_count - 1 : 0;
            uint32_t routed_bound = state->events.length + 1;
            uint32_t transform_roots = 0;
            for (uint32_t element = 1; resolves && element < last->element_count; element++)
            {
                transform_roots += (last->elements[element].flags & ELEMENT_TRANSFORM_ROOT) ? 1 : 0;
            }
            uint32_t *room_order = nullptr;
            bool *room_closed = nullptr;
            item_t *room_items = nullptr;
            key_event_t *room_key_events = nullptr;
            char *room_editing = nullptr;
            _id_set_t room_by_id = {};
            list_t<_routed_key_t> room_routed = {};
            list_t<_hit_frame_t> room_hit_stack = {};
            list_t<char> room_typed = {};
            list_init(&room_routed, allocator);
            list_init(&room_hit_stack, allocator);
            list_init(&room_typed, allocator);
            if (resolves)
            {
                room_order = allocate_array<uint32_t>(allocator, last->root_layer_count);
                room_closed = room_order ? allocate_array<bool>(allocator, last->root_layer_count) : nullptr;
                room_items = room_closed && item_count ? allocate_array<item_t>(allocator, item_count) : nullptr;
                room_key_events = room_closed ? allocate_array<key_event_t>(allocator, routed_bound) : nullptr;
                room_editing = room_key_events ? (char *)allocate(allocator, (size_t)state->event_text.length + 1, 1) : nullptr;
                bool had = room_order && room_closed && (!item_count || room_items) && room_key_events && room_editing && _id_set_init(&room_by_id, allocator, item_count ? item_count : 1) &&
                           list_reserve(&room_routed, routed_bound) && list_reserve(&room_hit_stack, transform_roots + 1) && list_reserve(&room_typed, state->event_text.length + 1);
                if (!had)
                {
                    state->resolved = {};
                    _abandon(builder, "the frame's input");
                    return;
                }
            }
            // (The frame's time and its delta are `begin`'s, written where the frame's number is.)
            _drag_forget(state);      // the drag the last resolve ended was that frame's to read, and that frame is over
            _drag_view_follow(state); // ... and a view of a drag that ended in another window's resolve is nothing to the drag in flight now
            state->resolved = {};
            interaction->wants_mouse = false;
            interaction->wants_keyboard = false;
            interaction->wants_gamepad = false;
            _inspector_keys_clear(state); // the Input pane shows the frame just resolved
            // The settle's first term is asked of the whole resolve: what came in, and what of
            // its own state it moved (`_resolved_something`, as it ends).
            bool had_input = state->events.length != 0 || state->events_overflowed;
            uint64_t state_before = _interaction_fold(state);
            const _frame_t *previous = _last_ended(state);
            if (!previous || !previous->root_layer_count)
            {
                _drain_only(state);
                _resolved_something(state, had_input, state_before);
                return; // the first frame has no tree to resolve against
            }

            _resolve_t resolve = {};
            resolve.state = state;
            resolve.builder = builder;
            resolve.previous = previous;
            resolve.drag_answered = previous->drag_seen;
            resolve.allocator = allocator;
            resolve.time = state->time;
            resolve.scale = state->scale > 0.0f ? state->scale : 1.0f;
            _leader_frame_begin(state); // the leader's report is this frame's events'
            resolve.order = room_order;
            resolve.closed = room_closed;
            // Before anything is resolved, and not only after a dismissal: a layer that was
            // dismissed on an earlier frame and is still going out has to be out of play from the
            // first event of this one.
            _hit_layers(state, previous, resolve.order, resolve.closed);
            resolve.routed = room_routed;
            resolve.hit_stack = room_hit_stack;

            // the results: one per interactive element of the previous frame
            uint32_t count = previous->item_count > 1 ? previous->item_count - 1 : 0;
            _resolved_t *resolved = &state->resolved;
            resolved->count = count;
            resolved->items = count ? room_items : nullptr; // zeroed
            resolved->by_id = room_by_id;
            for (uint32_t item_index = 0; item_index < count; item_index++)
            {
                const _item_record_t *record = &previous->items[item_index + 1];
                resolved->items[item_index].id = record->id;
                resolved->items[item_index].rectangle = previous->elements[record->element].rectangle;
                resolved->items[item_index].scale = previous->elements[record->element].scale; // the scale that rectangle was solved at
                if (record->id)
                {
                    _id_set_insert(&resolved->by_id, allocator, record->id, item_index + 1); // sized for every one: it never grows here
                }
            }
            // **A carried drag, before anything else of the frame's input**.
            // A session that ended under this context - application's shutdown, another ender -
            // is over for whoever had it, and is forgotten here: a carried one has no gesture
            // whose end would do it, and a gesture that was holding one goes on bare, its release
            // finding nothing held. Asked of the session alone and never of "is a gesture
            // dragging": a session that is over cannot say whether it was carried, and the other
            // button dragging beside a carry is a gesture too - kept until that button came up,
            // the stale session refused every pick-up asked for meanwhile. The
            // frame that began carried is remembered as that, since its presses and keys are the
            // drag's whether or not one of them ends it. `drag_started` is said on the first
            // frame the drag is in flight, which for one picked up at `end` is this one. And a
            // cancel asked for by a call (`drag_cancel`) is carried out here - about the session
            // it remembered and no other, once the results exist to tell the source in and before
            // the overflow check, the sweeps and the events, so a held drag's release later in
            // those events finds nothing active.
            if (_drag_record(state)->session && _drag_record(state)->member == state->member && !_drag_owned(state))
            {
                _drag_stop(state, 0, 0);
            }
            _drag_told(&resolve); // an end decided in another window of the group, told to the source here
            resolve.began_unheld = _drag_carried(state);
            resolve.external_seen = _drag_external(state) || interaction->os_drag != 0;
            _published_take(&resolve); // a drop from another application, or of the group's let go over this window, published for the frame before: taken before anything of this frame's
            if (_drag_owned(state) && _drag_carried(state) && _drag_record(state)->start_pending)
            {
                item_t *source = _result(&resolve, _drag_record(state)->source);
                if (source)
                {
                    source->drag_started = true;
                }
            }
            if (_drag_owned(state))
            {
                _drag_record(state)->start_pending = false;
            }
            if (state->share->cancel_session)
            {
                // **The comparison is the identity rule said where it lives, and it cannot be
                // false today** where a session is this context's. Two facts make it so. `end`
                // remembers a session only while one of this context's is in flight, and asks
                // for a pick-up *after* that - which is refused while any session is - so none of
                // this context's can begin between the remembering and this resolve. And what
                // was remembered is cleared at every resolve, so it is never older than the frame
                // before; a session that ended in between was forgotten just above, where
                // `_drag_owned` became false. It is kept all the same: without it "the session
                // cancelled is the one that was remembered" is true only because of the order of
                // two statements in another function, and the day a pick-up is answered before
                // the cancel is remembered - or a session begins by another door - a drag begun
                // since would be the one cancelled, with nothing to say so. And a drag let go is
                // nothing to it (`_drag_let_go`): cancelled here, its source would be told it ended
                // with nothing and then told again of the drop.
                if (_drag_flying(state) && _drag_record(state)->session == state->share->cancel_session && !_drag_let_go(state))
                {
                    _drag_cancel_here(&resolve); // in whichever window of the group resolves first
                }
                state->share->cancel_session = 0;
            }

            // What the *results* last said, not what `focused` happens to be now. A focus
            // request - focus(), focus_default(), a modal handing the keyboard to its first tab
            // stop - is applied at the end of the previous frame, so by here `focused` is
            // already the requested id and a transition measured against it is no transition at
            // all: focus_gained would never fire for a focus that arrived by request, and
            // focus_lost never for the element it was taken from. Only focus moved *inside* the
            // resolve (a press, Tab, spatial navigation) would ever be reported. That is what
            // left a date field pressed with the mouse with no recorded reverts, so Escape put
            // nothing back, and what left every auto-focused field reporting no `activated`.
            uint64_t focus_before = interaction->reported_focus;

            // input was lost: a release may have been among it, so nothing may stay held
            if (state->events_overflowed)
            {
                set_error("ui: the input queue filled (%u events) and input was lost: the gesture in flight is cancelled", MAXIMUM_EVENTS_QUEUED);
                state->events_overflowed = false;
                resolve.stamp = state->events.length ? state->events.data[0].stamp - 1 : state->share->stamp_high; // lost after what is queued and before it is resolved: what the queue holds wakes what slept
                _input_lost(&resolve, 0);
            }

            // an element that stopped being declared takes nothing with it
            if (interaction->focused && !_id_set_has(&previous->ids, interaction->focused))
            {
                interaction->focused = 0;
                interaction->show_focus = false;
            }
            // ... except a payload drag, which **outlives the element it began on**. Its
            // payload is a copy and the gesture is the pointer's, so while this context owns a
            // session an undeclared `active` is not swept and the drag goes on - the walk, the
            // targets, the release, Escape, lost input, all as they are - with nothing hovered
            // under it. Every virtualised source needs it: a row dragged to the edge of its list
            // scrolls itself out of the window, and a tile's panel goes behind the tab the drag
            // sprang open. The source has no result slot while it is undeclared, reads `held` and
            // `dragging` again if it is declared again (an id is a path: it is the same row), and
            // is told the outcome only if it is declared in the frame the resolve reads when the
            // drag ends. A bare gesture's item *is* the gesture, so it still ends with it - and
            // so does a drag whose session ended under this context, which carries nothing now.
            // **Only for the session it holds**: beside a carried drag an undeclared
            // active item is some other gesture's - a right button held on a slot that went away -
            // and is swept as any is.
            if (interaction->active && !_id_set_has(&previous->ids, interaction->active) && !_drag_held(state))
            {
                _release_gesture(&resolve);
            }
            if (interaction->track_id && !_id_set_has(&previous->ids, interaction->track_id))
            {
                _release_gesture(&resolve); // the scroll container whose thumb was being dragged is gone
            }
            if (interaction->pinch_id && !_id_set_has(&previous->ids, interaction->pinch_id))
            {
                // The view the pinch belonged to is gone - a tab switched, a panel closed - so the
                // gesture is nobody's for what is left of it. Its own sweep, because only this
                // claim is stale: `_input_lost` would end an unrelated drag and forget the keys.
                // And it must be dropped rather than kept, because an id is a path and the *next*
                // element declared at that path would otherwise inherit a zoom already in flight.
                interaction->pinch_id = 0;
            }
            if (interaction->wheel_latch.state == _wheel_latch_state_t::held && !_id_set_has(&previous->ids, interaction->wheel_latch.target))
            {
                // What a swipe went to is gone, so the rest of it is nobody's - the pinch's rule,
                // and for the same reason: the next element declared at that path is not it.
                _wheel_stop(interaction, 0);
            }

            // layers whose rules say they are done: a tooltip nobody asked for again, a popup
            // whose anchor is gone, anything that stopped being declared
            for (uint32_t layer_index = 0; layer_index < state->layers.length;)
            {
                _layer_state_t *layer = &state->layers.data[layer_index];
                bool gone = !layer->declared;
                // A layer that goes without ever having been declared at all was named by an
                // open that nothing answers: the two calls computed different ids, which the
                // path rule makes easy - a button in a row of its own opens "save?" under the
                // row, the dialog after it is declared under the page. Closing it silently is
                // what the rest of this sweep is for (a tooltip nobody asks for again), and
                // that is exactly why this one has to be said out loud: the app sees a control
                // that does nothing at all. Only the layer the sweep itself found: a child
                // closed with its parent went with something that did answer. And only where no
                // begin_floating ever asked for its id: a tooltip opens and declares in
                // one call, the first declaration before the layer is open, and one whose anchor
                // stops asking in its frame of grace was answered - nobody wants it any more,
                // which is the sweep's ordinary work and no mistake of ids.
                if (gone && !layer->answered)
                {
                    _diagnose(builder, diagnostic_kind_t::layer_never_declared, 0,
                              "a layer was opened and nothing ever declared it, so it is closed: open() and begin_floating must be given the same id, "
                              "and an id built from a label is the label's *path* - open_popup and begin_popup belong under the same container");
                }
                if (!gone && layer->options.anchor_id && !layer->options.keep_without_anchor)
                {
                    gone = !_id_set_has(&previous->ids, layer->options.anchor_id);
                }
                if (!gone)
                {
                    layer_index++;
                    continue;
                }
                // Removed, not left to go out drawn: nothing is declaring it, so there is
                // nothing to draw an exit with - and a layer that stayed here undeclared would
                // be found by this sweep again on every frame for ever.
                _layer_remove(state, layer->id);
                _mark_closed(&resolve);
                layer_index = 0; // the table shifted, and closing one closes its children
            }

            // the events, in the order they arrived: a press, a move and a release within one
            // frame are the same gesture they would be across three
            list_t<char> typed = room_typed; // room for every character the queue holds, and the 0
            bool typed_by_chord = false;     // the last key_down was consumed as a chord: the text it produced is not typed
            const char *editing = nullptr;
            int32_t editing_start = -1;
            int32_t editing_length = -1;
            _wheel_frame_t wheel = {}; // the frame's wheel events, summed
            float32_t pinch = 1.0f;    // the net of this frame's updates; 1 until one arrives
            bool pinch_seen = false;
            bool pinch_ended = false; // the owner is kept until after the routing: the frame the gesture ends on is still its
            _rehit(&resolve);
            for (uint32_t event_index = 0; event_index < state->events.length; event_index++)
            {
                const _queued_event_t *queued = &state->events.data[event_index];
                const application::event_t &event = queued->event;
                const char *text = queued->text_offset ? &state->event_text.data[queued->text_offset - 1] : nullptr;
                resolve.stamp = queued->stamp;
                if (queued->place_kind)
                {
                    _drag_place_follow(&resolve, queued); // where the group's held drag is, as `application` told this window
                    continue;
                }
                _leader_observe(state, event, text); // the leader's tap is voided by whatever comes between its keys
                // The modifier keys as this frame saw them last. Every event that carries them
                // - a key, a press, a motion, the wheel - refreshes it, which is what a gesture
                // reading its sensitivity mid-drag needs: the motion it is following says so.
                switch (event.type)
                {
                case application::event_type_t::mouse_move:
                case application::event_type_t::mouse_down:
                case application::event_type_t::mouse_up:
                case application::event_type_t::mouse_wheel:
                case application::event_type_t::pinch_begin:
                case application::event_type_t::pinch_update:
                case application::event_type_t::pinch_end:
                case application::event_type_t::key_down:
                case application::event_type_t::key_up:
                    interaction->modifiers = event.modifiers;
                    break;
                default:
                    break;
                }
                switch (event.type)
                {
                case application::event_type_t::mouse_move:
                case application::event_type_t::mouse_down:
                case application::event_type_t::mouse_up:
                case application::event_type_t::mouse_wheel:
                case application::event_type_t::pinch_begin:
                case application::event_type_t::pinch_update:
                case application::event_type_t::pinch_end:
                    interaction->last_input = input_source_t::pointer;
                    break;
                default:
                    break;
                }
                // An event of the window's own pointer: what the pointer is, whatever a drag held in
                // another window had lent it to.
                switch (event.type)
                {
                case application::event_type_t::mouse_move:
                case application::event_type_t::mouse_down:
                case application::event_type_t::mouse_up:
                case application::event_type_t::mouse_wheel:
                case application::event_type_t::window_mouse_left:
                    interaction->drag.pointer_lent = false;
                    break;
                default:
                    break;
                }
                // Input is back: a carried drag that slept through its loss runs its clocks again.
                switch (event.type)
                {
                case application::event_type_t::mouse_move:
                case application::event_type_t::mouse_down:
                case application::event_type_t::mouse_up:
                case application::event_type_t::mouse_wheel:
                case application::event_type_t::key_down:
                case application::event_type_t::gamepad_button_down:
                    _drag_wake(&resolve);
                    break;
                default:
                    break;
                }
                switch (event.type)
                {
                case application::event_type_t::mouse_move:
                {
                    vector2_t delta = {event.delta_x * resolve.scale, event.delta_y * resolve.scale};
                    if (!interaction->relative) // in relative mode the position means nothing: only the deltas do
                    {
                        interaction->pointer = _window_pixels(state, event.x, event.y);
                        interaction->pointer_inside = true;
                    }
                    _hand(&resolve, false); // the hand is at the pointer: it moved
                    _rehit(&resolve);
                    _motion(&resolve, delta);
                    break;
                }
                case application::event_type_t::mouse_down:
                case application::event_type_t::mouse_up:
                {
                    uint32_t bit = _button_bit(event.button);
                    if (!bit)
                    {
                        break;
                    }
                    if (!interaction->relative)
                    {
                        interaction->pointer = _window_pixels(state, event.x, event.y);
                        interaction->pointer_inside = true;
                    }
                    if (event.type == application::event_type_t::mouse_down)
                    {
                        _wheel_stop(interaction, wheel.gesture); // a press stops the swipe in hand
                        _hand(&resolve, false);                  // ... or any of its buttons was pressed, first, so a put-down is asked where the press is
                        _press(&resolve, bit, interaction->pointer, event.modifiers);
                    }
                    else
                    {
                        _release(&resolve, bit, interaction->pointer);
                    }
                    break;
                }
                case application::event_type_t::mouse_wheel:
                {
                    vector2_t deltas = {event.delta_x, event.delta_y};
                    vector2_t points = _wheel_points(event); // an event at a time: a notch and a swipe in one frame are forty-eight points and the swipe's own
                    wheel.wheel = wheel.wheel + deltas;
                    wheel.points = wheel.points + points;
                    wheel.kept = wheel.kept + _wheel_lock_step(&interaction->wheel_lock, event.wheel_gesture, points); // and the axis kept, an event at a time: a swipe decides by its own travel
                    if (event.wheel_phase != application::wheel_phase_t::glide)
                    {
                        wheel.unglided_wheel = wheel.unglided_wheel + deltas;
                        wheel.unglided_points = wheel.unglided_points + points;
                    }
                    wheel.modifiers = event.modifiers;
                    wheel.source = wheel.events == 0 ? event.wheel_source : _fold_wheel_source(wheel.source, event.wheel_source);
                    wheel.gesture = event.wheel_gesture;
                    wheel.events++;
                    if (!interaction->relative && (event.x != 0.0f || event.y != 0.0f))
                    {
                        interaction->pointer = _window_pixels(state, event.x, event.y);
                        _rehit(&resolve);
                    }
                    break;
                }
                case application::event_type_t::pinch_begin:
                    // The pointer picks the item here and nowhere else, so a gesture stays with
                    // what it started on however the pointer drifts under two moving fingers.
                    interaction->pinching = true;
                    interaction->pinch_id = _pinch_target(&resolve, resolve.hit);
                    pinch_seen = true;
                    break;
                case application::event_type_t::pinch_update:
                    pinch *= event.pinch_scale;
                    pinch_seen = true;
                    break;
                case application::event_type_t::pinch_end:
                    interaction->pinching = false;
                    pinch_ended = true;
                    pinch_seen = true;
                    break;
                case application::event_type_t::key_down:
                    interaction->last_input = input_source_t::keyboard;
                    // **The leader's keys are its own** (leader.cpp): while it is open every key - but the inspector's
                    // chord, the key a person presses when something is wrong - and the key that opens it. Taken before
                    // any item, layer or Tab, typing nothing, and never held: a captured Space does not pan.
                    if (state->leader.open && _inspector_shortcut(state, event.chord_key, event.modifiers))
                    {
                        interaction->wants_keyboard = true;
                        typed_by_chord = true;
                        break;
                    }
                    if (_leader_key(state, event, _drag_held(state) || _drag_carried(state) || _drag_external(state)))
                    {
                        interaction->wants_keyboard = true;
                        typed_by_chord = true;
                        break;
                    }
                    _set_key_held(interaction, event.key, true); // held by its position: Space's pan, key_held
                    // **Routed by the key a chord matches**: the letter the layout types, so every table
                    // downstream - an item's keys, the editing core's, the code editor's, the grid's - matches it.
                    typed_by_chord = _resolve_key(&resolve, {event.chord_key, event.modifiers, event.repeat}) != _key_fate_t::unconsumed;
                    break;
                case application::event_type_t::key_up:
                    _set_key_held(interaction, event.key, false);
                    break;
                case application::event_type_t::gamepad_button_down:
                case application::event_type_t::gamepad_button_up:
                    _pad_button(&resolve, event.gamepad_button, event.type == application::event_type_t::gamepad_button_down);
                    break;
                case application::event_type_t::text_input:
                    if (typed_by_chord)
                    {
                        break; // the character a consumed chord's keystroke produced: a bound shortcut never types - and neither does a put-down, which is consumed as one
                    }
                    // **While a payload is carried, typed text is an editor's or nobody's**:
                    // an item that only finds gives what is typed to the drag, as
                    // one that takes no text does, or a type-ahead half done turns its next space
                    // into a drop. Decided here, where the text arrives in the events' order - a
                    // carry only ever ends inside a frame's events, so a letter typed behind the
                    // put-down that ended it is typed, and one in front of it is not.
                    if (_drag_carried(state) && !_focus_takes_value(&resolve))
                    {
                        break;
                    }
                    for (const char *character = text; character && *character; character++)
                    {
                        list_push_reserved(&typed) = *character;
                    }
                    break;
                case application::event_type_t::text_editing:
                    snprintf(room_editing, (size_t)state->event_text.length + 1, "%s", text ? text : ""); // into the frame's arena, in room had: the queue's text pool is cleared below
                    editing = room_editing;
                    editing_start = event.start;
                    editing_length = event.length;
                    break;
                case application::event_type_t::window_focus_lost:
                    _input_lost(&resolve, wheel.gesture);
                    break;
                case application::event_type_t::window_mouse_left:
                    interaction->pointer_inside = false;
                    break;
                case application::event_type_t::drop_begin:
                    _external_follow(&resolve, queued->drop);
                    break;
                case application::event_type_t::drop_position:
                    _external_follow(&resolve, queued->drop); // (a position with no begin behind it - the begin's own record was lost - follows the drag all the same)
                    _external_at(&resolve, event.x, event.y);
                    break;
                case application::event_type_t::drop_complete:
                    _external_complete(&resolve, queued);
                    break;
                default:
                    break;
                }
            }
            // **What the OS holds ends when the OS says so - and where its word was lost.** A
            // session of a drag from another application that is still this context's after the
            // frame's events, while `application` no longer has that drag over a window, lost its
            // complete - to a queue that filled, to a window destroyed under it - and ends here
            // with nothing taking it. A published one is over already and waits for its frame.
            if (_drag_external(state) && !interaction->drag.drop_pending && application::_drop_over() != _drag_record(state)->drop)
            {
                _drag_stop(state, 0, resolve.drag_answered);
            }
            if (interaction->os_drag && application::_drop_over() != interaction->os_drag)
            {
                interaction->os_drag = 0;
            }
            // The stick after this frame's events, since a poll reads the state as it is *now*
            // and the events are what happened before this begin.
            resolve.stamp = ++state->share->stamp_high; // the stick as it is now: after every event queued
            _poll_stick(&resolve);
            // A held direction repeats on the clock a held key does. It is read from the state
            // rather than from an event, so a direction held across a frame with no input at all
            // still walks - which is the whole of what "held" means on a pad.
            if (interaction->pad_direction != application::key_t::none && resolve.time >= interaction->pad_repeat_time)
            {
                _pad_navigate(&resolve, interaction->pad_direction, true);
                interaction->pad_repeat_time = resolve.time + REPEAT_RATE;
                _frame_ask(state, 0.0f, FRAME_ASKED_INPUT, "a pad's repeat"); // an edge the resolve made by itself: what it moved is seen by the frame after
            }
            if (interaction->pad_direction != application::key_t::none)
            {
                // Held, it repeats by a time and by no event: the frame at that time is asked
                // for, for as long as it is held.
                _frame_ask_at(state, interaction->pad_repeat_time, FRAME_ASKED_CLOCK, "a pad's held direction"); // the very time it is judged by
            }
            list_clear(&state->events);
            list_clear(&state->event_text);
            if (typed.length)
            {
                list_push_reserved(&typed) = (char)0;
            }

            // focus inside a layer this resolve closed goes with the layer, unless the layer gave
            // it back to what it took it from
            if (interaction->focused)
            {
                uint32_t element = _id_set_find(&previous->ids, interaction->focused);
                uint32_t layer_index = element ? _layer_index(previous, previous->elements[element].root) : 0;
                if (layer_index && resolve.closed[layer_index])
                {
                    interaction->focused = 0;
                    interaction->show_focus = false;
                }
            }

            // hot: the geometric answer, whatever is pressed or dragged
            _rehit(&resolve);
            uint64_t hot = interaction->pointer_inside ? resolve.hit.id : 0;
            uint32_t hovered_element = interaction->pointer_inside ? resolve.hit.element : 0;
            // **While a gesture is in flight the pointer belongs to the item holding it**, and
            // nothing else may light up under it: a dock tab dragged across a toolbar must not
            // hover every button it crosses, and a pane divider dragged over a table must not
            // hover its rows. It is the rule imgui spells as ItemHoverable refusing every item
            // while another id is active, and it costs nothing that matters - a drop target
            // still learns a drag is over it (`drag_over` is answered from the hit itself, not
            // from `hovered`), the release still asks the hit directly, so a click is still
            // "released over the item it was pressed on", and the wheel and the scrollbar
            // tracks route from the hit as well.
            if (interaction->active && hot != interaction->active)
            {
                hot = 0;
                hovered_element = 0;
            }
            // **While a payload is carried nothing is hot** - a rule of the
            // carried drag's own: a held one suppresses the hover through its active item, and a
            // carried one has none, so everything under it would hover. The pointer is the
            // drag's: nothing is hot, the source included; what would take it says so with
            // `drag_over`; a tooltip's dwell does not run; and the cursor is the arrow, there
            // being neither a hot item nor an active one to ask.
            if (_payload_unheld(state))
            {
                hot = 0;
                hovered_element = 0;
            }
            if (hot != interaction->hot)
            {
                interaction->hot = hot;
                interaction->hot_since = resolve.time;
            }
            // ... **and the context wants its input**, in every frame that *began* with one: the
            // next press, Enter, Space, Escape, south and east are the drag's, and a game that
            // fires on `!wants_mouse` would otherwise fire on the put-down - whose own frame has
            // nothing carried by the time this is asked.
            interaction->wants_mouse = hot != 0 || resolve.hit.track != 0 || resolve.hit.inside_layer || resolve.hit.blocked || interaction->active != 0 || interaction->track_id != 0 ||
                                       resolve.began_unheld || resolve.external_seen;
            // A scrollbar track lies *over* the far edge of the content, so the hot item under
            // it is whatever the container holds - and a text area's content asks for the
            // caret. The track is the core's own drawing and answers for itself: the arrow,
            // over any content, and for as long as its thumb is being dragged.
            interaction->over_track = (interaction->pointer_inside && resolve.hit.track != 0) || interaction->track_id != 0;

            // a running drag: its deltas this frame, and - carrying a payload - the item that takes
            // it under the pointer, found by the walk from the innermost element out to its layer's
            // root. Its `drop` points into the session, which nothing can end before the next begin.
            // A drag begun in the same events as another's end is in flight here and is not the one
            // the declarations answer, so it lights nothing and is held over nothing this frame
            // (`_drag_is_answered`), and a target the first was dropped on keeps that drop and the
            // pointer it was dropped at.
            if (interaction->dragging)
            {
                item_t *result = _result(&resolve, interaction->drag_id);
                if (result)
                {
                    result->dragging = true;
                    result->drag_delta = resolve.drag_delta;
                    result->drag_total = interaction->drag_total;
                }
            }
            // **Keyed on the session and not on the gesture**: a carried drag has no
            // gesture, and a bare one running beside it is not what lights a target.
            if (_drag_flying(state) || (_drag_record(state)->session && _drag_record(state)->member == state->member))
            {
                // What this resolve makes of the drag **in flight**, for the frame it begins: the
                // target under the pointer (the highlight, and the image's badge) and the item it is
                // held over - and, once the wheel has been routed below, the container it scrolls.
                // A drag that ended under this context carries nothing, so it lights, opens and
                // scrolls nothing.
                _drag_t *drag = &interaction->drag;
                bool flying = _drag_flying(state);
                // Its source is told for as long as it is carried, as a held one's is by its
                // gesture: `dragging`, with `held` false and no travel, there being none.
                item_t *source = _drag_carried(state) && _drag_owned(state) ? _result(&resolve, _drag_record(state)->source) : nullptr;
                if (source)
                {
                    source->dragging = true;
                }
                _place_t place = flying ? _drag_where(&resolve) : _place_t{};
                if (drag->drop_pending)
                {
                    place = {}; // published: at the place it was dropped, which `drag_place` says, and over nothing
                    place.inside = drag->drop_placed;
                }
                drag->inside = place.inside;
                drag->on_focus = place.on_focus;
                drag->place = place.id;
                drag->over = 0;
                drag->over_operation = 0;
                _drop_match_t match = {};
                if (_find_drop_target(&resolve, place, &match) == _drop_answer_t::takes) // over its own source nothing is lit, and the image wears no badge
                {
                    item_t *over = _result(&resolve, match.id);
                    if (over)
                    {
                        over->drag_over = true;
                        over->drop = {match.flavor->mime_type, match.flavor->data, match.flavor->size, match.operation, _drag_source_here(state), place.on_focus};
                        over->pointer = _target_pointer(&resolve, match.element, over, place.on_focus);
                        drag->over = match.id;
                        drag->over_operation = match.operation;
                    }
                }
                _drag_dwell(&resolve, place); // held over nothing unless this is the drag the declarations answer, with its place in the window
            }

            // a held press that repeats
            if (interaction->active && !interaction->dragging)
            {
                const _item_record_t *record = _record_of(&resolve, interaction->active);
                if (record && record->options.repeat && interaction->hot == interaction->active && resolve.time >= interaction->repeat_time)
                {
                    item_t *result = _result(&resolve, interaction->active);
                    if (result)
                    {
                        result->pressed = true;
                    }
                    interaction->repeat_time = resolve.time + REPEAT_RATE;
                    _frame_ask(state, 0.0f, FRAME_ASKED_INPUT, "a held press's repeat"); // an edge the resolve made by itself
                }
                if (record && record->options.repeat && interaction->hot == interaction->active)
                {
                    // Its next repeat is a time and no event: asked for while the press is held
                    // on its item. A key's repeat is the OS's own event and asks for nothing.
                    _frame_ask_at(state, interaction->repeat_time, FRAME_ASKED_CLOCK, "a held press's repeat"); // the very time it is judged by
                }
            }

            // **A frame's wheel is two sums, and it is routed where either is other than nothing.**
            // The deltas and the distance are not nothing together: a notch away from the person
            // and ten points of swipe toward them are one and minus one - no delta, to the bit -
            // and thirty-eight points. Asked of the deltas alone, as it was while they were the
            // only sum there was, that frame scrolled nothing and handed an item nothing. Whoever
            // asks "was there a wheel" asks it of the sum it goes on to use: a container and an
            // item that scrolls for itself of the distance, a zoom of the deltas.
            if (wheel.wheel.x != 0.0f || wheel.wheel.y != 0.0f || wheel.points.x != 0.0f || wheel.points.y != 0.0f)
            {
                _resolve_wheel(&resolve, resolve.hit, wheel);
                interaction->wants_mouse = true;
            }

            // A payload drag's edge scroll, **after the wheel**. Both write a container's offset,
            // and a wheel rolled during a drag is the commonest way a person scrolls the list they
            // are carrying something to: a notch is applied outright from where the container was
            // solved, so it lands first and the edge's travel is added to where the container then
            // is. The other way round the notch wrote over the edge's travel on every frame the
            // two shared. (An eased notch - `smooth_wheel` - is an animation, and a drag that
            // scrolls its container cancels it, as `scroll_to` says of every animation.)
            // **The pointer's alone**: a cursor that moves by focus is brought into view
            // by the focus move, as it always was, and an edge means nothing to it - so this asks
            // "is the place at the pointer" and not "is it in the window", or a thing carried on
            // the cursor scrolls whatever the pointer happens to be resting in, armed by a pointer
            // nobody is holding. And not while a carried drag sleeps through lost input.
            if (_drag_flying(state))
            {
                bool at_pointer = interaction->drag.inside && !interaction->drag.on_focus && !_drag_record(state)->asleep;
                _edge_scroll(&resolve, interaction->drag.scroll, at_pointer ? resolve.hit.deepest : 0, false);
            }
            // **Not one or the other**: the payload's edge scroll is its session's, and
            // a gesture that holds no session - bare, or running beside a carried drag - has its
            // own where its item asks. A payload drag held by this gesture scrolls by the
            // payload's rule alone, as it did.
            if (interaction->dragging && !_drag_held(state))
            {
                // ... and a bare gesture's, where its item asked: from the item that holds it, in the window or out of it
                uint32_t holder = _id_set_find(&previous->ids, interaction->active);
                const _item_record_t *record = holder ? _frame_item(previous, holder) : nullptr;
                if (record && record->options.edge_scroll)
                {
                    _edge_scroll(&resolve, interaction->gesture_scroll, holder, true);
                }
            }

            // A gesture in flight is reported every frame, update or not: the item hears the begin
            // that carries no scale and the end that carries none either, or a view cannot tell a
            // pinch that is over from one that has simply not moved this frame. A frame with no
            // update reports 1 - no change - which is a factor a zoom may multiply by blindly;
            // the 0 an item_t carries otherwise is "this item is in no pinch at all".
            if (interaction->pinch_id && (pinch_seen || interaction->pinching))
            {
                item_t *result = _result(&resolve, interaction->pinch_id);
                if (result)
                {
                    result->pinch_scale = pinch;
                    result->pinching = interaction->pinching;
                }
                interaction->wants_mouse = true;
            }
            if (pinch_ended)
            {
                interaction->pinch_id = 0;
            }

            // typed text and the IME's preedit go to the focused item that takes typing
            resolved->typed = typed.length ? typed.data : nullptr;
            resolved->editing = editing;
            resolved->editing_start = editing_start;
            resolved->editing_length = editing_length;

            // the flags every result carries whatever happened to it
            for (uint32_t item_index = 0; item_index < count; item_index++)
            {
                item_t *result = &resolved->items[item_index];
                const _item_record_t *record = &previous->items[item_index + 1];
                result->hot = result->id != 0 && result->id == interaction->hot; // the innermost: where `hovered` is widened below to every item round it
                result->hovered = result->hot;
                result->held = result->id != 0 && result->id == interaction->active;
                if (result->held)
                {
                    // **`button` is the gesture's, on every frame of it** - the press wrote it for
                    // its own frame, and the hold is asked here, of the one place that knows: an
                    // item that keeps the press's button itself to ask "which button is this drag"
                    // is keeping a copy of this.
                    result->button = interaction->active_button;
                }
                result->focused = result->id != 0 && result->id == interaction->focused;
                result->show_focus = result->focused && interaction->show_focus;
                result->focus_gained = result->focused && result->id != focus_before;
                result->focus_lost = result->id != 0 && result->id == focus_before && result->id != interaction->focused;
                result->hover_time = result->hovered ? (float32_t)(resolve.time - interaction->hot_since) : 0.0f;
                if (result->dropped)
                {
                    // Dropped on this frame: its pointer is **where the drag was let go**, written
                    // at the release. The events are walked in order, and one that came after it -
                    // the pointer moving on, still over the target - is where the pointer is now
                    // and not where the drop landed, which is what a drop before, into or after a
                    // row is decided from.
                }
                else if (result->hovered)
                {
                    result->pointer = {resolve.hit.local.x - result->rectangle.x, resolve.hit.local.y - result->rectangle.y};
                }
                else if (result->held && !result->drag_over && !result->drag_hovered)
                {
                    // It holds the pointer: the gesture is still its own wherever the pointer
                    // has gone, so it is answered in its own space rather than not at all.
                    // **Not while a payload drag is over it or dwells on it**: that is
                    // written above, at the drag's place, and is what a drop here would be told.
                    // At the pointer the two are one number; the item that is both at once - held
                    // by the other button, with a carried thing on it by the focus - reads the
                    // place, its own middle, since the drag is not where the pointer is.
                    vector2_t local = _element_local(previous, record->element, interaction->pointer);
                    result->pointer = {local.x - result->rectangle.x, local.y - result->rectangle.y};
                }
                // ... which an item that only finds is not, while a payload is carried:
                // its typed text and its preedit are the drag's, as an item's that takes no text.
                if (result->focused && record->options.text_input && !(record->options.type_ahead && _drag_carried(state)))
                {
                    result->typed = resolved->typed;
                    result->editing = resolved->editing;
                    result->editing_start = resolved->editing_start;
                    result->editing_length = resolved->editing_length;
                    interaction->wants_keyboard = true;
                }
                if (record->options.key_count || record->options.focus_key_count || record->options.hot_key_count)
                {
                    interaction->wants_keyboard = interaction->wants_keyboard || result->focused;
                }
            }

            // The pointer is inside every item on the hot element's ancestry, not only the
            // innermost one: a field's frame is hovered while the pointer is on the value
            // element inside it, and a list row while it is on a button in it - which is what
            // "hovered" means for a container everywhere else, and what saves every composite
            // control from enumerating the ids of its own parts to work it out. `hot` - what a
            // key routes to, what a press activates, and what hover_time measures - stays the
            // innermost item, so an ancestor's hover_time is 0. The walk stops at the element's
            // own root: a popup is not inside the element that declared it.
            for (uint32_t node = hovered_element ? previous->elements[hovered_element].parent : 0; node; node = previous->elements[node].parent)
            {
                const _element_t *element = &previous->elements[node];
                const _item_record_t *record = element->item ? &previous->items[element->item] : nullptr;
                if (record && record->id && !record->disabled)
                {
                    item_t *result = _result(&resolve, record->id);
                    if (result && !result->hovered)
                    {
                        result->hovered = true;
                        if (!result->held && !result->dropped) // a drop's pointer is the release's, as above
                        {
                            vector2_t local = _element_local(previous, node, interaction->pointer);
                            result->pointer = {local.x - result->rectangle.x, local.y - result->rectangle.y};
                        }
                    }
                }
                if (element->root == node)
                {
                    break;
                }
            }

            // what pick mode would take if the button went down now: the Tree pane's highlight
            // follows the pointer while picking, which is the whole affordance
            if (state->inspector.shown && state->inspector.picking)
            {
                state->inspector.pick_element = _pick_target(&resolve, interaction->pointer);
            }

            // the chords each item consumed, contiguous per item so key() is a scan of its own
            if (resolve.routed.length)
            {
                key_event_t *events = room_key_events; // room for every press routed
                uint32_t written = 0;
                for (uint32_t item_index = 0; item_index < count; item_index++)
                {
                    item_t *result = &resolved->items[item_index];
                    uint32_t first = written;
                    for (uint32_t routed_index = 0; routed_index < resolve.routed.length; routed_index++)
                    {
                        if (resolve.routed.data[routed_index].id == result->id)
                        {
                            events[written++] = resolve.routed.data[routed_index].event;
                        }
                    }
                    if (written > first)
                    {
                        result->keys = events + first;
                        result->key_count = written - first;
                    }
                }
            }

            // What the results just said, for the next frame to measure against. Nothing after
            // the flags loop moves the keyboard, so this is that loop's own answer.
            interaction->reported_focus = interaction->focused;
            if (resolve.began_unheld)
            {
                interaction->wants_keyboard = true; // the frame's keys were the drag's, as its presses were
                interaction->wants_gamepad = interaction->wants_gamepad || _takes_gamepad(state);
            }

            // What declaration reads of the payload drag, taken **after** every event: a drag that
            // began in this resolve is seen by the frame it began in, and one that ended in it is
            // seen by this frame as well and by no later one - ended, with what became of it, out
            // of the bytes the context kept for exactly this frame - so the frame that reports a
            // drop can see what was dropped, and nothing reads a session that has been freed.
            _drag_snapshot(state, allocator);
            _resolved_something(state, had_input, state_before);
        }

        // ---- end: the layers, the text session, the cursor ------------------------------------

        // **A pick-up carried out** (`drag_pick_up`): the item's source as
        // **this** frame declared it, its payload built once - the provider asked here, in the
        // frame that declared it, on the main thread - and the session begun, carried. It is the
        // function a threshold runs, entered from a second door. After the frame's focus requests
        // have landed, which is the one order `end` has for it: the image is declared before the
        // solve, long before this, so the drag is in flight from the next `begin` in every
        // respect, its image included.
        //
        // Refused, and nothing begins: a drag is already in flight anywhere in the process, held
        // or carried - one hand; the item is disabled; its payload came to nothing, where a
        // threshold would leave a bare gesture and here is nothing at all. An item this frame did
        // not declare, or one that carries nothing, is a mistake and said.
        static void _pick_up(_builder_t *builder)
        {
            if (!builder->pick_up_requested)
            {
                return;
            }
            _context_t *state = builder->state;
            _interaction_t *interaction = &state->interaction;
            const _item_record_t *record = nullptr;
            for (uint32_t item_index = 1; item_index < builder->items.length && !record; item_index++)
            {
                record = builder->items.data[item_index].id == builder->pick_up_request ? &builder->items.data[item_index] : nullptr;
            }
            if (!record || !record->options.drag_source)
            {
                _diagnose(builder, diagnostic_kind_t::invalid_pick_up, record ? record->element : 0,
                          "drag_pick_up: item %llu %s, so nothing is picked up: the item is declared in the frame that asks, with a drag_source that carries something",
                          (unsigned long long)builder->pick_up_request, record ? "carries nothing" : "was not declared this frame");
                return;
            }
            if (record->disabled || _drag_record(state)->session || application::_drag_session())
            {
                return;
            }
            if (!_drag_start(state, record, &builder->allocator, true))
            {
                return;
            }
            _drag_record(state)->start_pending = true;
            // **A press still held when a carry begins is over**: a component may pick up on a
            // press rather than on a click - the feel is its to choose - and that gesture ends
            // where the carry begins, holding no session, its release nobody's.
            _gesture_over(state);
            interaction->hot = 0; // nothing is hot while a payload is carried: from here, not from the next resolve
            // **What the frame that asked answers.** If its declarations saw no drag, they answer
            // this one, as they answer the first to begin after them. If they saw one **end** -
            // a release that dropped a drag, then a click that picks another up, inside one
            // frame's events - they answered that one and are not asked about this: it is answered
            // from the next frame's declarations, a frame late, and in between nothing is lit and
            // no put-down is asked of anything.
            _frame_t *frame = _frame_now(state);
            if (!frame->drag_seen)
            {
                frame->drag_seen = _drag_record(state)->session;
            }
        }

        void _input_end(_builder_t *builder)
        {
            _context_t *state = builder->state;
            _interaction_t *interaction = &state->interaction;
            uint64_t state_before = _interaction_fold(state); // the settle's second term: what lands here is asked against what stood
            if (builder->focus_requested)
            {
                interaction->focused = builder->focus_request;
                interaction->show_focus = builder->focus_request != 0 && builder->focus_request_ring;
            }
            else if (builder->focus_default_requested && !interaction->focused)
            {
                // A weak request: it lands only because nothing asked outright this frame and
                // nothing holds the keyboard. A dialog's primary action wants it that way - it
                // should answer Return when there is nothing better to focus, and should give
                // way to a field in the dialog whatever order the two were declared in.
                interaction->focused = builder->focus_default_request;
                interaction->show_focus = builder->focus_default_request != 0;
            }
            _layers_apply(builder);
            // `drag_cancel` remembers **the session in flight now** and no other: the next
            // resolve ends that one, so a drag begun since is not the one cancelled. With nothing
            // in flight it remembers nothing, and refuses no pick-up asked for beside it.
            if (builder->cancel_requested && _drag_flying(state)) // (asked of what the OS holds too, and nothing comes of it: a gesture's end does not end such a drag; and from any window of the group)
            {
                state->share->cancel_session = _drag_record(state)->session;
            }
            if (builder->abandoned)
            {
                // **An abandoned frame lands what the person asked by id** - the focus, the layers, a drag's
                // cancel, above - and nothing that reads its tree: no pick-up, no text session, and the cursor stays.
                if (_interaction_fold(state) != state_before)
                {
                    _frame_ask(state, 0.0f, FRAME_ASKED_LANDED, "what landed at end");
                }
                return;
            }
            _pick_up(builder); // after the focus requests and the layers, before the text session: an item that only finds holds none from this very end
            if (_interaction_fold(state) != state_before)
            {
                // The focus moved, a layer opened or closed, a pick-up or a cancel was carried
                // out: the next frame's declaration reads another state than this one's did.
                _frame_ask(state, 0.0f, FRAME_ASKED_LANDED, "what landed at end");
            }
            _text_session(builder);
            // A drop reported to an item this frame never declared was read by nobody - and the
            // drag's source has been told the operation was taken. The core holds the id and the
            // failure is otherwise silent, which is the profile of a thing to say out loud (as
            // `state_orphan_id` is): the usual cause is an element declared only while something
            // is dragged that waited for the drag to be over, and so left a frame early.
            if (state->resolved.dropped_on && !_id_set_has(&builder->ids, state->resolved.dropped_on))
            {
                _diagnose(builder, diagnostic_kind_t::drop_target_gone, 0,
                          "a drop was reported to item %llu and this frame did not declare it, so nothing read it and its source was told it was taken: declare the target in the frame its drop is reported (drag_payload still answers there, with `ended`)",
                          (unsigned long long)state->resolved.dropped_on);
            }
            // The frame's answer, resolved whether or not this context has a window to apply it
            // to: an app that turned the applying off (no_cursor_changes) or that hosts the
            // core in a window of its own still has to be able to ask, and a headless run has
            // to be able to check.
            application::cursor_t cursor = interaction->cursor;
            // The gesture owns the cursor for its whole duration, the same rule and the same
            // reason as the hover suppression in the resolve: a pane divider dragged across a
            // text field keeps its resize arrow, and the field never gets to ask for the
            // I-beam. Idle, it is the hot item's.
            uint64_t cursor_id = interaction->active ? interaction->active : interaction->hot;
            if (!interaction->cursor_requested && cursor_id && !interaction->over_track)
            {
                for (uint32_t item_index = 1; item_index < builder->items.length; item_index++)
                {
                    const _item_record_t *record = &builder->items.data[item_index];
                    if (record->id == cursor_id)
                    {
                        cursor = record->options.cursor;
                        break;
                    }
                }
            }
            interaction->resolved_cursor = cursor;
            if (!state->no_cursor_changes && handle_is_valid(state->window.handle))
            {
                if (!interaction->cursor_set || interaction->last_cursor != cursor)
                {
                    application::set_cursor(cursor); // only on a change: setting it every frame would stomp whatever else the app is showing
                    interaction->last_cursor = cursor;
                    interaction->cursor_set = true;
                }
            }
            interaction->cursor = application::cursor_t::arrow;
            interaction->cursor_requested = false;
        }

        // ---- declaration -----------------------------------------------------------------------

        static const vector2_t *_copy_points(_builder_t *builder, const vector2_t *points, uint32_t count)
        {
            if (!points || !count)
            {
                return nullptr;
            }
            vector2_t *copy = allocate_array<vector2_t>(&builder->allocator, count);
            if (!copy)
            {
                _abandon(builder, "an item's hit polygon"); // a frame is whole or abandoned
                return nullptr;
            }
            memcpy(copy, points, (size_t)count * sizeof(vector2_t));
            return copy;
        }

        static const chord_t *_copy_chords(_builder_t *builder, const chord_t *chords, uint32_t count)
        {
            if (!chords || !count)
            {
                return nullptr;
            }
            chord_t *copy = allocate_array<chord_t>(&builder->allocator, count);
            if (!copy)
            {
                _abandon(builder, "an item's chords");
                return nullptr;
            }
            memcpy(copy, chords, (size_t)count * sizeof(chord_t));
            return copy;
        }

        // South and east are the core's - south is the activation path Enter and Space go through,
        // east is Escape's - so an item taking one would take it from every control the core
        // drives with it. The declaration is dropped rather than obeyed, and the frame says so.
        static const application::gamepad_button_t *_copy_pad_buttons(_builder_t *builder, uint32_t element, const application::gamepad_button_t *buttons, uint32_t count, uint32_t *kept)
        {
            *kept = 0;
            if (!buttons || !count)
            {
                return nullptr;
            }
            application::gamepad_button_t *copy = allocate_array<application::gamepad_button_t>(&builder->allocator, count);
            if (!copy)
            {
                _abandon(builder, "an item's pad buttons");
                return nullptr;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                if (buttons[index] == application::gamepad_button_t::south || buttons[index] == application::gamepad_button_t::east)
                {
                    _diagnose(builder, diagnostic_kind_t::reserved_pad_button, element,
                              "south and east are the core's - south activates the focused item and east dismisses the innermost layer - so an item may not declare them in pad_buttons");
                    continue;
                }
                copy[(*kept)++] = buttons[index];
            }
            return *kept ? copy : nullptr;
        }

        static control_state_t _item_state(const scope_t *scope, const item_t &item)
        {
            if (scope->forced_state != control_state_t::automatic)
            {
                return scope->forced_state;
            }
            if (scope->disabled)
            {
                return control_state_t::disabled;
            }
            if (item.held)
            {
                return control_state_t::active;
            }
            if (item.hovered)
            {
                return control_state_t::hovered;
            }
            if (item.focused && item.show_focus)
            {
                return control_state_t::focused;
            }
            return control_state_t::normal;
        }

        // **A part begun ahead of its frame reads nothing of the resolve**:
        // what the resolve answered is the last frame's, and the next `begin` writes it under no
        // lock a part could take. The three doors onto it - an item's results, `interaction`,
        // `element_result` - answer nothing for such a part and say so, once a part.
        static bool _ahead_of_resolve(_builder_t *builder, uint32_t element, const char *door)
        {
            if (!builder->ahead)
            {
                return false;
            }
            if (!builder->ahead_said)
            {
                builder->ahead_said = true;
                _diagnose(builder, diagnostic_kind_t::part_read_ahead, element,
                          "%s in a part begun ahead of its frame's input: what the resolve answered is the last frame's and is being written, so it answers nothing - declare what reads input in the frame", door);
            }
            return true;
        }

        // `declared` is the scale the item is declared at now: what an item with nothing resolved
        // says, so a division by `item_t::scale` is never by 0.
        static item_t _resolved_of(_builder_t *builder, uint64_t id, uint32_t element, const char *door, float32_t declared)
        {
            item_t result = {};
            result.scale = declared;
            if (_ahead_of_resolve(builder, element, door))
            {
                return result;
            }
            _context_t *state = builder->state;
            if (!id || !state->resolved.count)
            {
                return result;
            }
            uint32_t index = _id_set_find(&state->resolved.by_id, id);
            return index ? state->resolved.items[index - 1] : result;
        }

        // **What a hover-only item cannot take**: every option that only a press or the keyboard
        // reaches is named in one diagnostic - none of them does anything on it. A press is never its
        // (`_press_element`), so what only a press reads is left as declared; **cleared are only what
        // something else reads**: `focusable` and `tab_stop` (the keyboard's one rule - it never lands on
        // the item), `keys` and `pad_buttons` (routed outward from the focused item to its ancestors, and to
        // the top items with nothing focused - a hover-only item round a focused one would take them),
        // `drag_source` (`drag_pick_up`, which the app asks, not a press; and it makes `drag`), and `drag`
        // (the declaration's own `drag_button_not_taken`, which would say a second thing of one mistake).
        static void _hover_only_refuse(_builder_t *builder, uint32_t element, item_options_t *options)
        {
            struct _refused_t
            {
                bool set;
                const char *name;
            };
            const _refused_t refused[] = {
                {options->focusable, "focusable"},
                {options->tab_stop, "tab_stop"},
                {options->buttons != 0, "buttons"},
                {options->drag_buttons != 0, "drag_buttons"},
                {options->enclosed_buttons != 0, "enclosed_buttons"},
                {options->drag, "drag"},
                {options->drag_source != nullptr, "drag_source"},
                {options->drag_target != 0, "drag_target"},
                {options->repeat, "repeat"},
                {options->relative_pointer, "relative_pointer"},
                {options->key_count != 0, "keys"},
                {options->focus_key_count != 0, "focus_keys"},
                {options->text_input, "text_input"},
                {options->type_ahead, "type_ahead"},
                {options->pad_button_count != 0, "pad_buttons"},
            };
            char names[256] = {};
            size_t used = 0;
            for (uint32_t index = 0; index < PYCO_COUNT_OF(refused); index++)
            {
                if (refused[index].set && used < sizeof(names))
                {
                    used += (size_t)snprintf(names + used, sizeof(names) - used, "%s%s", used ? ", " : "", refused[index].name);
                }
            }
            if (!used)
            {
                return;
            }
            _diagnose(builder, diagnostic_kind_t::hover_only_takes_input, element,
                      "a hover_only item given %s: a press is never its and the keyboard never lands on it, so none of them does anything on it", names);
            options->focusable = false;
            options->tab_stop = false;
            options->keys = nullptr;
            options->key_count = 0;
            options->focus_keys = nullptr;
            options->focus_key_count = 0;
            options->pad_buttons = nullptr;
            options->pad_button_count = 0;
            options->drag_source = nullptr;
            options->drag = false;
        }

        // **An item in an abandoned frame answers its input**: what the resolve made of the last frame for its
        // id, so a press resolved this frame is not swallowed - only no element is made. `_resolved_of` reads one thing of
        // this frame's element, the scale it says when nothing was resolved: here the last whole frame's element of that
        // id gives it, or the context's own scale where that frame had none.
        static item_t _abandoned_item(_builder_t *builder, uint64_t id, const char *door)
        {
            const _frame_t *last = _last_ended(builder->state);
            uint32_t element = last && id ? _id_set_find(&last->ids, id) : 0;
            item_t result = _resolved_of(builder, id, 0, door, element ? last->elements[element].scale : builder->scale);
            result.element = {};
            result.id = id;
            result.state = _item_state(&_scope_now(builder), result);
            return result;
        }

        static item_t _item(builder_t handle, const box_t &box, const item_options_t &options, source_t source, bool container, uint32_t flags = 0)
        {
            _builder_t *builder = _declaring(handle, container ? "begin_item" : "item");
            if (!builder)
            {
                return {};
            }
            const char *door = container ? "begin_item" : "item";
            bool named = false;
            uint64_t would_be = _seed_known(builder) ? _box_id(_seed_now(builder), box.id, box.key, &named) : 0; // the id it has, made or not
            would_be = box.id_root ? box.id_root : would_be;
            uint32_t index = _declare(builder, box, ELEMENT_INTERACTIVE | flags, _box_name(builder, box), source, nullptr, _open_kind_t::box, container, 0);
            if (index && container)
            {
                _declare_tracks(builder, box); // an interactive scroll container - a text area - has thumbs like any other
            }
            if (!index || builder->abandoned || !list_reserve_more(&builder->items, 1))
            {
                if (index && !builder->abandoned)
                {
                    _abandon(builder, "an item");
                }
                return _abandoned_item(builder, would_be, door);
            }
            _element_t *element = &builder->elements.data[index];
            // The element's own state is its box folded over the inherited scope (_own_scope):
            // an item declared with `.disabled` must not take a press, and one with
            // `.forced_state` must draw in that state.
            scope_t own = _own_scope(builder->scopes.data[element->scope], &box);
            uint32_t record_index = builder->items.length;
            _item_record_t *record = &list_push_reserved(&builder->items);
            record->element = index;
            record->id = element->id;
            record->disabled = own.disabled;
            // **A hover-only item is refused first**: what only a press or the keyboard reaches is
            // dropped from its options before anything below reads them, so it is said once, by
            // `hover_only_takes_input`, and no other check is made of an option it does not keep.
            item_options_t declared = options;
            if (declared.hover_only)
            {
                _hover_only_refuse(builder, index, &declared);
            }
            record->options = declared;
            record->options.keys = _copy_chords(builder, declared.keys, declared.key_count);
            record->options.focus_keys = _copy_chords(builder, declared.focus_keys, declared.focus_key_count);
            record->options.hot_keys = _copy_chords(builder, declared.hot_keys, declared.hot_key_count);
            record->options.pad_buttons = _copy_pad_buttons(builder, index, declared.pad_buttons, declared.pad_button_count, &record->options.pad_button_count);
            record->options.drag_source = _copy_drag_source(builder, index, declared.drag_source);
            record->options.drop_target = _copy_drop_target(builder, declared.drop_target);
            if (declared.hit_polygon && declared.hit_polygon_count < 3)
            {
                _diagnose(builder, diagnostic_kind_t::degenerate_polygon, index, "a hit_polygon of %u points: an item is hit by its rectangle where its polygon has no area", declared.hit_polygon_count);
                record->options.hit_polygon = nullptr;
                record->options.hit_polygon_count = 0;
            }
            else
            {
                record->options.hit_polygon = _copy_points(builder, declared.hit_polygon, declared.hit_polygon_count);
                record->options.hit_polygon_count = record->options.hit_polygon ? declared.hit_polygon_count : 0;
            }
            if (record->options.hit_polygon && (declared.hit_outset.x > 0.0f || declared.hit_outset.y > 0.0f))
            {
                _diagnose(builder, diagnostic_kind_t::hit_polygon_with_outset, index,
                          "an item given a hit_polygon and a hit_outset: a polygon says it is less than its rectangle and an outset more, so the polygon wins and the outset is dropped");
                record->options.hit_outset = {};
            }
            if (declared.drag_source)
            {
                record->options.drag = true; // a payload makes the gesture a drag and drop, and rides on it
            }
            if (declared.drag_source && declared.drag_target)
            {
                // `drag_target` hands the gesture to another element - a label scrubbing its value -
                // and a payload is carried from the item it starts on and its outcome told there:
                // one drag cannot be both. The payload is left out, said, and the gesture stays the
                // re-keyed one it was.
                _diagnose(builder, diagnostic_kind_t::invalid_drag_source, index,
                          "drag_source on an item whose drag is re-keyed onto another element (drag_target): a payload is carried from the item it starts on, so it is left out");
                record->options.drag_source = nullptr;
            }
            if (record->options.drag && (_drag_buttons(record) & ~(_accepted_buttons(record) | record->options.enclosed_buttons)))
            {
                // Every button an item drags by is one it takes: `buttons` - and what it takes for a
                // press inside it, `enclosed_buttons` - is the whole truth of what presses an item, so
                // a drag button outside both can never drag.
                _diagnose(builder, diagnostic_kind_t::drag_button_not_taken, index,
                          "an item that drags by a button it does not take (drag_buttons 0x%x, buttons 0x%x and enclosed_buttons 0x%x, the first two the left where they say 0): a press of that button never reaches it, so it never drags by it",
                          _drag_buttons(record), _accepted_buttons(record), record->options.enclosed_buttons);
            }
            if (declared.label)
            {
                record->options.label = _copy_text(builder, declared.label);
            }
            element->item = record_index;
            if (!element->id)
            {
                _diagnose(builder, diagnostic_kind_t::anonymous_item, index, "an item without an id can never be hot, active or focused; give its box an id or a key");
            }
            item_t result = _resolved_of(builder, element->id, index, door, element->scale);
            result.element = {index};
            result.id = element->id;
            result.state = _item_state(&own, result);
            return result;
        }

        item_t item(builder_t builder, const box_t &box, const item_options_t &options, source_t source)
        {
            return _item(builder, box, options, source, false);
        }

        item_t begin_item(builder_t builder, const box_t &box, const item_options_t &options, source_t source)
        {
            return _item(builder, box, options, source, true);
        }

        // The two paths on one element: `_item` declares it and pushes the item record, and the
        // virtual record is pushed against the same element index before it is closed, exactly
        // as virtual_box does it. The container is opened by `_item` (it is a container, so it
        // gets its tracks), and closed here - the solver reopens it around the callback.
        item_t virtual_item(builder_t builder, const box_t &box, const item_options_t &options, const virtual_t &content, source_t source)
        {
            box_t record = box;
            if (!_scrolls_axis(&record, 0) || !_scrolls_axis(&record, 1))
            {
                record.overflow = overflow_t::scroll; // the whole content scrolls under the viewport on both axes
            }
            // ELEMENT_VIRTUAL as well as ELEMENT_INTERACTIVE: the flag is what tells the solver
            // that this element's extent is the virtual content's rather than what its children
            // happen to be, which is what the wheel, the tracks and set_scroll_offset all clamp
            // against - without it a view a million rows tall would scroll by the height of the
            // forty rows it had declared.
            item_t result = _item(builder, record, options, source, true, ELEMENT_VIRTUAL);
            _builder_t *live = _live(builder, "virtual_item");
            if (live && live->abandoned)
            {
                _abandoned_close(live); // opened as a container and closed at once, made or not
                return result;
            }
            if (!live || !result.element.index)
            {
                return result;
            }
            const _open_t *open = list_last(&live->open);
            if (!list_push(&live->virtuals, {result.element.index, content, open->seed, open->scope, false}))
            {
                _abandon(live, "a virtual container");
            }
            _close_element(live);
            return result;
        }

        item_t interaction(builder_t handle, element_t element)
        {
            _builder_t *builder = _live(handle, "interaction");
            if (!builder || !element.index || element.index >= builder->elements.length)
            {
                return {};
            }
            const _element_t *record = &builder->elements.data[element.index];
            item_t result = _resolved_of(builder, record->id, element.index, "interaction", record->scale);
            result.element = element;
            result.id = record->id;
            scope_t own = _own_scope(builder->scopes.data[record->scope], record->box ? &builder->boxes.data[record->box] : nullptr);
            result.state = _item_state(&own, result);
            return result;
        }

        item_t interaction(builder_t handle, const box_t &box)
        {
            _builder_t *builder = _live(handle, "interaction");
            if (!builder)
            {
                return {};
            }
            // The id item(builder, box) will give it, and its state folded exactly as _item
            // folds it - so what a control paints for is what it is then told.
            bool named = false;
            uint64_t value = _seed_known(builder) ? _box_id(_seed_now(builder), box.id, box.key, &named) : 0; // the shadow chain's seed in an abandoned frame
            named = named && value;
            float32_t declared = _open_scale(builder) * _zoom_read(box.zoom); // what item(builder, box) will solve it at, a zoom of its own included
            item_t result = named ? _resolved_of(builder, value, 0, "interaction", declared) : item_t{};
            result.scale = named ? result.scale : declared;
            result.element = {};
            result.id = value;
            scope_t own = _own_scope(_scope_now(builder), &box);
            result.state = _item_state(&own, result);
            return result;
        }

        item_t interaction(builder_t handle, uint64_t id)
        {
            _builder_t *builder = _live(handle, "interaction");
            if (!builder)
            {
                return {};
            }
            item_t result = _resolved_of(builder, id, 0, "interaction", _open_scale(builder));
            result.element = {};
            result.id = id;
            result.state = _item_state(&_scope_now(builder), result);
            return result;
        }

        uint32_t modifiers(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            return builder ? builder->state->interaction.modifiers : 0;
        }

        bool key_held(builder_t handle, application::key_t key)
        {
            _builder_t *builder = _builder(handle);
            return builder ? _is_key_held(&builder->state->interaction, key) : false;
        }

        vector2_t pointer(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                return {};
            }
            // The queue carries pixels, as every rectangle does; what a declaration is written
            // in is points - the points of the scope it is asked in.
            return _scope_points(builder, builder->state->interaction.pointer);
        }

        element_result_t element_result(builder_t handle, uint64_t id)
        {
            element_result_t result = {};
            _builder_t *builder = _live(handle, "element_result");
            if (!builder)
            {
                return result;
            }
            result.scale = _open_scale(builder); // where the element is not present: the scale it is asked at
            if (_ahead_of_resolve(builder, 0, "element_result"))
            {
                return result;
            }
            if (builder->placing)
            {
                // **Inside a box's `placed` call, this frame** - and inside an
                // anchored box's function, what of its root is placed (below): the whole frame
                // is solved by then, so the answer is total - every root, every virtual
                // container's content - and an id this frame did not declare is not present,
                // whatever the frame before held. Nowhere else: inside a virtual container's
                // `declare` only some roots are solved, and one call answering this frame for
                // some elements and the frame before for others is a trap.
                uint32_t index = _id_set_find(&builder->ids, id);
                if (!index)
                {
                    return result;
                }
                const _element_t *element = &builder->elements.data[index];
                if (builder->placing_anchor && (!element->solved || element->hidden || element->root != builder->elements.data[builder->placing].root))
                {
                    // **Inside an anchored box's function, what of its root is placed**:
                    // the call is inside the solve, so an anchored box declared after it,
                    // an element of another root and a hidden one have no place this frame has
                    // finished deciding - and a place it has not finished is no answer.
                    return result;
                }
                result.rectangle = element->rectangle;
                result.clip = element->clip;
                result.hidden = element->hidden;
                result.present = true;
                result.scale = element->scale;
                result.refused = _frame_refused(builder); // this frame's, so far: the whole of it is solved here
                for (uint32_t scroll_index = 0; scroll_index < builder->scrolls.length; scroll_index++)
                {
                    const _scroll_result_t *scroll = &builder->scrolls.data[scroll_index];
                    if (scroll->element == index)
                    {
                        result.content_extent = {scroll->content[0], scroll->content[1]};
                        result.viewport = {scroll->viewport[0], scroll->viewport[1]};
                        break;
                    }
                }
                return result;
            }
            const _frame_t *previous = _last_ended(builder->state);
            uint32_t index = previous ? _id_set_find(&previous->ids, id) : 0;
            if (!index)
            {
                return result;
            }
            const _element_t *element = &previous->elements[index];
            result.rectangle = element->rectangle;
            result.clip = element->clip;
            result.hidden = element->hidden;
            result.present = true;
            result.scale = element->scale; // the scale these pixels were solved at
            result.refused = previous->refused;
            const _scroll_result_t *scroll = _scroll_of(previous, index);
            if (scroll)
            {
                result.content_extent = {scroll->content[0], scroll->content[1]};
                result.viewport = {scroll->viewport[0], scroll->viewport[1]};
            }
            return result;
        }

        bool key(const item_t &item, chord_t chord)
        {
            for (uint32_t key_index = 0; key_index < item.key_count; key_index++)
            {
                if (!item.keys[key_index].repeat && _chord_matches(chord, item.keys[key_index].key, item.keys[key_index].modifiers))
                {
                    return true;
                }
            }
            return false;
        }

        bool key_repeat(const item_t &item, chord_t chord)
        {
            for (uint32_t key_index = 0; key_index < item.key_count; key_index++)
            {
                if (_chord_matches(chord, item.keys[key_index].key, item.keys[key_index].modifiers))
                {
                    return true;
                }
            }
            return false;
        }

        uint64_t dragging(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            if (!builder)
            {
                return 0;
            }
            // The payload's source while this frame shows one in flight, held or carried - for a
            // held one that is the gesture's own item - and otherwise the item whose gesture is a
            // drag. With a bare gesture beside a carried payload the payload's source is the
            // answer: it is what a tooltip, an image and `drag_place` are about.
            const drag_payload_t *shown = builder->state->resolved.drag;
            if (shown && !shown->ended && shown->source)
            {
                return shown->source;
            }
            return builder->state->interaction.dragging ? builder->state->interaction.drag_id : 0;
        }

        uint64_t focused(builder_t handle)
        {
            _builder_t *builder = _builder(handle);
            return builder ? builder->state->interaction.focused : 0;
        }

        bool focus_within(builder_t handle, uint64_t id)
        {
            _builder_t *builder = _live(handle, "focus_within");
            if (!builder || !id)
            {
                return false;
            }
            const _frame_t *previous = _last_ended(builder->state);
            if (!previous)
            {
                return false;
            }
            // **Where nothing is focused and a layer that took the keyboard is open, the keyboard is
            // in that layer**: a menu takes the keyboard and highlights nothing until a key says so
            // (layers.cpp, the open), so `focused` is 0 while it is up. The holder is then the
            // innermost such layer that is not leaving - its root element is named after it - and
            // the walk below goes up from there as from any element. **In the frame a layer opens
            // in**, its root is not yet in the frame read - it opened at that frame's end - and in
            // that frame the keyboard was where it was when the layer opened: its `focus_restore`.
            uint64_t holder = builder->state->interaction.focused;
            if (!holder)
            {
                const _layer_state_t *holding = nullptr;
                for (uint32_t layer_index = 0; layer_index < builder->state->layers.length; layer_index++)
                {
                    const _layer_state_t *layer = &builder->state->layers.data[layer_index];
                    if (layer->took_focus && !layer->leaving && (!holding || layer->order > holding->order))
                    {
                        holding = layer;
                    }
                }
                if (holding)
                {
                    holder = _id_set_find(&previous->ids, holding->id) ? holding->id : holding->focus_restore;
                }
            }
            if (!holder)
            {
                return false;
            }
            uint32_t element = _id_set_find(&previous->ids, id);
            if (!element)
            {
                return false;
            }
            // Up `parent` and **through** every root: a floating root's parent is the element that
            // was open where it was declared, so a layer opened from inside the element walks back
            // into it - where `_is_within`, the hit test's question, stops at a root.
            for (uint32_t node = _id_set_find(&previous->ids, holder); node; node = previous->elements[node].parent)
            {
                if (node == element)
                {
                    return true;
                }
            }
            return false;
        }

        void focus_default(builder_t handle, uint64_t id)
        {
            _builder_t *builder = _live(handle, "focus_default");
            if (!builder || !id)
            {
                return;
            }
            // The first of the frame wins rather than the last: a weak request is a fallback,
            // and the outermost thing that offers one is the one that means it.
            if (!builder->focus_default_requested)
            {
                builder->focus_default_request = id;
                builder->focus_default_requested = true;
            }
        }

        void focus(builder_t handle, uint64_t id, focus_reason_t reason)
        {
            _builder_t *builder = _live(handle, "focus");
            if (!builder)
            {
                return;
            }
            builder->focus_request = id;
            builder->focus_requested = true;
            builder->focus_request_ring = reason != focus_reason_t::pointer;
        }

        bool wants_mouse(context_t context)
        {
            const _context_t *state = _context(context);
            return state && state->interaction.wants_mouse;
        }

        bool wants_keyboard(context_t context)
        {
            const _context_t *state = _context(context);
            return state && state->interaction.wants_keyboard;
        }

        bool wants_gamepad(context_t context)
        {
            const _context_t *state = _context(context);
            return state && state->interaction.wants_gamepad;
        }

        input_source_t last_input(context_t context)
        {
            const _context_t *state = _context(context);
            return state ? state->interaction.last_input : input_source_t::none;
        }

        // The group's, as the motion scale is: every window of an application answers a press on a
        // track the same way. Nothing is asked of a frame - the setting draws nothing, and the next
        // press reads it.
        void set_scrollbar_press(context_t context, scrollbar_press_t press)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: set_scrollbar_press: invalid context");
                return;
            }
            state->share->scrollbar_press = press;
        }

        scrollbar_press_t scrollbar_press(context_t context)
        {
            const _context_t *state = _context(context);
            return state ? state->share->scrollbar_press : scrollbar_press_t::page;
        }

        // A game turns the pad's navigation on for its menu and off for play, in one context:
        // the HUD's buttons are tab stops a d-pad press would put the cursor on, and the pad is
        // the player's while nothing is being walked. `pad_buttons` is untouched by it, being the
        // component's door and not the navigation's. A direction held at the moment it is turned
        // off is dropped, or it would go on repeating into a menu nobody is walking.
        void set_gamepad_navigation(context_t context, bool enabled)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: set_gamepad_navigation: invalid context");
                return;
            }
            state->gamepad_navigation = enabled;
            state->spatial_navigation = state->spatial_navigation_requested || enabled;
            if (!enabled)
            {
                state->interaction.pad_direction = application::key_t::none;
                state->interaction.stick[0] = 0;
                state->interaction.stick[1] = 0;
            }
        }

        void set_cursor(context_t context, application::cursor_t cursor)
        {
            _context_t *state = _context(context);
            if (state)
            {
                // The flag, not the value: the arrow is a cursor an app may need to insist on
                // - over a control it is driving with a gesture of its own - and asking for it
                // read as "nothing asked" while the value alone carried the answer.
                state->interaction.cursor = cursor;
                state->interaction.cursor_requested = true;
            }
        }

        application::cursor_t cursor(context_t context)
        {
            const _context_t *state = _context(context);
            return state ? state->interaction.resolved_cursor : application::cursor_t::arrow;
        }

        uint64_t _hot(context_t context)
        {
            const _context_t *state = _context(context);
            return state ? state->interaction.hot : 0;
        }

        uint64_t _active(context_t context)
        {
            const _context_t *state = _context(context);
            return state ? state->interaction.active : 0;
        }

        uint64_t _focused(context_t context)
        {
            const _context_t *state = _context(context);
            return state ? state->interaction.focused : 0;
        }

        uint32_t _layer_count(context_t context)
        {
            const _context_t *state = _context(context);
            return state ? state->layers.length : 0;
        }
    } // namespace ui
} // namespace pyco
