# application: windows, scaling, input

The process module. `init()` starts SDL, the loop - `run`, or `poll()` - turns and calls the
app's frame, windows are handles (`window_t`) and everything about a window takes the handle first. This page
covers what `api.md` only lists: the loop, the scaling model, window state, custom titlebars,
cursors, the application's icon.

## The loop

One turn of the loop is an **iteration**: the temporary allocator is reset (`allocator_temporary_reset`, which a host
with a loop of its own calls itself, and an app inside this loop never does - and a wait with nothing owed is the
scratch's idle edge, closing its window of rewinds once, so a spike's scratch is given back after two idles),
the OS is pumped,
the clock moves on, the events the pump left are told once - `events()`, `key_pressed` and the
rest are that iteration's - and every system's update runs: worker results are delivered, the
mixer is updated, a watcher scans. **A frame follows an iteration** - every one, but under a row
of the pacing that waits for a reason (`on_demand`, below), where an iteration that had nothing
for the app is followed by none. There are two forms of the loop, both made of that one iteration.

```cpp
static void frame(void *user_data)      // the app's frame, as a function
{
    app_t *app = (app_t *)user_data;
    ... input, ui, begin_frame / begin_window / passes / end_frame ...
}

application::run(frame, &app);          // returns when quit is requested
```

```cpp
while (application::poll())             // iterations until one a frame follows: the body is that frame
{
    ...
}
```

What decides between them is one fact: **the OS can hold the main thread inside the pump.**
On macOS it does for as long as a window's edge is dragged; on Windows while a window is
resized or moved, and while a menu is open. A `while (poll())` program stands still there -
the picture is stretched under the dragged edge, worker results wait, a game's clock stops -
until the button comes up, because `poll()` has not returned and there is nothing it could
call.

- **`run` is for a program with a window a person resizes.** pyco base calls the frame after
  each iteration a frame follows - exactly as often as the loop above runs its body - and, while
  the OS holds the pump, on every tick the OS grants, each after a whole iteration of its own:
  the events queued since the last one told, the clock moved, the updates run. The window is
  redrawn as it is resized, at the size it has, and nothing of the app stands still under the
  held button. The frame does not know which of the two it is, and has no reason to.
- **`poll()` is for the rest**: a test, a headless tool, a program small enough not to care.
  `examples/minimal` is on it on purpose, and so is each example of one feature - its picture
  moves with the clock and nobody resizes it to look at anything - with the reason in its first
  comment. Every tool and every game in `examples/` is on `run`. A selftest that steps its own
  frames keeps them on `poll()`, before `run` or instead of it: `poll()` inside `run` is refused.

What that covers, said exactly: the **resize on macOS**; **resize, move and menus on Windows**.
The macOS menu bar's own tracking holds the pump as well and is not ticked - the program
stands for as long as a menu is open, under either form. During a resize the ticks are
**SDL's timer's, inside the OS's loop** - sixty a second on macOS whatever the display's rate -
so a resize is redrawn at that rate and no faster.

Rules of `run`:

- It returns when quit is requested - `request_quit`, a window's close button, the OS - and
  calls **no frame after the iteration that found so**, as `while (poll())` runs no body after
  the `poll()` that returned false. A quit asked for while the OS holds the pump - from a frame
  of a resize, or a signal - is answered when the button comes up: the pump has to return.
- **An app that answers the quit** (`description_t::app_answers_quit`): the OS's quit
  and the close of a window that is not `no_quit_on_close` are told as the event
  `quit_requested`, end nothing, and a frame follows - the app asks what it asks (unsaved work)
  and ends the loop with `request_quit`, or does not. On macOS every way out comes through one
  door, SDL's `-terminate:`: Command+Q (SDL's own menu item), the Dock's Quit and a logout (the
  `kAEQuitApplication` event); SIGINT and SIGTERM come through SDL's signal handlers to the same
  event, SDL telling none of them apart. A logout waits on an app that asks, and is cancelled by
  the system if the app keeps it waiting. Several in one iteration are several events.
- **An app that answers the close key** (`description_t::app_answers_close_key`): on macOS a
  key a menu item holds reaches the app as a key - SDL tells it first - and then AppKit's menu as
  the item's action, so Command+W was the app's answer and then the Window menu's Close, the key
  window's close, which for an app's last window is the quit. With the flag the bar's Close (found
  by its action, `performClose:` - SDL's, or a bundle's own) keeps its place and gives up its key
  equivalent, and the key is the app's alone; a click on Close is still the window's close. The
  bar is the process's and outlives `shutdown`, so each `init` settles it, either way: a later init
  without the flag gives the key back. With it, Command+W no longer closes a window of the
  system's over the app either - a file panel, the About panel - which close by their own
  buttons. Windows and Linux put up no menu bar, and Control+W already reaches the app alone: the
  flag changes nothing there. The flag serves an app that keeps the platform's bar: an app's own
  bar (`set_menu_bar`, below) holds no Close of the system's, and the flag's walk finds nothing.
- Not from inside a frame, and neither are `poll()` and `shutdown()`: each is asserted and
  refused. A null frame is refused.
- What runs **inside the pump** - a hit test, a clipboard provider - keeps nothing in
  `allocator_temporary()` past its own return: a frame may be called before the pump returns,
  and its iteration resets that allocator.
- A frame that opens a message box, or changes a window's state in a way SDL waits for, runs
  the OS's loop from inside itself; a tick that arrives there is not a second frame on top of
  the first. It is told afterwards as `window_exposed`.
- **A frame never waits on a thread that pushes an SDL event.** SDL calls its event watches
  with the watch list's lock held, and a frame of a resize runs inside that dispatch - so an
  SDL event another thread pushes meanwhile waits in `SDL_PushEvent` until the frame returns,
  and a frame that waits on that thread never returns: an app's worker pushing a user event
  through `pyco_sdl.h` while the frame is in `jobs::wait` on it. It happens only during a
  resize, which is the worst time to find it. pyco base's own threads push no SDL event.

## Pacing

How often the loop turns is a policy the app states **once for each level of activity**, and the
library switches between them at the edge. A game says nothing at all, or its own rate behind
another application; a tool says it draws only when there is something to draw. Its settings
screen maps onto the table field for field.

```cpp
// a game: nothing - `{}` in every row is thirty a second behind another application, the display's rate in front
// a tool, at rest at every level until there is a reason to draw:
application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand()});
// ... thriftier behind another window:
application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand(10.0f)});
// captured or streamed while the capturing application is the one in front: its full rate behind it
application::set_pacing(application::activity_t::background, application::pacing_uncapped());
```

A row is a `pacing_t` - `maximum_rate`, `on_demand`, `uncapped` - and the three helpers are the
three common rows as values: `pacing_capped(rate)` draws all the time and no more than `rate` a
second, `pacing_on_demand(rate = 0)` is at rest until there is a reason and `rate` at most when it
moves, `pacing_uncapped()` is as many as the machine makes. Anything else is written by its
fields: at rest and with no ceiling when it moves is `{.on_demand = true, .uncapped = true}`.
`set_pacing(level, row)` says one row; `set_pacing({.foreground = ..., .background = ...})` says
the whole table, a row left out being `{}`. Both are said after `init`, and refused before it.

### What a level is held to with nothing said

`{}` in a row is "nothing said", and each level then has the library's own:

| level | with `{}` |
|---|---|
| `foreground` | no cap: a frame every iteration, as fast as the present allows - the display holds a program somebody is looking at |
| `background`, a window on show | `BACKGROUND_RATE`, thirty a second (the configuration's) |
| `background`, no window on show | no cap: a headless tool, a selftest and a benchmark turn as fast as they did |
| `unseen` | `UNSEEN_RATE`, thirty a second: nothing is drawn, and nothing of the OS's holds the loop |

**Behind another application somebody can still see the picture and is looking somewhere else**:
a game beside its guide, a log on a second display. Thirty is half the work of sixty and still
motion; and where the display does not hold such a window - one that opens behind another
application and is never brought forward is not held by vertical sync - it is what keeps the loop
from running as fast as the machine makes it. Not ten: a tenth of a second a frame is at or past
the clamp a simulation puts on its step, so a game behind another window would run in slow
motion.

**The app's own word wins.** A `maximum_rate` in a row is that rate, above the level's own or
below it, with a window on show or without. `uncapped` is no ceiling at all - the app's or the
library's - at any level, and wins over a rate said beside it, both kept as given: a settings
screen's check box, unchecked, has its number back. At `unseen` that is a loop nothing holds,
asked for by name. A row that says only `on_demand` keeps the level's own rate: a reason, and
then the slot.

**A rate that is no rate is nothing said**: negative, not a number, or one whose period cannot be
counted on the clock - above the clock's own frequency, an infinite one among them, or so small
that its period is past the counter's range. So a number passed to mean "no cap" - infinity, a
billion - reads the level's own, thirty behind another window. `uncapped` is how no cap is said.

`pacing(level)` answers the row as the app said it, and `maximum_rate(level)` the rate the loop is
held to at that level as things stand - the row's, else the level's own, 0 where nothing holds it.
The second moves with no change of activity, when the app shows or hides a window behind another
application; there is no event for it, and what prints it asks.

Two things follow from a loop that turns thirty times a second behind another window. **What
waits for a turn waits up to a thirtieth of a second there**: a worker's result handed to the
main thread (whose queue is bounded - a fan-out that hands over more than it holds inside one
period is refused, as it is under any cap), a dialog's answer, the events of the OS. And **a run
that counts frames takes its time**: an example started from a script, behind the terminal that
started it, with `--frames 30` is a second long.

### Activity

It is the process's - `application::activity()` - decided once an iteration, after its events are
told. A window is **on show** where the app has it so: made shown, or shown with `show()`, and not
hidden with `hide()` since - whatever the OS has done with it meanwhile. A child window
(`window_description_t::parent`) goes with its parent: under a window the app has hidden it is not
on show, whatever was asked of the child itself, and it is back on show when its parent is.

| level | when |
|---|---|
| `unseen` | it has a window on show and **nobody can see any window it has on show**: each is minimized, occluded, or hidden by the OS along with the application (macOS: Command-H, Hide Others). Decided first: a window minimized with its application still the one in front is unseen |
| `foreground` | the application is the one in front - asked of the platform where it says (macOS: the active application), and elsewhere, a window of it has the keyboard. A file dialog or a message box of its own in front of its window is still in front, and focus going from one of its windows to another is no change |
| `background` | anything else: another application is in front, or the process has no window on show |

SDL has one flag for a hidden window and two askers for it: the app that hid its own window, and
the OS that hid the application and every window with it. So pyco base keeps what the app asked -
`window_description_t::hidden` and `hide()`, until SDL says the window is shown again, which is
what `show()` causes - and reads SDL's flag beside it: a window the app has on show that SDL calls
hidden is one the OS hid, and nobody can see it. `is_visible` goes on answering SDL's flag. (A
window shown through SDL itself, past `show()`, is therefore on show from that moment;
`pyco_sdl.h` says the rest.) One thing is SDL's own: `hide()` of a window while the OS
has the application hidden does nothing to it, SDL finding it hidden already, and it comes back
with the application.

`activity_changed` is told when the level moves, with `event_t::activity` the level it is now -
after the iteration's other events, and always: like an event that ends something it is told past
the cap on events, since what pauses on it would otherwise go on believing it is in front.

### A cap: `maximum_rate`

An iteration, and the frame after it, begin at a **slot**, and the slots are `1 / maximum_rate`
apart **on a grid**, so a cap of 60 is sixty a second and not sixty less the lateness of every
sleep. There is no busy wait. A frame that begins within an eighth of a period after its slot -
the configuration's `PACING_SLOT_TOLERANCE` - keeps the grid; one that begins later, because the
frame before overran or the machine was late, takes the grid up as though it had begun an eighth
late and no later: a hitch is made up for by that eighth, and never with a burst. **While the
level stands, two frames are never nearer than seven eighths of a period.** What a cap does not
do is hold a rate whose eighth of a period is shorter than the machine is late to a slot: with no
busy wait, a cap of several hundred runs under itself.

While the loop waits for a slot the OS goes on being answered - a hit test, a window resized - and
the events wait with it, to be told at the slot. **A change of activity ends the wait**, whatever
the slot: a game held to two frames a second behind another window answers the click that brings
it forward at once, and that frame may be as near the one before it as the click was. Begun before its slot, it takes the grid up afresh - the frame after it is a period on, by the rate then in force. In the `poll()` form the wait is inside `poll()`. A quit is an event like any other here: one
the OS queues while the loop waits - the close button, a signal - is told at the slot, so at one
frame a second it is answered up to a second later. Only a quit the app has already asked for
(`request_quit`) is not held to a slot.

- **A cap is for less than the display gives.** Beside a present that waits for the display, a cap
  spaces the begins and the present adds its own wait. At the display's own rate the two beat - two
  clocks a few hundredths of a hertz apart - and a frame is shown twice every few seconds. For the
  display's rate, say no cap.
- **Through a resize a cap lands on the OS's ticks.** The frames of a resize come on SDL's timer,
  sixty a second, and a tick is a turn once seven eighths of a period have passed since the last
  turn began: 60 is 60, 30 is 30, 45 is 30 too, and a cap just under a divisor of sixty is that
  divisor - the timer is not exact, and asked to the tick a cap of 30 would be thirty or twenty by
  its jitter.
- **`delta_time()` is the time from one frame to the next**, and after a wait it is long. The ui
  clamps its own; a game steps its simulation as it always had to after a hitch.

### A loop at rest: `on_demand`

With `on_demand` the loop turns when there is something to turn for and the process sleeps
otherwise. What it turns for:

- an event of the OS's - input, a window moved or uncovered, a file dropped;
- `application::wake()`, from any thread;
- what a system of pyco base's is owed: a worker's result handed to the main thread
  (`jobs::run_on_main`), a dialog's answer, a watcher's next look at its files, a shader compiled
  for an editor;
- a frame the app asked for by a time (`request_frame`);
- a change of activity;
- a signal that asks the process to quit (SIGINT, SIGTERM);
- the first turn, of `run` and after `init`.

**A turn is a frame only where it has something for the app.** The loop turns for a system as
readily as for the app - a watcher has to look at its files - and a turn that found nothing for
the app calls no frame: its updates run, and the process is at rest again.

| the iteration | a frame follows |
|---|---|
| told an event (`event_count()` is not 0) - input, a window's, a drop, `activity_changed` | yes |
| was asked for by `wake()` | yes |
| came at the time a `request_frame` asked by | yes |
| ran a job on the main thread (`jobs::run_on_main`) | yes |
| delivered a dialog's answer | yes |
| found a watched file changed | yes |
| is the first, of `run` and after `init` | yes |
| was a watcher's look that saw no change | no |
| was a pump made to find a pad, or to ask one that is open, with no button's event in it | no |
| took an event of the OS's that pyco base tells nobody of (a stick's motion among them) | no |
| found quit | no - and `run` returns |

**So whatever an iteration handed the app, the frame that reads it follows that very iteration**:
what a callback put in `allocator_temporary()` is there for it, and so are a watcher's events,
which are valid for the iteration that found them.

**What has no event is asked for.** A stick held off its rest, a clock on the screen, an animation -
anything the app reads by polling or moves by itself - is no event and no reason for a frame. An
app at `on_demand` that draws such a thing calls `request_frame` from its frame for as long as it
wants to be drawn:

```cpp
static void frame(void *user_data)
{
    ...
    if (animating || stick_is_held)
    {
        application::request_frame();       // the next iteration is a frame
    }
    else if (clock_is_shown)
    {
        application::request_frame(1.0);    // ... or one a second on, where none comes sooner
    }
}
```

`request_frame(seconds)` is the main thread's; the nearer of several wins and a time below nothing
is now. **A time of no end asks nothing**: infinity, and any number of seconds past what the clock
can count, is no time at all - what was asked before it stands, and "never" may be handed over as
it is. **It stands until a frame is about to be called and is put down there**, so it is not a
timer: one asked inside a frame is the next frame's, and a frame that still wants one asks again.
A request made by a callback an iteration delivers - a job run on the main thread, a dialog's
answer - is put down by the frame that follows that iteration: with no time it is that frame, and
with a time later than that frame it is asked again from the frame. Under a row that does not wait
for a reason it changes nothing. A program that moves all the time - a game - is not at rest and
does not say `on_demand` at all.

**What the loop owes is read at a frame's end**: `application::demand()` says how soon a
frame the app asked for, a turn a system asked for (a watcher's next look, a change settling) and the
gamepad search are due, whether a wake waits, and what this frame's iteration had for the app
(`DEMAND_FIRST`, `DEMAND_EVENT`, `DEMAND_WAKE`, `DEMAND_ASKED`, `DEMAND_DELIVERED`) - worked out as
`on_demand` would whatever row is in force. A ui context's own clocks are not in it: a context hands
them to the loop only while its window can be seen, so a check reads `ui::next_frame` beside it.
**A turn that is no frame counts**: a poll's look four times a second draws nothing and still wakes
the process. Every tool's `--rest` asks one verdict of it, `application::rest_judge`: a state is at
rest at a frame with nothing for the app whose nearest asking - the loop's and every context's - is
past `REST_WINDOW` or never, and has failed where no such frame comes within the window, with what
asked named (`rest_describe`).

**After a rest `delta_time()` is the whole of it** - from the frame before to this one, seconds or
hours. What steps by it does what a game's simulation already had to after a hitch: it cuts the
step to a bound it names, larger than the period of any rate the program is held to, so a frame on
time is never cut. And what *begins* to move in that frame begins at nothing, the delta belonging to
what was already moving - the ui's own rule (`ui::delta`, and every clock of the core's).
`examples/audio`'s orbit and `examples/hot_reload`'s picture do both.

**What a program at rest owes beyond saying so** is whatever it shows that no event announces, and
each tool in `examples/` says what that was for it. A thumbnail decoded on a worker lands through
`jobs::run_on_main`, whose iteration brings its frame (`assets`); a shader compiled on a worker
wakes the loop, and a file changed on disk is a watcher's change (`code_editor`, `hot_reload`); a
log line from another thread is the app's own sink writing the ring and then calling `wake()`
(`diagnostics`); and what the app reads by polling while it moves - the mixer's playhead, a fade
that ends with no event - is asked for while it moves (`audio`). Each tool has a `--rest`: its
window hidden and every level held to sixty, left alone until it asks for no frame within two
seconds, and exit 1 naming what it was showing where it does not come to rest.

**A game behind another window** is a setting, and the table is the whole of it: `examples/game_ui`'s
settings page has the row a game's settings screen has - the library's own (thirty with a window
on show), full rate, thirty, ten, or paused - which is one `set_pacing` of the background row, the
library's own first and selected at start so a person can go back to it, and `unseen` left `{}`.
`examples/survivors` does the other thing a game does: going behind another window, or nobody
being able to see it, pauses it as P does, and it stays paused until Resume - being brought
forward again is not playing it. While its clock stands it says `on_demand` at every level, from
the frame, as the state moves.

**A ui context asks for its own frames.** After every frame a `ui::context_t` made while the
application is up has handed over the time it next needs one with no input - the frames it
takes to come to rest after an event, and every clock the ui core keeps: a value on its way, a
layer coming or going, an eased scroll, a held press's repeat, a drag resting at an edge or over
something that springs. `ui::request_frame(builder, seconds)` is the same door for what an app
draws by the clock, and `ui::next_frame(context)` the answer for a host with a loop of its own
(`docs/ui.md`, "When a context next needs a frame"). A context whose window nobody can see asks
for nothing. **The component library asks the same way**: a caret for its next
flip, and only in a window that has the focus; a tooltip for the frame its delay ends in; the game
family's pulse for every frame it is drawn under its threshold and an animated sprite for its next
step; a calendar showing the clock's today for the next local midnight; the code view for its
debounce, its lexer and its find walk while they are short of what it draws; the grid's
auto-scroll while it travels (`docs/ui.md` lists them). So a tool built from it comes to rest
under `on_demand`. A window behind another application shows no caret.

Beside a `maximum_rate` both hold: the loop waits for a reason and then for its slot, so a mouse
that reports a thousand times a second under a cap of 60 is sixty frames. With no cap it is a frame
for every batch of events, as many as the machine makes where the present does not wait for the
display: **`on_demand` says when a frame may be left out, not how many may be drawn**, and there is
no cap but the level's own unless the app says one. **The grid is of turns**: a turn that was no frame took its slot as
a frame does, so a reason for a frame that comes just after one waits what is left of a period, as
it would after a frame - and a frame asked by a time is at the slot at or after that time, a period
late at most. It costs no frame: a turn with a reason for a frame is a frame, whatever else it
served.

While the OS holds the loop - a window's edge dragged - its ticks ask the same two questions: a
tick with nothing to turn for is nothing at all, so under a held button with the mouse still
nothing is drawn; a tick that turns for a system alone is that iteration and no frame; and a
worker's result is still delivered within a tick, with its frame. (Every tick leaves a
`window_exposed` in SDL's queue, and SDL takes it out again as it sends the next: a tick finds
none. The last one is told when the hold ends, in the turn of whatever ended it.)

**`wake()`** is what a thread of the app's own calls when it has something for the frame to show:
a turn of the loop, and a frame after it. Any number of wakes before the loop turns are one turn
and one frame; none is lost, whatever the loop is doing when it comes; its caller waits on
nothing. It is not for a signal handler. Before `init` and after
`shutdown` it does nothing.

**What keeps a process off nothing at all**, since a loop at rest is counted in wakeups:

| | a loop at rest |
|---|---|
| nothing else alive, `no_gamepads` | asleep in the OS until something happens |
| a watcher | a turn for each look, four a second at its default interval - and no frame, until a look finds a change |
| the gamepad subsystem started, no pad open | a pump every `GAMEPAD_ENUMERATION_INTERVAL` (3 s), which is how SDL finds a pad plugged in |
| a pad open | a pump every `PACING_SLICE` (8 ms): nothing of the platform's wakes for a button, SDL reads a pad when it is pumped - and a turn, with no frame, for whatever a stick off its rest reports: an app that draws from a stick asks for its frames (`request_frame`) |

**Where the wait is the platform's own**: macOS. Elsewhere it is sleep in slices of `PACING_SLICE`
with the OS pumped between them, and `on_demand` there is a poll at that rate - a look a slice,
a hundred and twenty-five a second by the arithmetic and fewer as sleeps land late, and no frame -
until that platform's wait is built. There is no ceiling on how long a loop at rest waits.

**A signal** wakes the loop where SDL takes the signal - it does where nobody had - and the quit is
then told as it always was. A program with a signal handler of its own keeps it, SDL leaving it
alone, and owns how its loop hears of it.

Two things reach a loop at rest late, both through SDL and both said in `pyco_sdl.h`: an SDL
event a thread pushes is told when the loop next turns unless that thread calls `wake()` after its
push; and `SDL_RunOnMainThread` from a thread runs when the loop next pumps.

### A window nobody can see

**It is not drawn.** `graphics::begin_window` answers false for a window that is on show and
minimized, occluded or hidden by the OS, before it asks for a swapchain texture, and a software
ui's `present` rasterises nothing - except in the frame a screenshot was asked of, which is made,
seen or not. An `unseen` process therefore presents nothing, and nothing of the OS's holds its
loop: where its row says no rate it is held to `UNSEEN_RATE` frames a second (the configuration's,
30 - no more than a process somebody can see is held to) and not left to spin; a row that says a
rate is that rate, and one that says `uncapped` is held to nothing. **`UNSEEN_RATE` is a
ceiling**: an OS that holds back the timers of a process nobody can see lowers it. One consequence of not drawing: a
window that is covered is drawn no times a second, so whatever captures it gets a still.

### What it costs, and the three numbers

- `PACING_SLOT_TOLERANCE` (an eighth): what "at its slot" means, for a frame the loop waited for
  and for one a tick grants.
- `PACING_SLICE` (8 ms): the longest the loop goes without pumping the OS while it waits - how late
  a click that brings a capped game forward is answered - and, where the wait is in slices, the
  wait itself.
- `PACING_LAST_STEP` (1 ms): the wait stops this far short of its slot and sleeps the rest. A timer
  fires late by a share of its interval, up to a cap the OS keeps, and the last sleep, being short,
  has the least leeway a sleep has; where the machine's leeway is longer than this the sleep before
  the last passes its slot, and the grid's tolerance takes that up. How late a begin then is, is the
  machine's to say: the core suite prints it for each wait and asks nothing of it.

`examples/cube` shows all of it: its read-out says the level and the rate the loop is held to
there, three fields say a cap for each level and a box beside each says none at all,
`cube --cap background=10` says one from the command line, `cube --cap background=uncapped` says
none, and `cube --on-demand foreground` makes the cube stand still until the mouse moves, a key is
struck or the window's edge is dragged. It logs a line whenever the level or that rate is another
than it last said - the level, the rate, and whether the rate is the cap said for it or the
library's own - since the read-out is on the very window a hand has just covered. Beside a flag that counts frames
(`--screenshot`, `--close-after`) it asks for its own next frame, `request_frame()` from its frame,
until the count is reached - what any program does that moves with nothing happening to it - so
such a run still ends by itself.

`description_t::no_gamepads` is for a process that takes no gamepad: the subsystem is not started,
none is opened or polled, and the gamepad calls answer as they do with no pad on the desk.

## The display

**Where nothing is said the display may sleep**, as the OS's settings say: a tool left open
overnight goes dark as a native tool does, and a program at rest under `on_demand` is at rest from
where the person sits too. SDL keeps the display awake from the start of its video subsystem unless
told otherwise ("most things using SDL are games"), so `init` tells it, at every `init`. An
environment variable `SDL_VIDEO_ALLOW_SCREENSAVER` outranks that - the person's word - and the
display is then kept awake from the start.

```cpp
application::keep_display_awake(true);   // a game while it is played, a player while it plays
application::keep_display_awake(false);  // its pause screen, the end of the film
bool awake = application::display_kept_awake();
```

**A call and not a setting**, because what wants the display awake changes as a program runs; main
thread, after `init` (refused and said before it). The word is the process's - one display, one
assertion - and **the app's alone**: pyco base takes the display awake for itself in no case, a
benchmark, a selftest and the suites included, and lets nothing go behind the app's back - a
program nobody can see keeps what it said, and one that would let go there watches that edge
already (`activity_changed`). A pad's input is no activity the OS counts on every platform, which is
why a game played with one says it. `shutdown` gives it back, and a second application in the
process starts with the display allowed to sleep.

`display_kept_awake()` asks SDL and keeps no copy, so a program that called SDL itself through
`pyco_sdl.h` is read as it left it. On each platform: macOS takes a power assertion
(`pmset -g assertions` names it, "<app> using SDL_DisableScreenSaver"); Windows calls
`SetThreadExecutionState`; X11 and Wayland ask over D-Bus to inhibit the screen saver, and else X11
suspends the X screen saver and Wayland gives each window an idle inhibitor. Two differences: X11's
extra nudge every thirty seconds is made from the pump, so it stops while an `on_demand` loop rests
(the inhibit holds without it); and on Wayland with no D-Bus nothing is held until a window exists.
The one place the answer can say awake with nothing held is a video driver with no screen saver of
its own (SDL's dummy and offscreen drivers), where the call is refused and says so.

In the examples, each where its run is not scripted: `survivors` while its clock moves, `game_ui`
on the pages that are play, `node_ui` while it is playing, `motion` while Play is on; `cube` has a
box for it and `--keep-awake`, which is the by-hand check with `pmset -g assertions`.

## Points and pixels

Everything the window API takes and returns is in **points** (the OS's logical units):
window and display sizes, positions, mouse coordinates, event fields, hit-test points, and
everything the ui takes. **Pixels** appear in exactly two places: `pixel_size(window)` and the
swapchain / backbuffer that `graphics` renders into (`pass_description_t` viewports and
scissors, `readback`, render targets you size from the window).

Three per-window scales relate them:

| function                 | 2x Retina Mac | Windows at 150 % | Windows at 100 % | use it for |
|--------------------------|---------------|------------------|------------------|------------|
| `pixel_density(window)`  | 2.0           | 1.0              | 1.0              | points -> pixels: mouse position to backbuffer texel, sizing an offscreen target from a point size |
| `content_scale(window)`  | 1.0           | 1.5              | 1.0              | sizes expressed in points: the ui's tokens and layout, hit areas, line widths in points |
| `dpi_scale(window)`      | 2.0           | 1.5              | 1.0              | sizes expressed in pixels: a font atlas rasterised into pixels, pixel-space thicknesses |

`dpi_scale = pixel_density * content_scale`. The trap is multiplying a point-based size by
`dpi_scale`: on a Retina display that doubles it, because the pixel density is already
applied when points become pixels. The ui solves its layout at the window's `dpi_scale`, so
the API is points throughout and glyphs are rasterised at the pixels they are drawn at.

`window_scale_changed` fires when the window moves to a display with another scale or the
user changes the system scale; `event_t::scale` is the new `content_scale`. `ui` rescales
its style and fonts in place from that event; app code that cached a scale should re-read
it. `window_pixel_size_changed` fires when the pixel size changes without the point size
changing (moving between a Retina and a non-Retina display).

Displays: `display_count()`, `display(index)` (index 0 is the primary display) gives
`display_t { name, bounds, usable_bounds, pixel_width, pixel_height, pixel_density,
content_scale, refresh_rate, primary }` - bounds in points and desktop coordinates, usable
bounds minus menu bar / dock / taskbar. `window_display(window)` says which one a window is
on. `display_changed` fires (with no window) when the list, a position, a mode or a scale
changes.

## Creating windows

`window_description_t`: `title`, `width`, `height` (points; 1280x720 default),
`fixed_size`, `fullscreen`, `no_high_dpi`, `hidden`, `no_quit_on_close`, and

- `positioned`, `x`, `y` - place the window at a desktop position; otherwise it is centred
  on `display` (a display index).
- `borderless` - no decorations at all. `custom_titlebar` - see below.
- `maximized`, `minimized`, `always_on_top`, `transparent` (the swapchain's alpha shows the
  desktop), `utility` (no taskbar / dock entry), `parent` (stays above its parent).
- `minimum_width`, `minimum_height`.

Only `title`, `width`, `height` are commonly set; designated initialisers keep the rest at
their zero defaults, which are all valid.

## Window state

`show / hide / raise / minimize / maximize / restore(window)`, `show_without_activating(window)`
(shown with the keyboard left where it is - the dock brings a floating window back so - by SDL's own
hint for a show without activation, set around that one show and put back as it stood), `set_fullscreen(window, bool)`
(borderless fullscreen on the window's display), `set_bordered`, `set_resizable`,
`set_always_on_top`, `set_opacity(window, 0..1)`, `set_size` (points), `set_position` /
`window_position` (points, desktop coordinates), `center`, `set_minimum_size`,
`set_maximum_size`, `flash` (attention until focused). Predicates read the OS state, so
they stay right when the user uses the OS's own buttons: `is_visible`, `is_minimized`,
`is_maximized`, `is_fullscreen`, `is_borderless`, `has_focus`, `mouse_inside`.

`is_occluded(window)` is the OS saying that **nobody can see the window**: covered whole by
other windows, on another desktop, the display asleep. It is asked of a window that is on
show - one the app hid is hidden, not occluded - and it is the platform's word where the
platform gives one: macOS, X11 and Wayland do, and **Windows never does**, so there it is
always false and a window nobody can see is known only as minimized. The two events beside
it are told as the OS sends them: `window_occluded` when nobody can see the window any more,
`window_exposed` when it should be drawn again - uncovered, restored, or after the OS held
the loop for a resize.

A minimized or occluded window makes `graphics::begin_window` return false: nothing to
draw that frame (Pacing, above, has the whole of it). Events: `window_shown / hidden / minimized / maximized / restored`,
`window_moved`, `window_resized` (points), `window_fullscreen_entered / left`,
`window_mouse_entered / left`, `window_display_changed`, `window_focus_gained / lost`,
`window_exposed`, `window_occluded`.

## Custom titlebars

`custom_titlebar` in the description (or `set_custom_titlebar(window, bool)`) means the
app draws the bar: the whole window is the app's canvas, starting at `y = 0`.

- **macOS** keeps the system window: the close / minimize / zoom buttons stay, the title is
  hidden, the titlebar is transparent and the content view extends under it
  (`NSWindowStyleMaskFullSizeContentView`). `titlebar_metrics(window)` returns
  `height` (the system bar, 28 points here), `left_inset` (the width the three buttons occupy,
  68 points here; keep it clear of your own controls) and `system_buttons = true`. Fullscreen,
  zoom and the Spaces integration keep working.
- **Elsewhere** the window is borderless, `titlebar_metrics` is all zero and
  `system_buttons = false`: the app picks a height, draws its own minimize / maximize /
  close buttons and calls `minimize / maximize / restore / request_quit`. Resize edges come
  from the hit test. (A Windows path that keeps DWM snapping and shadows with a hidden
  caption is still to come.)

`set_titlebar_height(window, points)` asks for a **taller bar than the system's**, which is
what most editors have. On macOS the titlebar container is grown and the three system buttons
are centred in the new height and indented from the left by that same margin - left where
AppKit puts them they sit against the top-left corner of a tall bar and read as misplaced. `titlebar_metrics(window).height` then reports the asked-for
height, so a `ui::begin_titlebar` follows it without the app saying anything more. 0 goes back
to the system height and a value below it is ignored, since the buttons have to fit. AppKit
re-lays the buttons out across some window transitions, so pyco base re-applies this wherever it
re-applies the custom titlebar.

The bar moves the window through a **hit test**: `set_hit_test(window, callback, user_data)`
with a `hit_test_callback_t`, `hit_test_t callback(window_t, vector2_t point, void *user_data)`, returning `normal`,
`draggable` or one of the `resize_*` edges. SDL calls it on the main thread from inside
the loop's pump (and on macOS from mouse-move handling) whenever it needs to classify a point. A
`draggable` click is consumed by the OS - the app never sees the mouse-down - so the
callback must say `normal` over the bar's own controls - and it must answer from **geometry**,
never from a hover test: SDL's macOS backend drops the mouse events over any region the hit test
called draggable, so a hover over the bar can never form and a drag would starve the very hover
meant to end it. `ui::begin_titlebar` declares the strip as a drag region and
`ui::titlebar_drag_at(context, x, y)` answers with the ui core's own hit test of its last frame -
the strip's, unless something drawn over it takes a press there: a control, a popup, a modal's
dimmed page - which is the whole of what the `window` example's callback does (see `ui.md`).

Double-clicking the custom bar does not zoom the window (the draggable result swallows the
click). The macOS zoom button does.

With the bar inside the window, `window_size` / `set_size` are the whole frame, bar
included. `set_bordered`, `set_resizable` and leaving fullscreen rewrite the OS style
mask; pyco base re-applies the custom titlebar after them and restores the windowed size,
so a fullscreen round trip comes back at the same size.

## Cursor and message boxes

`set_cursor(cursor_t)` picks a system cursor (`arrow`, `text`, `wait`, `crosshair`,
`progress`, `resize_nwse / nesw / ew / ns`, `move`, `not_allowed`, `pointer`, and the
eight `resize_<edge>` cursors); `show_cursor(bool)`, `cursor_visible()`. Process-wide, as
in SDL. When a `ui` context exists on the window it sets the cursor every frame from what the
item under the pointer asked for (`item_options_t::cursor`, or `ui::set_cursor` for your own
areas); create the context with `no_cursor_changes` to keep the cursor yours.

`show_message_box(window, message_box_t::information | warning | error, title, message)`
is modal: it blocks until dismissed; `window` may be invalid.

`reveal_in_file_manager(path)` shows a path selected in the system's file manager, in the folder that holds it - a
folder is selected in its parent, not opened. The path must be absolute and there; it reaches the system as a file URL,
never through a shell. Main thread. Its Trash counterpart is `filesystem::move_to_trash` (api.md).

## The app's own menu bar

`set_menu_bar(bar)` fills the OS's menu bar from the app's description: its menus in order, each item an id
the app chooses (never 0), a label, a shortcut - a `key_t` and `MODIFIER_*`, matched by its letter as every chord is
- its state (`disabled`, `checked`; zero is enabled), a separator, or a submenu. A chosen item is the event
`menu_chosen`, with `menu_item` its id, `menu_role` its role and `window` the app's window that was key, or none.

```cpp
static const application::menu_item_t file[] = {
    {.id = NEW_FILE, .label = "New File", .key = application::key_t::n, .modifiers = application::MODIFIER_SUPER},
    {.separator = true},
    {.id = SETTINGS, .label = "Settings...", .key = application::key_t::comma, .modifiers = application::MODIFIER_SUPER,
     .role = application::menu_role_t::settings},
};
const application::menu_t menus[] = {{.title = "File", .items = file, .item_count = PYCO_COUNT_OF(file)},
                                     {.title = "Window", .role = application::menu_role_t::window}};
application::set_menu_bar({.menus = menus, .menu_count = PYCO_COUNT_OF(menus)}); // every frame is fine
```

- **Every frame is the intended use.** The description is compared with the last: the OS's bar is
  built again only where its shape changed (menus, items, labels, shortcuts, roles); where only an
  item's state changed, that item is updated where it stands. Nothing of the description's
  pointers is kept past the call.
- **A shortcut is answered once.** SDL is handed every key before AppKit's menu sees it
  (`Cocoa_DispatchEvent` runs ahead of `-[NSApplication sendEvent:]`), and AppKit then performs
  the item itself - so a key down whose key and modifiers the bar holds, exactly, its repeats and
  the key up that ends it are told to nobody: the bar answers it, a disabled item with nothing. A
  key already down when the bar took its chord is the app's, its up included. A local event
  monitor could not do this: it runs after SDL's dispatch.
- **The system's places** (macOS): the app menu is the system's - About (the app's item with the
  `about` role, else the standard panel), Settings... (the `settings` role), Services, Hide, Hide
  Others, Show All, Quit - and items with those roles are moved there from the menu they are
  described in. `quit` is the application's terminate, which is the OS's quit: `quit_requested`,
  never `menu_chosen`. A menu with the `window` role is the system's Window menu - Minimize, Zoom
  and Full Screen first, the app's items after, the window list AppKit's; no Close, which is the
  app's to say - and `help` the Help menu, its search the system's.
- **Edit's roles** (`undo`, `redo`, `cut`, `copy`, `paste`, `select_all`) are the ui's to answer.
Chosen, by a click or by the shortcut the bar took, the role is handed to the
  focused item of the key window's ui as the role's chord - the platform's command key with Z,
  Shift+Z, X, C, V or A, the editing core's own - through the keys the item declared, exactly as
  the keystroke would be: every field, the code editor, the grid and the diagram answer it as they
  answer their keys, and an item that declares no such chord takes nothing. One rule for copy and
  paste: the item's declared chords. The bar asks the ui whether a role is enabled as it opens a
  menu or takes a shortcut - enabled where the key window's focused item declared the chord in its
  last frame - so Copy is dimmed where nothing focused copies. The app is told `menu_chosen` too,
  as for any item; an app that answers a role itself does so where no ui is. An app with no Edit
  menu keeps the keys as they were: they reach the ui as keys.
- A shortcut is drawn as the current layout's character for its key, unshifted with Shift in the
  mask, or AppKit's own for a key that is no character; drawn again when the layout changes.
- A bar of no menus gives the platform's default back, and so does `shutdown`: the bar is the
  process's, and the next `init` finds the platform's.
- **One SDL user event type is taken**, through `SDL_RegisterEvents`, at the first bar that names
  menus - never at `init` - and kept for the process: a chosen item comes back through it, told in
  its place among SDL's events. A program that pushes SDL user events of its own (`pyco_sdl.h`)
  registers them, as SDL asks: SDL hands a process's first registration exactly `SDL_EVENT_USER`
  and never takes a type back, so a borrowed `SDL_EVENT_USER` may be the bar's. (An earlier build took it at
  every `init`, and a program's own `SDL_EVENT_USER` was then told as a menu choice in any process
  whose first init was pyco base's - found by `application_wait` run alone.)
- `examples/menu_bar` is the bar in use: a File menu with a checkmark and an item
  dimmed by state, Edit's roles over a note field, Window and Help, and what was chosen said.
- Windows and Linux show no bar yet: the description is taken, nothing is shown, and no key is
  held from the app.

## The application's icon

`set_icon(image)` sets the picture the platform shows for the application: on macOS
the Dock's tile and its entry in Command-Tab, on Windows and Linux every window's own - the
windows there now and each one made after. It is the process's, as the cursor is: there is no
window's own icon, since a macOS window has none and SDL's call for one sets the application's.
Main thread, after `init`; called again, the later icon is the one.

```cpp
application::init({});
application::set_icon(image); // one square image, 512 pixels or more; copied
```

The image is one square picture, and pyco base makes the sizes the platforms read from it with
`image_thumbnail`, never enlarging it:

| the source | the sizes made | the 1x one |
| --- | --- | --- |
| 512 or more (600, 1024) | 16, 32, 64, 128, 256, 512 | 32 |
| 32 to 511 | each of 16, 32, 64, 128, 256 it reaches (64: 16, 32, 64; 300: 16 to 256) | 32 |
| 17 to 31 (20) | 16, and the source as it is | the source |
| 16 or less | the source as it is | the source |

On macOS every size is one bitmap of one image of 128 points handed to AppKit
(`setApplicationIconImage`), and AppKit keeps of it one picture of its own: drawn from the bitmap
that suits, at the image's size in points times the screen's scale - 256 pixels on a 2x display.
128 points is the size of AppKit's own default icon and of the Dock's largest tile; SDL's own call
sizes the image as its 1x one, 32 points, which AppKit keeps as a picture of 64 pixels, and is
why pyco base does not go through it there. 512 pixels covers every size the Dock is set to. Draw
the picture on the platform's grid - the tile 824 of a 1024 canvas - or it stands larger than
every other icon beside it. On Windows and Linux the
sizes go to SDL as one image and its alternates: Wayland reads them all, while Windows and X11
read the 1x image alone (SDL 3.4: one icon for the title bar and the taskbar both). That path is
written and read and not compiled here, as no Windows or Linux build has been.

A figure becomes the image through `shapes::draw`, each path in its own paint, and a surface is
an image's pixels (`docs/shapes.md`); `examples/window` sets its icon so. A PNG loaded with
`image_load` serves as well.

It is false, with `set_error`, before `init`, for an empty or a non-square image, and where the
platform could not be handed the icon. Nothing is written anywhere: the icon lives in the
process's memory, and it is the process's **until the process ends** - `shutdown` leaves it on
macOS, since AppKit would tell the Dock of the platform's own icon for the last frames of every
quit, and a crash leaves nothing. **An `init` starts from the platform's own**: the next launch,
and a later `init` in the same process (a suite's), where `init` hands AppKit nil before anything
is shown - in a fresh process a no-op.
Every process with `init` is an application with a Dock tile of its own on macOS - the suites,
`--selftest`, `--rest`, a run with only hidden windows - and an icon set changes that tile alone.
A `.app` bundle's icon, from its `Info.plist`, is what Finder shows and the Dock before the bundle
runs; `set_icon` stands over it while the process runs, so a bundled app gives its icon there and
calls this only to change it while it runs.

## Text input sessions and mouse capture

The OS delivers characters - and an IME composes - only while a **text input session** is
open on the window: without one, key events arrive and typing produces nothing - the arrows work
and the letters do not, which is exactly what it looks like when a control forgets to open one. A control that takes
typing calls `start_text_input(window, area)` when it takes the keyboard, with the rectangle
it occupies in window points so the IME's candidate window opens beside it,
`set_text_input_area` as its caret moves, and `stop_text_input` when the keyboard leaves;
`text_input_active(window)` says whether one is open. `text_input` events then carry the
committed text and `text_editing` the preedit still being composed (`text`, `start`,
`length`: the cursor inside it and the length it selects, -1 when the IME does not say),
which a control draws underlined and does not insert. The ui core runs the session for
whichever item has keyboard focus and takes typing.

**A held button already holds the pointer**: SDL captures for exactly as long as a button is
down (`SDL_HINT_MOUSE_AUTO_CAPTURE`, on unless an app turns it off, re-evaluated at every button
edge), to the window the pointer is in and whatever has the keyboard focus - so a drag needs
nothing from here, and the ui core asks for nothing. `capture_mouse(window, true)` is for the one
thing only it does: keeping motion and a release coming from outside the window with **no**
button down, as an eyedropper that samples the screen after a click wants; `false` lets go. SDL
grants it only while some window of the app has the keyboard focus, and a refusal is an error,
because there the app asked. SDL captures for the process, so the window names the owner rather
than scoping it. The ui core used to ask for a capture at every drag's threshold as well: it added
nothing where it was granted and was refused exactly where the automatic capture is not - a
hidden window, a window that takes no focus, a click-through press - so every self-test's drag
logged "No window has focus" until it stopped asking. A gesture that needs more
travel than the screen has uses `set_mouse_relative` instead (below).

## Input recap

Key state follows keyboard focus, mouse state the window under the cursor. `key_t` values are SDL scancodes: `key_down`,
`key_pressed` and `key_released` ask a key's **position**, which a game's movement wants. **A shortcut asks its letter**:
`event_t::chord_key` is the letter the layout types at the key - the Command layer's on macOS, so Command+Z
on German QWERTZ is the key printed Z and Dvorak-QWERTY⌘ is QWERTY; SDL's keycode with `latin_letters` elsewhere, so a
Cyrillic layout gives the Latin letter by position - and every other key's position. It is read at the press and kept to
the release, so a layout changed while a key is held changes nothing of it. A letter's place that types no letter
(AZERTY's key that types ",") matches no chord. `chord_pressed` asks it for an app's own shortcut, and `chord_label`
names a chord as the keyboard types it. Every event carries `time`, when it happened on `now()`'s clock (the platform's
stamp, moved onto it), which a tap - a modifier pressed and released alone, ui's leader - is measured by; a frame's time
is when the frame began. `mouse_position` is in points; multiply by `pixel_density` to address the
backbuffer. `set_mouse_relative(window, true)` grabs the pointer - hidden, with no window edge to stop it, its motion
still arriving as `mouse_delta` - for a camera orbit or a value scrub, anything that may need more travel than the
screen has. SDL leaves the pointer wherever the motion took it when the grab is dropped, so a gesture that grabs
remembers `mouse_position` at the press and hands it to `set_mouse_position` on release; that is what makes a scrub feel
like the pointer never moved. `events()` is the frame's ordered stream, with `text` fields temporary-allocated for the
frame. Characters only arrive while a text input session is open (above).

A `mouse_wheel` event says what made it where the platform says: `wheel_source` is `notched` for
a mouse's wheel and `continuous` for a trackpad, a Magic Mouse or momentum - which the deltas alone
cannot tell apart, a Magic Mouse having no fingers on a pad and moving whole points often enough.
macOS says. AppKit reports precise deltas and a gesture's phases on the scroll, which SDL 3.4 reads
to scale the deltas and then drops, so an SDL event watch (`application/apple.mm`) reads the scroll
back as `[NSApp currentEvent]` while AppKit is still dispatching it - SDL pushes the wheel event
synchronously inside that dispatch - and records the answer under the event's timestamp for the
translation to attach. It records one only for the event SDL itself made of that scroll: the scroll
has not been claimed by an earlier wheel event, and SDL's own arithmetic on its deltas
(Cocoa_HandleMouseWheel, mirrored bit for bit) gives this event's. `currentEvent` is the last event
AppKit dequeued and not the one being dispatched, so without that a wheel event a program pushes
itself would take the source of whatever scroll came last. Everywhere else, and on every wheel
event a program pushed, the source is `unknown`, and a consumer infers - the ui core takes a whole
delta with no fingers on a pad for a notch. `examples/input` logs the source of every wheel event,
and is the check after an SDL bump: a mouse's wheel must log `notched` and a trackpad's swipe
`continuous`, never `unknown`, or the mirror no longer matches what SDL makes.

**And how far, where the platform says so in points**: `wheel_points_x`, `wheel_points_y` and
`wheel_has_points`, which says the two are there - zero being a distance like any other. A wheel
event's delta is in one of two units: notches, or on macOS from a precise device a tenth of the
distance AppKit asked for, which is how SDL makes ten points of a swipe read as one notch.
Scrolled as notches of anybody's own size, a swipe then goes that size's tenth for every point the
OS meant - the ui's forty-eight a notch was 4.8 points of content a point. So the same record that
carries the source carries the scroll's own distance: AppKit's scrolling deltas as the watch read
them, x negated as SDL negates it so that they are in the deltas' signs, each narrowed once and
never the event's deltas times ten (`0.1f` is not a tenth). They are window points, with the
person's tracking speed, the acceleration and the momentum after the fingers lift already in the
number. **The bit is AppKit's `hasPreciseScrollingDeltas` and never the source**: a scroll with a
phase or a momentum phase and no precise deltas is `continuous` and carries no points, its
scrolling delta being in lines. No event a program pushed carries any, and no platform but macOS
says any: Windows and X11 hand SDL fractions of a notch, which stay fractions of a notch.
`mouse_wheel(window)` stays the deltas' sum. The ui scrolls by the points (`docs/ui.md`,
`ui::item_t::wheel_points`), and `examples/input` logs them beside the source - a swipe's line
says its points, about ten times the delta beside them, and a mouse's notch says none.

**Where in a swipe it is**: `wheel_phase` - the `fingers` on the pad, or
the `glide` AppKit goes on with after they lift, slowing to a stop on its own curve - and
`wheel_gesture`, the swipe's number: every event of one swipe and of its glide carries one, the next
swipe another, and 0 is no swipe. SDL turns the glide off on macOS ("most things using SDL are
games", where a wheel that coasts is a camera that drifts), by a user default AppKit reads once,
when the application finishes launching; `init` asks for it with `SDL_HINT_MAC_SCROLL_MOMENTUM`
before `SDL_Init`, so what the first application of a process said is what every later one has.
**There is no began and no ended on the event**: SDL drops a wheel event whose two deltas are
nothing, and that is exactly a swipe's touch (`may begin`), its lift and its glide's end. So the
number is kept from AppKit's own report on every scroll it dispatches - a local event monitor in
`application/apple.mm`, handed each scroll before AppKit dispatches it and so before SDL makes a
wheel event of it - and the watch that reads the source puts the number in hand on the event SDL
then makes. A number goes up where fingers come down after none; a glide keeps it. The step is pure
(`_wheel_gesture_step`) and the same for a scroll seen twice as for one seen once.
`wheel_gesture()` is the swipe as it stands now - `{serial, phase}` - which moves where no wheel
event does: at the touch, before any travel, and at both ends; between the lift and the glide's
first event it says `unknown` for a moment, nobody knowing at the lift whether a glide follows, and
the serial is what says the two are one swipe. Windows' wheel message says none of it, X11's
neither, and SDL 3.4 leaves Wayland's axis source and stop unimplemented: `unknown` and 0 there.
`examples/input` names the phase and the number on every wheel line and says the swipe on a line
of its own wherever it moves - the touch before the first wheel line, "over" at the lift and at the
glide's end.

Controllers are process-wide, not per window. pyco base opens every pad the OS reports and closes
it when it goes, so there is no `open` / `close` pair to call and nothing to re-open after a
cable is pulled: `gamepad_count()` and `gamepad_at(index)` enumerate, and the `gamepad_t` you
keep is the identity. Index order is not - unplugging the first pad moves the second - so assign
a handle to a player once and hold it. A handle whose pad has gone is **stale**: it answers
`false` and 0 forever rather than naming whatever is plugged in next, which is what makes a
player slot a plain value; `gamepad_t{}` answers the same, so "this player has no controller"
needs no special case.

Sticks are `[-1, 1]` with **+x right and +y down** - the screen-space sense the rest of pyco base
uses, and what SDL reports - and triggers are `[0, 1]`. The values are the driver's, untouched:
a dead zone is a decision about how a game feels and belongs to whatever binds these, never to
the layer that reads them. Face buttons are named by **position** (`south`, `east`, `west`,
`north`) rather than by letter, because the bottom face button is A on an Xbox pad, Cross on a
PlayStation one and B on a Nintendo one - a binding spelled `a` would bind a different physical
button per brand. `gamepad_button_label(pad, button)` gives what is printed on *that* pad, for a
rebinding screen to show. Hotplug arrives as `gamepad_added` / `gamepad_removed` events and
buttons as `gamepad_button_down` / `_up`; there is deliberately no axis event, since an axis is a
value rather than an occurrence and a pad at rest would fill the queue with jitter.

## Drag and drop: the vocabulary

**A drag is a copy carried by the pointer**, and its payload is the clipboard's: several formats of
one thing, `clipboard_flavor_t`, produced by the same `clipboard_provide_t` a Copy uses - so a
source's Copy and its drag are one function. What a drop *does* is the OS's own vocabulary
(NSDragOperation, DROPEFFECT, an XDND action): `DROP_COPY`, `DROP_MOVE` and `DROP_LINK`, a flag set
because a source allows several and a target performs several, and a drop is one that both allow.

Two formats are pyco base's own, named as every OS and browser names them: `FORMAT_TEXT`
(`text/plain;charset=utf-8`, what SDL's clipboard text is) and `FORMAT_FILES` (`text/uri-list`, RFC
2483: file URIs, CR LF after each), which `filesystem::uri_list_paths` and `uri_list_from_paths`
read and write. **A path is not text**: a source of files offers `FORMAT_FILES` and not `FORMAT_TEXT`
as well, or every text field in an application would take every file dragged over it.

**The process's own formats** are one prefix and a name, joined at compile time:
`OWN_FORMAT_PREFIX` in the config header (`application/x-pyco-` unless an app's config sets another) and
`application::own_format("dock")`, a `format_name_t` whose `.text` is the joined name. The library's - a list's
record, a dock's tab, a diagram port's drag, a game slot's picture - and an app's that name ids of this process are
made so, held in a named constant with static storage and read through `.text`:

```
static constexpr application::format_name_t ASSET_FORMAT = application::own_format("example-assets");
drag_data(frame, ASSET_FORMAT.text, &bytes, &size);
```

The prefix and every name are lowercase RFC 6838 restricted-name characters (`a-z 0-9 ! # $ & - ^ _ . +`), the
prefix a type, one `/` and a subtype part ending in `-`, each part beginning with a letter or a digit, a name not empty: the prefix is checked by a `static_assert`
where `pyco_base.h` is included, a name inside `own_format`, so a broken one fails to compile at the line that made
it, the error naming the fault (`_own_format_name_is_empty`, `_own_format_name_has_a_character_no_format_name_has`).
The matching folds the case of the name it is given and never of the prefix, which is why the prefix is lowercase.
**Its text is never taken straight from the call**: `own_format` returns a value, and a pointer to its text dies at
the end of the statement. Clang refuses most such uses under the build's warnings - a pointer initialised, assigned
or returned from it - but not one braced into an aggregate, which dangles silently. The library and the app are
built with one config, or the two disagree about what is their own.

There is **one drag in flight per process**, because there is one pointer, and it is `application`'s
- whichever window it is over, and whichever application it came from. The ui begins
it for an item's payload and ends it at the drop, through a seam that is internal for now
(`pyco_base/src/internal.h`): a session has a **serial** that every call about it takes, so one that
ended - whoever ended it - is refused rather than mistaken for one begun since. **The session also
says whether it is held or carried**: begun by a press that crossed the
threshold, a button holds it; begun by a pick-up, nothing does. It says so from its begin and for
its whole length, and a serial that is over says nothing of either - there is one hand as there is
one pointer, so a carry in flight refuses another drag's begin exactly as a held one does. A session is over
the moment it ends, so another can begin at once; its bytes are freed then, or **handed to the
caller that ends it** - application has no frames and cannot know when the frame that reads a drop
is over, so the ui takes them and keeps them for that one frame, and nothing is copied. It needs
neither SDL nor `init`, so a ui with no window drags exactly as a windowed one does; `shutdown`
frees a session still held. The ui's half is in ui.md, "Drag and drop".

**A held drag that crosses windows**. The ui tells the session, as a drag
begins in a context of a share group, which windows it may cross - the group's - and which window
and button hold it. From then on, as the holding window's pointer events are translated,
`application` writes **where the drag is**: the event's point through that window's origin - kept in
the order its moves are queued - to the desktop, the window of the set under it, and the point in
that window's points, as records beside the OS drag's that each context's update hook queues in the
iteration they are made: to the window the place is in, every event; to one it leaves, once; to the
holding window, whenever whether the place is in it or in another window of the set changes; and,
when the holding button comes up with the place in another window, a **release** to that window,
whose drop it is. The window under a point is the platform's answer - on macOS the window server's
(`windowNumberAtPoint:belowWindowWithWindowNumber:`), of the windows it shows - and a case stands in
for it with the windows' rectangles, newest in front, every window counted, which is also the
answer where a platform has none. A carried drag holds no button and nothing is written for it: the
pointer's events go to the window it is over. A drag's cancel from any window is the session's own
(`_drag_cancel`). A window leaves the set when it is destroyed or when the ui context on it goes,
the window kept (`_drag_window_gone`): the place is over nothing there from the holding window's next
event, which tells the holder so, and nothing more is written to it - a release over it is the
holding window's own, over nothing.

### A drag from another application

A file out of a file manager or text out of an editor, dragged over a window, arrives as SDL tells
it, in four events beside `file_dropped`:

| event | says |
|---|---|
| `drop_begin` | one is over `window` - and nothing of where |
| `drop_position` | it is now at `x`, `y`, window points: the only one of these that says a position, and no `mouse_move` arrives while a drag is over the window |
| `file_dropped` | a file was dropped: `text` is its path. One a file, bounded like every event |
| `text_dropped` | text was dropped: `text` is all of it, **once a drop** |
| `drop_complete` | it is over: dropped - the files or the text came first - or gone, with nothing before it |

What SDL sends, so that nothing here surprises: a begin ahead of the first event of a drag; a
position a movement and none while the drag rests; at the drop one more position, the files or the
text, and the complete. A dropped string comes cut at every carriage return and line feed, a line
an event and blank lines not at all - `text_dropped` is those lines joined with a line feed, and the
dragged string itself, blank lines and all, where it could be read ahead and its lines are those
lines. A drop on the application's icon, or a file opened with it, names no window: `drop_begin`,
`file_dropped` and `drop_complete` with an invalid `window`. And a drop SDL refuses - a kind it does
not take - ends with **no complete at all**, so a drag also ends at the first mouse event for its
window that says it is over: a press, or anything else once no button is down, an OS drag being
held by a button for its whole length.

`examples/input` logs each of them as it arrives - a run of positions as one line, the order of
the rest kept - with any mouse motion that reaches the window while a drag is over it, and beside
them what the ui makes of the same drag: a zone over the whole window that takes files and text
and says what it was handed at the begin, at the drop and at the end. It is the by-hand check of
this path: a drag out of a file manager is a hand's to make.

**What is dragged is said only at the drop** by these events. Where the platform lets a drag be
read ahead - macOS: the drag pasteboard is readable while the drag is in flight - pyco base reads it
at the begin, for a ui context whose window the drag is over, so that a target can decide by what
is dragged while it hovers (ui.md, "From another application"). That read is never what a drop
stands on: **the drop is SDL's, always**. What SDL sends at the drop is compared with what was
read - the files as one list in order; text where the string's non-empty lines are SDL's lines -
and where they differ the drop is taken as SDL sent it, and it is said once in the log: the reader
mirrors what SDL's own code takes off the pasteboard at a drop, files first and aliases resolved,
and after an SDL update that warning is the sign that it no longer does. The pasteboard outlives
the drag that wrote it, so it is read only for a window that is on screen, and by its change
count: nothing at the count the process began with or at the count of a drag already dropped here,
and once for a drag that leaves the window and comes back.

`application` holds what such a drag **is** - its window, where it last was, what was read of it
and what was dropped - and never a session of it: the session is begun from that content by the
ui context whose window the drag is over, in its own resolve, and ended by it, as every session is
ended by the one who began it. Two rules are the process's. **One hand**: while a drag from another
application is over any window, nothing else begins - not a pick-up in another window - and such a
drag that arrives while something of the process's own is carried is these events and nothing to
the ui. And **a format under `OWN_FORMAT_PREFIX` never comes in from outside** (the config's constant, `application/x-pyco-` unless an app's config says otherwise; every such name made by `application::own_format`): those names are
the process's own - one names a list by an id of this process, another holds a pointer - so the one
door a session from outside comes through leaves them out, whatever offers them. Inside the
process the same predicate keeps them from a wildcard: the ui's format rule takes a format of the
namespace by a pattern of its own name alone, never `*/*` or `application/*`, so an app's own
format there is taken only by a target that names it (`docs/ui.md`, "Formats").
