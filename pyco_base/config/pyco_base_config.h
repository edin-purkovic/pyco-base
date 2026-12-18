#pragma once
// pyco_base_config.h - compile-time configuration.
//
// To override: copy this file into your project, edit the values, and point
// PYCO_CONFIG_DIR (CMake cache variable) at the directory containing your
// copy. The include path decides which one wins - no macros involved.

#include <stdint.h>

namespace pyco
{

    // ---- handles ---------------------------------------------------------------
    // handle_t is 64 bits: [ generation | type | index ] from high to low.
    constexpr uint32_t HANDLE_INDEX_BITS = 26;
    constexpr uint32_t HANDLE_TYPE_BITS = 10;
    constexpr uint32_t HANDLE_GENERATION_BITS = 28;

    // ---- memory ----------------------------------------------------------------
    constexpr uint32_t DEFAULT_ALIGNMENT = 16;
    constexpr uint32_t TEMPORARY_ARENA_BLOCK_SIZE = 1024 * 1024; // per-frame scratch, grows in blocks
    // An arena gives back what it has stopped using: kept is the larger of the need - the blocks a rewind
    // touched - in the window of rewinds under way and in the one before, so one unusual frame costs its memory for at
    // most two windows, and a steady loop, whose need each window holds, never frees and allocates again.
    constexpr uint32_t ARENA_TRIM_WINDOW = 64;               // rewinds a window spans; a thread's idle edge closes one early
    constexpr uint32_t ARENA_TRIM_FACTOR = 2;                // a trim only once the arena holds more than this many times what is kept ...
    constexpr uint32_t ARENA_TRIM_MINIMUM = 4 * 1024 * 1024; // ... and at least this much more: a trim worth its backing's calls
    constexpr bool ASSERTS_ENABLED = true;

    // ---- threads -----------------------------------------------------------------
    // **The stack of every thread pyco base starts**: the jobs workers and thread_create()'s, given at
    // the thread's start rather than left to the platform, whose default is 512 KiB on macOS, 1 MiB on Windows and the
    // stack's limit on Linux. A depth a file's bytes drive is bounded against this: the shader compiler's
    // shaders::MAXIMUM_NESTING_DEPTH (256): its deepest compile uses about 722 KB of the 768 KB allowed in the
    // sanitizers' build, whose redzones make its frames the largest (about 2.8 KB a level of sin(sin(...))), about 616 KB
    // in Debug and 101 KB in release; a case holds every build within three quarters of this, and
    // `pyco-shaders-tests --case nesting` prints the exact number ("nesting: the deepest compile used"). The main thread is the
    // platform's (8 MiB on macOS, the executable's 1 MiB by default on Windows): a bound holds there only when it is at
    // least this much.
    constexpr uint32_t THREAD_STACK_BYTES = 1024 * 1024;
    constexpr uint32_t LOG_BUFFER_SIZE = 4096;
    constexpr uint32_t MAXIMUM_LOG_SINKS = 8;
    constexpr uint32_t TRACKING_TABLE_INITIAL_CAPACITY = 4096; // live blocks before the tracking allocator's table grows
    constexpr uint32_t TRACKING_BACKTRACE_FRAMES = 8;          // call-stack frames kept per tracked block (at least 1; tracking_description_t::no_backtrace turns capture off)

    // ---- gradients ---------------------------------------------------------------
    // A gradient_t is a fixed array, so it is a value with no allocator - copied into a paint's
    // owner, a theme's pool, an undo step - and 32 is more stops than any design tool lets a person
    // place by hand.
    constexpr uint32_t GRADIENT_MAXIMUM_STOPS = 32;

    namespace shapes
    {
        // **A disc's segments** - a round join's, a round cap's, a zero-length subpath's dot - **at least and at most**
        // (the numbers are the ones the flattening always held to). 256 meet the twentieth-of-a-
        // pixel tolerance up to a radius of about 660 pixels; past it a disc is cut at 256 and its chords sit further
        // out. A radius the tolerance cannot divide - an infinity - asks for no more than this.
        constexpr uint32_t DISC_SEGMENTS_MINIMUM = 8;
        constexpr uint32_t DISC_SEGMENTS_MAXIMUM = 256;
    } // namespace shapes

    namespace application
    {
        constexpr uint32_t MAXIMUM_EVENTS_PER_FRAME = 512; // of what begins or continues something; an event that ends something is told past it (application::events)
        constexpr uint32_t MAXIMUM_WINDOWS = 16;
        // **The process's own formats**: every drag and clipboard format of this process's own - a
        // list's record, a dock's tab, a diagram's port, a game slot's picture, and an app's formats that name ids of
        // this process - is this prefix and a name, joined at compile time by application::own_format. A format under
        // it is never taken in from another application, and a pattern with a star never takes one. Lowercase RFC 6838
        // restricted-name characters, a type, one '/' and a subtype part ending in '-', each beginning with a letter or
        // a digit: checked where pyco_base.h is included. The library and the app are built with one config, or the two
        // disagree about what is their own.
        constexpr char OWN_FORMAT_PREFIX[] = "application/x-pyco-";
        constexpr uint32_t MAXIMUM_GAMEPADS = 16; // connected at once; the OS is the one that decides, so this is a ceiling and not a count
        constexpr uint32_t MAXIMUM_HOOKS = 32;    // systems (ui, audio, jobs, a watcher, the dialogs) that want an update every iteration of the loop
        // Pacing (application::set_pacing): what a level of activity is held to where its row
        // says no rate of its own, in turns of the loop a second. A row that says a rate is that
        // rate, and one that says `uncapped` is held to nothing; in front there is no number
        // here, the display being what holds a program somebody is looking at.
        //
        // **Behind another application, with a window on show**, somebody can still see the
        // picture and is looking somewhere else: half the work of sixty a second, a quarter of
        // a hundred and twenty, and still motion. Not ten: a tenth of a second a frame is at or
        // past the clamp a simulation puts on its step, so a game behind another window would
        // run in slow motion. A process with no window on show is not held by this - a headless
        // tool and a selftest turn as fast as they did.
        constexpr float32_t BACKGROUND_RATE = 30.0f;
        // An **unseen** process - every window it has on show minimized, occluded or hidden by
        // the OS - presents nothing, so nothing of the OS's holds its loop, and without this it
        // would spin. No more than a process somebody can see is held to. A ceiling: an OS that
        // holds back the timers of a process nobody can see lowers it.
        constexpr float32_t UNSEEN_RATE = 30.0f;
        // **At its slot** is within this share of a period of it: before, for a frame the OS's
        // tick grants - a tick is a frame once all of a period but this has passed since the last
        // frame began - and after, for a frame the loop waited for, which keeps the grid where it
        // began no later than this after its slot and, where it began later, takes the grid up
        // as though it had begun this late. One number for both, so while the level stands two
        // frames are never nearer than a period less it.
        constexpr float64_t PACING_SLOT_TOLERANCE = 0.125;
        // The longest the loop goes without pumping the OS while it waits, in seconds: how late
        // a click that brings a capped game forward is answered, a hit test, the first frame of
        // a resize. Where the wait is the platform's own it is asked only while the OS has
        // something - an event is a return of the wait and not a pump of its own, or a mouse
        // that reports a thousand times a second is a thousand pumps. Where no platform's wait
        // is built it is the wait itself, sleep in slices of this with a pump between: measured
        // at rest behind another application at ten frames a second, 2 ms is 440 wakeups a
        // second, 4 ms 230, 8 ms 120 and 16 ms 60.
        constexpr float64_t PACING_SLICE = 0.008;
        // The wait's last step is a sleep of its own and no longer than this. A timer fires late
        // by a share of its interval, up to a cap the OS keeps, so the wait stops this far short
        // of its slot and the last sleep, being short, has the least leeway a sleep has. The
        // sleep before the last may still pass its slot where the machine's leeway is longer than
        // this - it has been measured at a millisecond and at two on one Mac - and the grid's
        // tolerance is what takes that up. On another OS it is a number to take again.
        constexpr float64_t PACING_LAST_STEP = 0.001;
        // With the gamepad subsystem started and no pad open, a loop that waits for a reason
        // (`pacing_t::on_demand`) pumps this often all the same, in seconds: SDL finds a pad
        // plugged in by looking, and this is SDL's own figure (SDL_events.c,
        // ENUMERATION_POLL_INTERVAL_NS). `description_t::no_gamepads` is the only zero.
        constexpr float64_t GAMEPAD_ENUMERATION_INTERVAL = 3.0;
        // The rest walk's window, in seconds (`application::rest_judge`): a state has this long to come to
        // a frame that asked for nothing and owes nothing sooner, and a time asked further off than this is a
        // deadline, not a frame.
        constexpr float64_t REST_WINDOW = 2.0;
        // The longest text `open_url` hands the system's opener: past it refused, never cut. Browsers take
        // longer; a link written by hand in a document does not need it.
        constexpr uint32_t URL_MAXIMUM = 8192;
    } // namespace application

    namespace filesystem
    {
        constexpr uint32_t MAXIMUM_WATCHERS = 4;
        constexpr uint32_t MAXIMUM_WATCHES = 64; // per watcher
        // A native watch's paths waiting for the next update, at most: past it the watch is walked whole instead, as
        // the system's own overflow is, so a burst of a million changes never grows memory.
        constexpr uint32_t WATCH_PENDING_PATHS = 65536;
        // A whole walk a watch needs past its first (the system's events lost, the pending bound passed, the poll's
        // look) is pulled over iterations, this long in one update at most, so no rescan holds a frame.
        // A starting value: a measure of a rescan sets it.
        constexpr float64_t WATCH_RESCAN_BUDGET = 0.004; // seconds
        // The files a watch that is not recursive hears one by one, at most, where a directory's own hearing does not
        // tell of a file written in place (macOS: a vnode a file, a descriptor each, where a GUI process's soft limit is
        // 256). Past it, on macOS, the directory is heard by a stream, said once.
        constexpr uint32_t WATCH_FILE_HEARINGS = 64;
        // A parallel walk's directories being read at once, at most, whatever the pool's size. On a
        // Mac with 10 performance cores the whole walk of a 306,785-file synthetic tree took 455, 277, 174, 208, 283 and
        // 527 ms at 1, 2, 4, 6, 8 and 12 workers: past 4 more readers make it slower. A probe found the knee at 4 in
        // every way of opening and reading a directory - by whole path, relative to the root or to the parent;
        // readdir, readdir with a status per entry, getattrlistbulk - so it is the reading of a directory itself
        // (open, read, close), not how it is found.
        constexpr uint32_t WALK_DIRECTORIES_IN_FLIGHT = 4;
        // **Find in files** (filesystem::search_*): what a search holds at most, each said where it is reached.
        constexpr uint64_t SEARCH_FILE_BYTES = 16u << 20;  // a file searched at most; past it listed `too_large`
        constexpr uint32_t SEARCH_FILES = 200000;          // files taken at most (an include's, or every file)
        constexpr uint32_t SEARCH_MATCHES = 20000;         // matches in all at most (VS Code's 20,000)
        constexpr uint32_t SEARCH_EXCERPT_BYTES = 256;     // a match's line shown at most
        constexpr uint32_t SEARCH_WINDOW_BYTES = 1u << 20; // a literal's search in a file, a window at a time: cancel is read between
        // A pattern's search in a file, a step at a time (text::regex_search_step's allowance): about a millisecond or two,
        // what close waits for at most; and the steps a file may take in all, past which it is listed `too_slow` - a
        // pattern near REGEX_PROGRAM_INSTRUCTIONS over 16 MB is otherwise some 3 x 10^11 steps, minutes on one worker.
        constexpr uint64_t SEARCH_STEP_ALLOWANCE = 1u << 20;
        constexpr uint64_t SEARCH_FILE_STEPS = 1ull << 32;
        constexpr uint32_t SEARCH_BATCH_MATCHES = 1000; // a batch's matches at most
        constexpr uint32_t SEARCH_BATCH_FILES = 1000;   // a batch's files at most
        constexpr uint32_t SEARCH_BATCH_ENTRIES = 4096; // walk entries pulled by one search_next at most
        constexpr uint32_t SEARCH_PENDING_FILES = 4096; // files walked and waiting for a job at most: past it the walk is not pulled
        // The bytes the files in flight may hold: a file reserves min(its size, file_bytes) x 5 / 2 - its bytes, and its
        // UTF-8 when it is UTF-16 (1.5 times) - and none is handed to a job past it but the first. Eight workers' sixteen
        // jobs of 16 MB would hold 640 MB otherwise.
        constexpr uint64_t SEARCH_IN_FLIGHT_BYTES = 256u << 20;
        // A search's include or exclude list at most: its entries, and its bytes with a line break each (the rules
        // they parse to are held within the ignore rules' own bounds - asserted below them).
        constexpr uint32_t SEARCH_GLOB_PATTERNS = 256;
        constexpr uint32_t SEARCH_GLOB_BYTES = 16u << 10;
        // These are ceilings: a search's description may lower each, never raise it (refused at open), so what a search
        // holds is bounded by them alone - its excerpts' sum among it, which a 32-bit length counts.
        static_assert((uint64_t)SEARCH_MATCHES * SEARCH_EXCERPT_BYTES < (1ull << 31), "a search's excerpts must sum below 2^31 bytes");
        static_assert(SEARCH_FILE_BYTES <= SEARCH_IN_FLIGHT_BYTES * 2 / 5, "a file at the cap must fit in flight");
        // A transfer's slice: the entries one job, or one `poll` on the calling thread, lists, makes or
        // removes before it gives the thread back. A large file is one entry: the platform's copy is one call.
        constexpr uint32_t TRANSFER_STEP_ENTRIES = 64;
        constexpr uint32_t MAXIMUM_DIALOG_FILTERS = 16;
        constexpr uint32_t MAXIMUM_PENDING_DIALOGS = 8;
        constexpr uint32_t MAXIMUM_OPEN_FILES = 64; // file handles open at once
        constexpr uint32_t MAXIMUM_PATH = 4096;     // bytes, for stack path buffers
        // **A rule file's rules, held to what a folder can afford**. Past any of the three, the file's rules
        // are not followed - none of them, never the first N, since the last rule that matches decides - said once at
        // warn, and the walk goes on under its parents' rules; git follows them, so the walk may list what git ignores.
        // The rule lines bound a file (its memory); the programs and their tokens bound a path's **chain** - every rule
        // file it is asked of, the caller's sources and each directory's above it - since a path's match asks them all,
        // and a bound a file would let a nested folder multiply it by its depth.
        // - Rule lines (blank lines and comments not counted): git's own match asks every rule of a file in turn, so a
        //   file past tens of thousands is already slow in git; the largest real files are generated lists of a few
        //   thousand lines. A literal rule holds about 180 bytes once parsed: some 12 MB at the bound, besides its text.
        constexpr uint32_t IGNORE_MAXIMUM_RULES = 65536;
        // - Program rules in a path's chain (wildcards no literal, suffix, prefix or extension answers: `[ab]`,
        //   `a?b/*c`), identical lines of a file counted once: each whose required literal is in a path - and each with
        //   none - is run over that path. Measured (release, 44-byte paths, no literal): 61 us a path's match at 1,024 of
        //   16 tokens, 243 us at 4,096 - so about 24 s of matching for 100,000 paths at the bound, shared by the walk's
        //   workers, however deep the folder. A large project's file holds a few hundred.
        constexpr uint32_t IGNORE_MAXIMUM_PROGRAMS = 4096;
        // - Those programs' tokens in the chain: a program holds a mask of its tokens for each class of bytes it tells
        //   apart (at most 256); measured, 4,096 programs of 16 tokens hold 2.2 MB in all.
        constexpr uint32_t IGNORE_MAXIMUM_PROGRAM_TOKENS = 65536;
        // A search's glob list is one rule file of its own (its chain its alone), which can never be past these: one
        // left unfollowed would search every file. A rule's tokens are at most its bytes.
        static_assert(SEARCH_GLOB_PATTERNS <= IGNORE_MAXIMUM_RULES && SEARCH_GLOB_PATTERNS <= IGNORE_MAXIMUM_PROGRAMS, "a glob list's rules must be followed");
        static_assert(SEARCH_GLOB_BYTES <= IGNORE_MAXIMUM_PROGRAM_TOKENS, "a glob list's tokens must be followed");
    } // namespace filesystem

    namespace document
    {
        constexpr uint32_t CHUNK_SIZE = 1024 * 1024;     // cursor_t: bytes read from a file at a time (memory is one chunk + one record)
        constexpr uint32_t ARENA_BLOCK_SIZE = 64 * 1024; // document_t / cursor_t arenas grow in blocks of this size
    } // namespace document

    namespace nodes
    {
        constexpr uint32_t MAXIMUM_COLUMNS = 32;         // per type and per aspect
        constexpr uint32_t MAXIMUM_ASPECTS_PER_NODE = 4; // aspect rows kept in the slot itself, so a lookup stays one slot read; past 4 a slot is two cache lines for every node
        constexpr uint32_t MAXIMUM_NAME_LENGTH = 64;     // a type's or an aspect's name; a column's is half
        constexpr uint32_t COLUMN_NAME_LENGTH = 32;
        constexpr uint32_t DEFAULTS_CAPACITY = 2048; // bytes of column defaults a builder stages on the stack
        constexpr uint32_t DESCRIPTION_LENGTH = 192; // type_description_t::description as stored
        constexpr uint32_t MAXIMUM_MEMBERS = 64;     // members a builder stages over all its columns
        // A parent_first aspect is kept in order as the tree changes until the rows moved, and the parents rewritten below
        // a moved row, since its last view pass half its rows plus this; then it is marked and the next view repacks it
        // once
        constexpr uint32_t ORDER_REPAIR_SLACK = 64;
    } // namespace nodes

    namespace graphics
    {
        constexpr uint32_t MAXIMUM_VERTEX_BUFFERS = 8;
        constexpr uint32_t MAXIMUM_VERTEX_ATTRIBUTES = 16;
        constexpr uint32_t MAXIMUM_COLOR_TARGETS = 4;
        constexpr uint32_t MAXIMUM_SAMPLERS = 8;
        constexpr uint32_t MAXIMUM_STORAGE_TEXTURES = 8;
        constexpr uint32_t MAXIMUM_STORAGE_BUFFERS = 8;
        constexpr uint32_t MAXIMUM_UNIFORM_SLOTS = 4; // fixed by SDL_GPU

        // Per-draw records (records_t; draw with first_instance = record, the shader reads @record_index): the index
        // reaches the vertex stage as a per-instance attribute on the vertex buffer slot above bindings_t's (SDL allows
        // 16) at the last attribute location, from one index buffer per context.
        constexpr uint32_t RECORD_INDEX_VERTEX_BUFFER = MAXIMUM_VERTEX_BUFFERS;
        constexpr uint32_t RECORD_INDEX_LOCATION = MAXIMUM_VERTEX_ATTRIBUTES - 1;
        constexpr uint32_t RECORD_INDEX_CAPACITY = 65536; // records one frame's draws can address (4 bytes each, uploaded once)

        // Resource pool capacities (handles are recycled, so this is "alive at once").
        constexpr uint32_t POOL_BUFFERS = 2048;
        constexpr uint32_t POOL_TEXTURES = 2048;
        constexpr uint32_t POOL_SAMPLERS = 64;
        constexpr uint32_t POOL_SHADERS = 256;
        constexpr uint32_t POOL_PIPELINES = 256;
        constexpr uint32_t POOL_COMPUTE_PIPELINES = 64;
        constexpr uint32_t POOL_RECORDS = 64;
        constexpr uint32_t MAXIMUM_READ_REQUESTS = 64; // reads asked and not yet taken, per context (request_read); read_texture / read_buffer take one for their own while they wait

        constexpr uint32_t MAXIMUM_CONTEXTS = 4; // graphics devices alive at once (at most HANDLE_MAXIMUM_CONTEXTS)

        constexpr uint32_t FRAMES_IN_FLIGHT = 2;
        constexpr uint32_t STAGING_BUFFER_SIZE = 8 * 1024 * 1024; // upload staging ring per thread that uploads; larger uploads get a dedicated transfer buffer
        constexpr uint32_t MAXIMUM_COMMANDS = 16;                 // an app's own open commands per context: begin_commands and the frame. Implicit upload commands have a room of their own, one an upload thread
        constexpr uint32_t MAXIMUM_PIPELINE_SHAPES = 16;          // pass shapes one pipeline is built for (color formats, depth format, samples): 4 swapchain compositions x a pass with and without depth x 2 sample counts, since set_composition leaves the old format's shapes built; one past it is refused, never an older one evicted
        constexpr uint32_t MAXIMUM_UPLOAD_THREADS = 65;           // threads that upload to one context, each with a staging ring on first use: one jobs context's every worker and the main thread (graphics.cpp holds it)
    } // namespace graphics

    namespace audio
    {
        constexpr uint32_t MAXIMUM_CONTEXTS = 4;   // mixers alive at once
        constexpr uint32_t MAXIMUM_INSTANCES = 64; // simultaneously playing sound instances (tracks)
        constexpr uint32_t MAXIMUM_SOUNDS = 1024;
        constexpr uint32_t MAXIMUM_BUSES = 16;
    } // namespace audio

    namespace ui
    {
        constexpr float32_t POPUP_SHADOW_BLUR = 16.0f;  // points: a popup's shadow - a menu's, a panel's, the leader's hint panel
        constexpr float32_t POPUP_SHADOW_OFFSET = 4.0f; // points, down: the light above, as every raised surface has it
        constexpr float32_t LEADER_HINT_MARGIN = 12.0f; // points between the leader's hint panel and its area's edges

        constexpr uint32_t MAXIMUM_CONTEXTS = 15; // one per window (at most HANDLE_MAXIMUM_CONTEXTS: the core's builders are handles stamped with their context)

        // The core: parts built with begin_subtree per frame. The context keeps twice
        // this many part arenas, since a part spliced into a frame lives as long as that frame's
        // tree - through the next frame - while the next frame's parts are being built.
        constexpr uint32_t MAXIMUM_SUBTREES_PER_FRAME = 64;
        // An activity bar item's letters: read up to this many bytes - never past them, cut back to a
        // codepoint's start - so a text given as letters is never a way in. Two codepoints of up to four bytes each.
        constexpr uint32_t MAXIMUM_ACTIONBAR_LETTERS_BYTES = 8;
        constexpr uint32_t FRAME_ARENA_BLOCK_SIZE = 1024 * 1024; // each of the two frame arenas grows in blocks of this size
        constexpr uint32_t SUBTREE_ARENA_BLOCK_SIZE = 64 * 1024; // each part arena
        constexpr uint32_t PARALLEL_MEASURE_MINIMUM = 32;        // text leaves in a root before the measure pass goes to the jobs workers (description_t::jobs)
        constexpr uint32_t PARALLEL_MEASURE_BATCH = 16;          // text leaves per job
        // Named gradients a context owns (register_gradient): a fixed pool, allocated on the
        // first registration, so the pointer a paint takes is stable for the context's life.
        constexpr uint32_t MAXIMUM_GRADIENTS = 64;
        // **The software renderer's surface, a side at most, in pixels**: the 2D texture side every SDL_GPU
        // backend guarantees, so the software path never draws a window larger than the GPU path could show. A side past
        // it, or a size that is no number, refuses the present as a refused surface does.
        constexpr uint32_t SOFTWARE_SURFACE_MAXIMUM = 16384;
        // **A rounded corner's segments at most**: float32's rounding of the twentieth-of-a-pixel tolerance
        // gives at most 2,275 for any finite radius (near 560 thousand pixels), and a step of 0 from about 1.68 million -
        // so this ceiling holds only that and an infinite radius, and never cuts a corner the rule drew.
        constexpr uint32_t CORNER_SEGMENTS_MAXIMUM = 4096;

        // Interaction. These are behaviour, not look: a .pdoc theme has no
        // business saying how long a double click takes, so they are configuration rather than
        // theme tokens. Distances are points and scale with the context; times are seconds.
        constexpr uint32_t MAXIMUM_LAYERS = 32;             // floating layers open at once, per context
        constexpr uint32_t MAXIMUM_EVENTS_QUEUED = 1024;    // input events a context holds between frames
        constexpr uint32_t MAXIMUM_EVENT_TEXT_BYTES = 4096; // a text record's bytes `queue_event` takes: an IME's commit or a typed run is far below it
        constexpr float32_t DRAG_THRESHOLD = 4.0f;          // points a press travels before it becomes a drag (item_options_t::drag_threshold overrides)
        constexpr float32_t DOUBLE_CLICK_INTERVAL = 0.3f;   // seconds between two presses of one item
        constexpr float32_t DOUBLE_CLICK_DISTANCE = 6.0f;   // points the second press may sit from the first
        constexpr float32_t REPEAT_DELAY = 0.4f;            // seconds a press is held before it repeats (item_options_t::repeat)
        constexpr float32_t REPEAT_RATE = 0.05f;            // seconds between repeats after that
        constexpr float32_t SUBMENU_DELAY = 0.25f;          // seconds a menu row is hovered before its submenu opens
        constexpr float32_t WHEEL_SCROLL_POINTS = 48.0f;    // points one wheel notch scrolls. A wheel event that carries its own distance - a trackpad's swipe on macOS - scrolls by that and not by this
        // **A divider is grabbed over this many points across it**, centred on the band it is
        // drawn as (theme_t::divider_width, 3 in every preset): the dock's and a pane's, through
        // item_options_t::hit_outset, never narrower than the band. A grab zone is a matter of aim
        // and a band one of look, so the band stays the theme's and the zone is here.
        // AppKit gives a thin NSSplitView divider an effective rect "a little larger than the
        // drawn frame" and Apple's own sample widens a one-point divider by six; VS Code's sash
        // is four pixels across a one-pixel line and a window's own sizing border on Windows is
        // eight, those two from memory.
        constexpr float32_t DIVIDER_GRAB_WIDTH = 8.0f;
        // **How far an open tab that does not hold the keyboard is faded toward its fill**: a dock's
        // leaf whose panel the keyboard is not in - or every leaf, in a window behind another - draws
        // its open tab's accent line and an app's own label color this far toward the tab's fill,
        // its label in `text_muted` and its fill and outline as they are. Half is
        // what keeps the line apart from the fill on every preset - an accent that is faint at full
        // strength, as on the monochrome presets, still stands well clear of a wash.
        constexpr float32_t DOCK_TAB_UNFOCUSED_FADE = 0.5f;
        // **The slack at a dockspace's edge**, in points: a tab's drag of a dock
        // that floats is over a dockspace only once it is this far inside the shell's edge, and
        // stays over it to the edge - so the torn-out window and the tab's image do not trade
        // places while the pointer runs along an edge. Inward, since a window's own points are all
        // it has; a drag that began on a tab of the dockspace is over it from its begin.
        constexpr float32_t DOCK_TEAR_SLACK = 24.0f;
        // **A swipe keeps to one axis** where it begins within this many
        // degrees of one, in every container the core scrolls but one that pans freely
        // (`box_t::free_pan`) - decided once its travel reaches TRAVEL points, for the swipe and its
        // glide, as AppKit's scroll views and VS Code's editor keep to the predominant axis. Not
        // measured against a native view - nobody can read an angle off a scrolling view - but
        // stated: a drift under about a third of the travel (tan 20 degrees is 0.36) is a hand's and
        // not an intent. The feel in `code_editor` is the check that moves it.
        constexpr float32_t WHEEL_AXIS_LOCK_ANGLE = 20.0f;
        constexpr float32_t WHEEL_AXIS_LOCK_TRAVEL = 8.0f;
        // The left stick as a direction (description_t::gamepad_navigation). A stick is an axis
        // and a direction is a threshold crossing, so it needs two numbers and not one: a thumb
        // resting near a single threshold would chatter a menu up and down. In at ENTER, out at
        // LEAVE, and a direction repeats on the same clock a held key does.
        constexpr float32_t GAMEPAD_STICK_ENTER = 0.5f;
        constexpr float32_t GAMEPAD_STICK_LEAVE = 0.3f;

        // Drag and drop. What follows the pointer while a payload is dragged, what says
        // "here" on the item that takes it, how long a drag is held over a thing before it opens,
        // and the scroll a drag gets by resting at the edge of what it is over.
        constexpr float32_t DRAG_IMAGE_OFFSET = 12.0f;  // points right of and below the pointer the image's corner sits - and as far left of it or above it where the window ends: clear of the cursor, and of what is under it
        constexpr float32_t DRAG_IMAGE_WIDTH = 240.0f;  // points: the widest its label is before it is cut
        constexpr float32_t DRAG_IMAGE_PICTURE = 32.0f; // points: the square the picture is drawn in, and an icon with no label beside it (beside a label an icon is the label's size)
        constexpr float32_t DRAG_IMAGE_OPACITY = 0.9f;  // what is carried is a picture of the thing, not the thing
        // The accent's alpha over a target that takes the drag. 0.2 and not the 0.12 it began at:
        // measured per preset over each ground a target sits on (background, surface,
        // background_raised), 0.12 came to a perceptual distance of 0.008 on Tiniri Dark's surface,
        // whose accent is close to it in tone - under the 0.012 the library holds any wash to - and
        // 0.2 clears that on every preset and ground (0.013 at the least, 0.11 on a light one). The
        // border beside it is what a faint wash leans on, and it is measured too (pyco-base-tests).
        constexpr float32_t DROP_HIGHLIGHT_WASH = 0.2f;
        constexpr float32_t DRAG_SPRING_DELAY = 0.5f; // seconds a payload drag is held over a drag_hover item before a component opens it (the core opens nothing)
        // The edge scroll. **Resting at the edge is the trigger and the band inside it is the
        // steering**: a container under a drag is armed only once the pointer has rested within
        // the tolerance of an edge it can still scroll towards. Within the tolerance, because a
        // row at a list's edge is a row a person wants to drop on like any other, and a band that
        // was live from the start would scroll it away from them. Rested, because what crosses an
        // edge is not asking: armed on arrival, a list lurched by a frame or two of travel every
        // time a drag passed through its edge on the way in or out. Waiting is the convention
        // too: OLE waits DD_DEFSCROLLDELAY, 50 ms, in its inset before the first scroll, and
        // GTK's tree view 150. Armed, the rate rises with the square of how deep into the band
        // the pointer is, so most of the travel is fine control. It lets go at the band's inner
        // boundary, the slowest point, so stopping is continuous. Held at the edge, the seconds
        // there raise the edge's own rate: what a drag against the end of a long list has left
        // to ask with. Points a second, against ui::delta - the clamped one, so a hitch does not
        // teleport the list and a held clock neither arms nor scrolls.
        constexpr float32_t DRAG_SCROLL_TOLERANCE = 6.0f;  // points inside a scroll container's edge that count as being at it: where the rest that arms it is counted
        constexpr float32_t DRAG_SCROLL_DELAY = 0.125f;    // seconds rested there before it is armed: a drag passing through has left the tolerance long before, and a person holding still does not notice the wait
        constexpr float32_t DRAG_SCROLL_BAND = 32.0f;      // points inside the edge that steer it once armed; its inner boundary lets go
        constexpr float32_t DRAG_SCROLL_SLOWEST = 60.0f;   // points a second at the band's inner boundary
        constexpr float32_t DRAG_SCROLL_EDGE = 600.0f;     // ... at the edge
        constexpr float32_t DRAG_SCROLL_FASTEST = 3000.0f; // ... once held at the edge for DRAG_SCROLL_DWELL seconds
        constexpr float32_t DRAG_SCROLL_DWELL = 2.0f;
        // For a gesture that asks for the edge scroll (item_options_t::edge_scroll - a marquee): the
        // points past the edge that stand for the whole dwell. A drop that leaves a container has
        // gone somewhere else, and its edge lets go; a gesture belongs to the item it began on, so
        // carried out past its container's edge it is asking for more of that container, and how
        // far out is how hard. Holding still reaches in DRAG_SCROLL_DWELL seconds what this far
        // outside reaches at once - the data grid's rule, and its number.
        constexpr float32_t DRAG_SCROLL_REACH = 180.0f;
        // The tile view. A tile's picture is a square of TILE_SIZE points unless
        // the options say a size, with at least TILE_GAP between two cells and round the whole
        // grid; the zoom keeps the size inside MINIMUM..MAXIMUM, a wheel notch being one STEP -
        // small enough that a pinch, which sends a ratio a frame, and a notch feel like one control.
        constexpr float32_t TILE_SIZE = 96.0f;
        constexpr float32_t TILE_GAP = 8.0f;
        constexpr float32_t TILE_SIZE_MINIMUM = 32.0f;
        constexpr float32_t TILE_SIZE_MAXIMUM = 256.0f;
        constexpr float32_t TILE_ZOOM_STEP = 1.1f;

        // Motion. The durations themselves are theme tokens - they are part of
        // a preset's character - and these are the numbers no preset should be able to get wrong.
        constexpr float32_t MOTION_MAXIMUM_DELTA = 0.1f;        // seconds ui::delta reports at most: a hitch must not detonate a spring
        constexpr float32_t MOTION_FAST = 0.09f;                // theme_t::motion_fast unset: a control's state ramp
        constexpr float32_t MOTION_NORMAL = 0.18f;              // motion_normal unset: a layer, a scroll
        constexpr float32_t MOTION_SLOW = 0.32f;                // motion_slow unset: a large surface
        constexpr float32_t MOTION_SPRING_STIFFNESS = 220.0f;   // motion_spring unset
        constexpr float32_t MOTION_SPRING_DAMPING = 22.0f;      // ~0.74 of critical at that stiffness: a little overshoot, no ring
        constexpr float32_t MOTION_SPRING_STEP = 1.0f / 240.0f; // the fixed substep a spring integrates at, so 60 Hz and 144 Hz agree
        constexpr uint32_t MOTION_SPRING_MAXIMUM_STEPS = 32;    // substeps one frame may take: MAXIMUM_DELTA / STEP, and a bound that cannot be wrong
        constexpr float32_t MOTION_SETTLE_VALUE = 0.0005f;      // how near the target a spring is called settled
        constexpr float32_t MOTION_SETTLE_VELOCITY = 0.02f;     // and how slow
        constexpr float32_t LAYER_SCALE_FROM = 0.96f;           // a popup or a menu grows from this about its anchor's corner as it opens
        constexpr float32_t LAYER_TRAVEL = 6.0f;                // points a tooltip and a modal sheet rise through as they arrive
        constexpr float64_t SCROLL_SETTLE_POINTS = 0.25;        // how near its target an eased scroll is called arrived

        // The code editor. A fold's block is found by walking forward over the
        // highlighter's bracket tokens, which is the one thing in the editor whose cost is the
        // block's length rather than the viewport's - so it is bounded, and a block that has not
        // closed inside the bound is not foldable rather than folded to it.
        constexpr uint32_t CODE_FOLD_SCAN_LINES = 4096;    // lines a fold looks ahead over, by brackets or by indentation
        constexpr uint32_t CODE_ROW_BYTES = 1024;          // bytes a row of a long line holds: a line longer is drawn as rows of this many, each laid out only when seen
        constexpr uint32_t CODE_ROW_STARTS = 2048;         // row starts a view keeps: its rows, its strip's and a jump's, 12 bytes each
        constexpr uint32_t CODE_POINTED_WORD_BYTES = 1024; // the longest word a hover or a Command-held link is about: read no further, so a megabyte's run of one kind - a line of flags - costs a row's read a frame
        constexpr uint32_t CODE_WRAP_TREES = 8;            // long lines a wrapping view keeps the wrapped rows of: 4 bytes a byte-row, 20 KB for 5 MB
        constexpr uint32_t CODE_ROW_START_WINDOW = 1024;   // bytes a row's start is first looked for back through, before a start kept or the run
        constexpr uint32_t CODE_TAB_COLUMNS = 4;           // the indentation of a language with no indent string, and a tab's columns in one whose indent is a tab (the document's indentation drives every width)
        constexpr uint32_t CODE_MAXIMUM_INDENT_WIDTH = 16; // columns a level or a tab may span: set_code_indentation refuses past it, a language's indent is held to it
        // Find is the one thing here whose work is the document's length rather than the
        // viewport's, so it is spread over frames: a query typed into a large file settles over a
        // few of them and the strip says "1 234+" while it is still walking. The bracket walk and
        // the guide's look-ahead are bounded for the same reason a fold's walk is.
        constexpr uint32_t FIND_BUDGET_BYTES = 4 * 1024 * 1024; // bytes one frame scans for matches
        constexpr uint32_t MAXIMUM_FIND_MATCHES = 100000;       // matches kept; past it the strip says how many it stopped at
        // A pattern's walk (`code_find_t::regex`) is budgeted by the steps of the VM, not by bytes: each frame's search runs
        // until it has spent these steps and pauses there, taken up again the next frame where it stopped
        // (`text::regex_search_step`), so a frame costs these and a code point's work whatever the pattern, and the walk
        // over the text reads it once. Replace all's expansions together - `$&` a hundred times over a long match is a lot of text
        // from a short replacement - at most REPLACE_ALL_BYTES, or nothing is written and the strip says why.
        constexpr uint64_t FIND_BUDGET_STEPS = 32ull * 1024 * 1024;
        constexpr uint64_t REPLACE_ALL_BYTES = 64ull * 1024 * 1024;
        // The word the caret is in, washed wherever else it appears. Unlike find it covers the
        // **visible lines** and nothing else - a wash nobody counts and nothing walks to has no
        // reason to know about a line off screen - so it needs no budget, only a margin so a
        // wheel that moves a row need not be waited on, and a ceiling no viewport reaches.
        constexpr uint32_t WORD_HIGHLIGHT_MARGIN_LINES = 32;
        constexpr uint32_t MAXIMUM_WORD_HIGHLIGHTS = 2000;
        constexpr uint32_t BRACKET_MATCH_LINES = 512;  // lines the bracket walk looks each way before it gives up
        constexpr uint32_t NAVIGATION_ENTRIES = 64;    // jumps a document remembers; the oldest goes first
        constexpr uint32_t CODE_COMMAND_QUEUE = 16;    // commands `run_code_command` holds for a view's next frame; one past it is refused
        constexpr uint32_t CODE_GUIDE_LOOK_AHEAD = 64; // lines a blank line looks down for the indentation its guides take

        // The language provider. The delay is what makes a compiler usable
        // behind a keystroke: the text has to settle before it is asked, and it is never asked
        // again until the version it was last given has come back. The two capacities bound what
        // one frame reads back from a provider, which is a provider's answer and not pyco base's -
        // a list longer than the cap is truncated and said to be.
        //
        // **The versions held** are how far behind a token layer may answer and
        // still be placed: one bridge a version sent, from the text it was sent with to now. A send
        // goes at most once a delay while a person types, and a language server's semantic tokens
        // for a large C++ file come one to three seconds after the edit - ten sends behind; sixteen
        // is that and nearly five seconds of margin. An answer older than the window is dropped:
        // the text it is about is that far gone, and the layer's next publish says it again.
        constexpr float32_t ANALYSIS_DELAY = 0.3f;              // seconds the text must settle before the provider is asked
        constexpr uint32_t ANALYSIS_VERSIONS_HELD = 16;         // the last versions sent a token layer is placed for
        constexpr uint32_t MAXIMUM_DIAGNOSTICS = 4096;          // diagnostics one document keeps from one analysis
        constexpr uint32_t MAXIMUM_PROVIDER_FOLD_RANGES = 8192; // fold ranges one document keeps from one analysis

        // **A source's versions**: the same bound for a source an app keeps - git's
        // diff, a session's history, a checker - which takes a snapshot, computes on a worker and
        // publishes for it later. A diff of a large file comes a second or two behind the edit, and a
        // source takes a snapshot at most as often as the provider sends; one that takes past the
        // bound without publishing loses its oldest, and an answer about it is drawn as nothing.
        constexpr uint32_t SOURCE_VERSIONS_HELD = 16; // the last versions a source took that what it publishes is placed for
        // Completion, hover and signature help (half B). The word window is
        // what keeps "the identifiers already in the file" from being a walk of the file: the
        // lines around the caret are where a local name is, and the rest of a million-line
        // document has nothing to do with what is being typed.
        constexpr uint32_t EDIT_PASSED_CHORDS = 16;       // chords a text field or area leaves to its ancestors (text_field_options_t::passed): a window's keys, its query hosting them
        constexpr uint32_t COMPLETION_VISIBLE_ROWS = 10;  // rows the popup shows before it scrolls
        constexpr uint32_t COMPLETION_WORD_LINES = 200;   // lines either side of the caret the document's own identifiers come from
        constexpr uint32_t COMPLETION_WORD_BYTES = 65536; // ... and bytes, at most: a line of megabytes is read no further
        constexpr uint32_t MAXIMUM_COMPLETIONS = 256;     // items one popup holds, the provider's and the document's together
        // A completion item's ceilings (B7): past one, the item is left out and counted, never cut.
        constexpr uint32_t COMPLETION_TEXT_BYTES = 4096;           // each of label, detail, insert, filter, sort, an edit's text
        constexpr uint32_t COMPLETION_ADDITIONAL_EDITS = 16;       // edits elsewhere in the document one item makes
        constexpr uint32_t COMPLETION_DOCUMENTATION_BYTES = 16384; // its documentation
        constexpr uint32_t COMPLETION_COMMIT_BYTES = 8;            // its commit characters
        // The questions that answer with edits (B4): format, rename, code actions.
        constexpr uint32_t PROPOSED_EDITS = 10000;        // hunks one answer holds, this document's and other files' each: past it, refused
        constexpr uint32_t CODE_ACTIONS = 64;             // actions one menu asks for
        constexpr uint32_t CODE_ACTION_TITLE_BYTES = 256; // an action's title, cut at a codepoint past it
        constexpr uint32_t RENAME_NAME_BYTES = 1024;      // a new name, and the symbol's own: one longer is not renamed
        constexpr float32_t CODE_QUESTION_SECONDS = 5.0f; // seconds a question is asked before it is timed out
        constexpr float32_t HOVER_DELAY = 0.4f;           // seconds the pointer rests on one word before its tooltip opens
        // The popups (B8). A hover may be entered - its links pressed, its text scrolled - so it stays open while the
        // pointer is in it, and for a moment on the way from the word to it; past its height it scrolls.
        constexpr float32_t CODE_HOVER_LEAVE_SECONDS = 0.3f;           // the way from the word into the popup: it stays this long after the word is left
        constexpr float32_t CODE_POPUP_MAXIMUM_HEIGHT_EM = 24.0f;      // the provider's content shows at most this many ems, and never more than half the window, before it scrolls
        constexpr uint32_t CODE_POPUP_DOCUMENTATION_BYTES = 16 * 1024; // a provider's hover or documentation text drawn or handed on: a stranger's, cut here before any layout
        // The minimap. Three points a line and one a character is what a strip
        // of a readable size works out to: at an 800-point view that is ~266 lines on the strip
        // against the ~44 rows of text beside it, which is the ratio that makes it a map.
        constexpr float32_t CODE_MINIMAP_WIDTH = 110.0f;        // points the strip takes out of the text
        constexpr float32_t CODE_MINIMAP_LINE = 3.0f;           // points a line takes in it
        constexpr float32_t CODE_MINIMAP_COLUMN = 1.0f;         // points a character takes
        constexpr float32_t CODE_MINIMAP_MINIMUM = 120.0f;      // points of text the strip never eats into: a narrow panel keeps its code
        constexpr float32_t CODE_MINIMAP_BOX_MINIMUM = 12.0f;   // points the viewport's box never shrinks below: one a pixel tall in a huge file is a mark nobody can aim at
        constexpr float32_t CODE_MINIMAP_BOX_ALPHA = 0.22f;     // it is a wash over the lines it points at, never a fill: a solid one hides them
        constexpr float32_t CODE_MINIMAP_MARK_FRACTION = 0.08f; // of the strip's width, the column a change or a diagnostic stands in: a fraction, so a narrower strip keeps the proportion the gutter's lanes have
        constexpr uint32_t CODE_FIELD_ROWS = 4;                 // visible rows a code field shows when the caller names none
        constexpr uint32_t CODE_FIELD_MAXIMUM_ROWS = 24;        // and the most it grows to when it is asked to grow at all

        // The minimap's marks on the vertical scrollbar's track while no strip is on the screen: the document folds into
        // rows of this height, a row a mark, so the track's marks are bounded by its height and never by what is marked.
        constexpr float32_t CODE_TRACK_MARK = 2.0f; // points; whole device pixels, at least one

        // The inspector. It declares elements only while it is shown, so these
        // bound what one shown inspector costs: the rows a pane lists at once, the frames the
        // timing strip keeps and the key routings the Input pane remembers.
        constexpr uint32_t INSPECTOR_TIMING_FRAMES = 120; // frames in the timing strip
        constexpr uint32_t INSPECTOR_KEY_LOG = 16;        // key routings of the last frame kept for the Input pane
        constexpr uint32_t INSPECTOR_ROWS = 4096;         // entries the State pane lists before it says how many it left out (the windowed panes have no cap)
        constexpr uint32_t INSPECTOR_PATH_DEPTH = 24;     // anonymous levels between the selection and the nearest ancestor with an id; past it the ancestor is selected instead
        constexpr uint32_t ABANDONED_DEPTH = 256;         // containers an abandoned frame keeps the seeds of past its latch: an id deeper is not known, and a state written under one is dropped and said
        constexpr uint32_t INSPECTOR_FILTER_CAPACITY = 48;
        constexpr float32_t INSPECTOR_WIDTH = 380.0f; // points: the pane, docked to the window's right edge
        constexpr float32_t INSPECTOR_ROW_HEIGHT = 16.0f;
        constexpr float32_t INSPECTOR_FONT_SIZE = 11.0f;
        // Charts. Behaviour and capacity, not look.
        constexpr float32_t CHART_TICK_SPACING = 40.0f;      // points between major ticks on a value axis when the caller names none: about three labels in a 120-point axis
        constexpr uint32_t CHART_MAXIMUM_TICKS = 256;        // ticks one axis may produce; a ladder that would exceed it steps up a rung
        constexpr uint32_t CHART_PALETTE_SIZE = 12;          // categorical series colors in a theme; past it the palette repeats with a dash pattern, because a thirteenth color is one nobody can tell from the first twelve
        constexpr uint32_t CHART_DECIMATION_MINIMUM = 16384; // samples below which a series is walked directly: a pyramid over a few hundred points costs more to build than the walk it replaces
        constexpr uint32_t CHART_MAXIMUM_SERIES = 64;        // marks recorded in one chart's frame
        constexpr uint32_t CHART_MAXIMUM_DECIMALS = 6;       // decimal places an axis label may carry: scale_label_decimals answers about a ladder step, which is round by construction, and this is what a caller handing it an arbitrary value gets instead of twelve
        constexpr uint32_t CHART_SMOOTH_STEPS = 8;           // points a monotone cubic emits per segment: enough that a curve reads as one at any size a chart is drawn
        constexpr float32_t CHART_DASH_ON = 6.0f;            // points of a dash, and of the gap after it
        constexpr float32_t CHART_DASH_OFF = 4.0f;
        constexpr uint32_t CHART_PYRAMID_LEVELS = 24; // min/max mip levels over a series: 2^25 samples, past which the top level is simply the coarsest kept        // marks recorded in one chart's frame

        // The data grid. Nothing here is per row or per column: the sizes an axis keeps
        // are the entries that *differ* from its default, so the only capacity below that grows
        // with the data is the one an app makes by resizing or hiding entries itself.
        constexpr float32_t GRID_DEFAULT_SIZE = 24.0f;         // what an axis whose default_size is still 0 reads as, so an axis is never degenerate before a grid_view has resolved it
        constexpr float32_t GRID_DEFAULT_COLUMN_WIDTH = 80.0f; // what grid_view puts in a column axis: a column has no control_height to be sized from, as a row does
        constexpr float32_t GRID_MINIMUM_SIZE = 8.0f;          // points a resize drag cannot go below; hiding is not subject to it
        constexpr float32_t GRID_MINIMUM_EM = 6.0f;            // the floor grid_style_t::shrink_to_fit stops at
        constexpr float32_t GRID_FROZEN_FRACTION = 0.5f;       // of the shell, per axis, that a frozen band may take: past it the band is what fits and the app's count is left untouched
        constexpr uint32_t GRID_SLACK = 2;                     // entries pulled past each open edge, so a scroll of one row does not re-pull the viewport
        constexpr uint32_t GRID_MAXIMUM_BANDS = 4;             // per axis: a header, a frozen leading, a scrolling (two under a split, which excludes a freeze on that axis), a frozen trailing
        constexpr uint32_t GRID_REVEAL_MARGIN = 1;             // entries of clearance the keyboard keeps when it walks a caret to an edge; a pointer needs none
        constexpr uint32_t GRID_MAXIMUM_RANGES = 256;          // selection ranges before the oldest coalesce into their bounding box
        constexpr uint32_t GRID_MAXIMUM_MERGES = 1024;         // merges pulled for one pane in one frame
        constexpr uint32_t GRID_CACHE_ENTRIES = 4096;          // laid-out cell paragraphs kept, keyed by content
        constexpr float32_t GRID_BORDER_GRAB = 3.0f;           // points either side of a header's border that resize it rather than select
        constexpr float32_t GRID_SEAM_SHADOW = 6.0f;           // points a frozen band's shadow falls over the scrolling side, once that band is scrolled away from its start
        constexpr float32_t GRID_FILL_HANDLE = 7.0f;           // points square, on the selection's bottom-right corner
        constexpr float32_t GRID_PREVIEW_OUTLINE = 1.0f;       // points: what a fill or a move in flight outlines its target with, thinner than the selection's own border because it is what the range is about to be rather than what it is
        constexpr float32_t GRID_FILL_HANDLE_RING = 1.0f;      // points of the sheet's own surface around it, so the square has an edge where it sits on a gridline at the corner of two cells
        constexpr float32_t GRID_EDGE_GRAB = 3.0f;             // points inside the selection's border that move it rather than start a new one
        // Auto-scroll while a drag is held at or past a pane's edge. The rate is in **entries a
        // second** rather than in points a frame: a person watching a drag counts rows going past,
        // not points, so a sheet with tall rows and one with short rows must run at the same speed.
        constexpr float32_t GRID_AUTO_SCROLL_TOLERANCE = 6.0f;     // points inside the pane's edge that count as reaching it, since a hand cannot hold a pointer on a window's last row of pixels. **Reaching the edge is the only thing that arms the scroll** - the band below is what it is steered with afterwards, never what starts it
        constexpr float32_t GRID_AUTO_SCROLL_MARGIN = 0.1f;        // of the pane: the band inside the edge that stands in for the room outside the window once the drag has reached that edge - the only way a maximized sheet has to vary the speed at all
        constexpr float32_t GRID_AUTO_SCROLL_CELLS = 2.0f;         // ...and never deeper than this many default entries, so a large pane does not give a tenth of itself away
        constexpr float32_t GRID_AUTO_SCROLL_SLOWEST = 1.0f;       // entries a second at the band's inner boundary, which is also where it lets go: a creep, so a drag can be stopped on the row it was going for
        constexpr float32_t GRID_AUTO_SCROLL_EDGE = 20.0f;         // ...at the pane's own edge, which is as fast as a drag that cannot leave the window gets
        constexpr float32_t GRID_AUTO_SCROLL_FASTEST = 50.0f;      // ...and this far outside it and anywhere further: the further from the band's inner boundary, the faster, the whole way
        constexpr float32_t GRID_AUTO_SCROLL_REACH = 180.0f;       // points past the pane's edge over which it goes on accelerating to that
        constexpr float32_t GRID_AUTO_SCROLL_DWELL = 2.0f;         // seconds held at the edge or past it to reach FASTEST, so a drag with nowhere further to go can still ask for as much as the room outside could; the band inside the edge is steering and never accelerates, so being in it resets this
        constexpr float32_t GRID_AUTO_SCROLL_SPRINT_DWELL = 10.0f; // ...and to reach the sprint, which only the clock can ask for: the room outside a window is finite and a sheet's rows are not
        constexpr float32_t GRID_AUTO_SCROLL_SPRINT = 1000.0f;     // entries a second at that point - a million-row sheet crossed by holding still, which no distance could have said
        constexpr float32_t GRID_ZOOM_STEP = 1.1f;                 // per wheel notch with Control or Super held
        constexpr float32_t GRID_ZOOM_MINIMUM = 0.25f;             // what a sheet may be zoomed to, either way
        constexpr float32_t GRID_ZOOM_MAXIMUM = 4.0f;
        // Bytes an open editor's buffer holds, the terminator included - one editor at a time, so
        // this is the whole cost. Excel caps a formula at 8 192 characters and a cell's text at
        // 32 767; a value already longer than this opens in a buffer sized to fit it with the
        // same headroom again, so what the number decides is only how much can be *typed* into a
        // cell that was short, which is what a person does.
        constexpr uint32_t GRID_EDIT_CAPACITY = 8192;
        // How far past its own column the library's editor may spill, as a multiple of the cell's
        // width - a value that does not fit is drawn over the cells to its right as it is in every
        // spreadsheet, and the pane's edge is where it stops whatever this says.
        constexpr float32_t GRID_EDITOR_SPILL = 3.0f;

        // Authoring controls. Behaviour and geometry, not look: how close a press has
        // to be to the line before it adds a point is no more a theme's business than how long a
        // double click takes.
        constexpr uint32_t CURVE_MAXIMUM_POINTS = 256;        // points one curve's editor will add past; the value type itself does not care, so a curve built in code or read from a file may hold more and is edited without being truncated
        constexpr float32_t CURVE_HANDLE_SIZE = 7.0f;         // points across a point's mark, and its hit box: one function answers both, or a target the eye sees is one the pointer cannot hit
        constexpr float32_t CURVE_TANGENT_SIZE = 5.0f;        // ...and across a tangent handle's, which is smaller because it is only ever reachable on a selected point
        constexpr float32_t CURVE_HIT_DISTANCE = 6.0f;        // points from the drawn line within which a press adds a point rather than starting a box
        constexpr float32_t CURVE_PLOT_MARGIN = 5.0f;         // points of the element the plot does **not** use, all round. A curve's first and last points sit on the domain's own edges, so with no margin their marks are half outside the element - clipped, and past the edge of what the hit test will answer for, which makes the two most-dragged points of a tone curve ungrabbable. Half a handle is the floor; this is that plus the border
        constexpr float32_t CURVE_MINIMUM_SPACING = 0.001f;   // of the x domain: how close a dragged point stops to its neighbour, so the order can never change under a drag
        constexpr float32_t CURVE_NUDGE = 0.01f;              // of the domain, per arrow press, where no snap is set; Shift is ten of them
        constexpr float32_t CURVE_ZOOM_STEP = 0.12f;          // per wheel notch, as the charts' own zoom steps
        constexpr float32_t CURVE_LINE_WIDTH = 1.5f;          // points the active curve is stroked at
        constexpr uint32_t CURVE_THUMBNAIL_SAMPLES = 24;      // columns a curve_field's thumbnail is sampled at: a picture of the shape in a zone one row tall
        constexpr uint32_t CURVE_MAXIMUM_PLOT_SAMPLES = 2048; // columns the plot is ever sampled at, whatever its width in device pixels

        // ...the histogram and the levels
        constexpr float32_t HISTOGRAM_HEIGHT = 96.0f;           // points a histogram view is tall when it is given no height
        constexpr float32_t HISTOGRAM_OVERLAY_OPACITY = 0.55f;  // each channel of an overlay, so the overlap reads as a mix rather than as whichever was drawn last
        constexpr float32_t HISTOGRAM_BACKDROP_OPACITY = 0.18f; // ...and behind a curve editor's grid, where it is a reference and never the subject
        constexpr float32_t HISTOGRAM_CLIP_FRACTION = 0.002f;   // of a channel's samples in its first or last bin before the clipping mark lights: what "there is detail past the end of the range" means as a number
        constexpr float32_t HISTOGRAM_LOG_FLOOR = 1.0f;         // added before the log, so an empty bin is 0 and a bin of one sample is still visible
        constexpr uint32_t HISTOGRAM_MAXIMUM_BINS = 4096;       // per channel; an image histogram is 256 and a view has nowhere to draw more than a few thousand
        constexpr uint32_t HISTOGRAM_MAXIMUM_CHANNELS = 64;     // rows one histogram may carry - an image's five, or a data set's own columns - bounded so no size derived from them can wrap
        constexpr uint32_t HISTOGRAM_ROWS_PER_JOB = 64;         // image rows one parallel_for batch counts, so a small image does not pay for a fan-out it cannot use

        constexpr float32_t LEVELS_MINIMUM_GAP = 1.0f / 255.0f; // how close the black and white handles stop to each other: one step of the 0..255 the fields show, so the two doors on one number cannot disagree about whether they have met
        constexpr float32_t LEVELS_GAMMA_MINIMUM = 0.1f;        // what the control allows; the value type takes any positive gamma
        constexpr float32_t LEVELS_GAMMA_MAXIMUM = 9.99f;       // ...at the two decimals the field shows, so typing the maximum back reads as the maximum
        constexpr float32_t LEVELS_TRACK_HEIGHT = 12.0f;        // points of the handle strip under a histogram or a ramp
        constexpr float32_t LEVELS_HANDLE_SIZE = 9.0f;          // points across a handle's triangle and its hit box, one box for both: a triangle fills half its box, so it is drawn larger than a curve's square mark
        constexpr float32_t LEVELS_RAMP_HEIGHT = 14.0f;         // ...and of the output ramp itself

        // The checkerboard a translucent color is read against (ui::checkerboard_paint): neutral
        // greys rather than theme tokens, because its whole job is to be recognisably not-the-color
        // whatever the theme is and whatever the color turns out to be. Defined once - the color
        // picker, a field's swatch, a gradient's ramp and stops and the canvas all draw this one.
        constexpr float32_t CHECKERBOARD_LIGHT = 0.66f;
        constexpr float32_t CHECKERBOARD_DARK = 0.41f;

        // the gradient editor and its field
        constexpr float32_t GRADIENT_RAMP_HEIGHT = 24.0f;      // points of the ramp the editor shows its run in, drawn by the renderer over the checkerboard
        constexpr float32_t GRADIENT_TRACK_HEIGHT = 14.0f;     // points of the strip flush under the ramp: a stop's house hangs from its top with the roof's tip on the ramp's edge, the midpoint diamonds hang at roof height between the houses, and the last point is the line the houses stand on
        constexpr float32_t GRADIENT_STOP_SIZE = 13.0f;        // points across a stop's mark and its hit box - one function answers both
        constexpr float32_t GRADIENT_DIAMOND_SIZE = 9.0f;      // ...and across a midpoint's diamond, offered only beside the selected stop
        constexpr float32_t GRADIENT_REMOVE_DISTANCE = 24.0f;  // points a dragged stop is pulled off the track before the release takes it away; past it the mark wears the error tint, which is the preview
        constexpr float32_t GRADIENT_MIDPOINT_MINIMUM = 0.05f; // how near a midpoint comes to either stop of its segment: Photoshop's 5 %, since a hint at an end is a hard edge and a hard edge is two stops' job
        constexpr float32_t GRADIENT_NUDGE = 0.01f;            // of the run per Shift+arrow on the selected stop; with Control or Super as well, a tenth of it
        constexpr float32_t GRADIENT_SWATCH_SIZE = 52.0f;      // points across the preview of the run laid by the editor's geometry
        constexpr float32_t GRADIENT_POPUP_WIDTH = 320.0f;     // the field's layer, which holds the whole editor

        // the canvas. A zoom is device pixels per image pixel, so 1 is one image
        // pixel on one device pixel on any display, and the two ends are the zoom ladder's own.
        constexpr float32_t CANVAS_MINIMUM_ZOOM = 1.0f / 64.0f;
        constexpr float32_t CANVAS_MAXIMUM_ZOOM = 64.0f;
        constexpr float32_t CANVAS_ZOOM_NOTCHES = 3.0f;    // wheel notches to a doubling: a notch multiplies the zoom by 2^(1/3), a trackpad's fraction of one by its own fraction
        constexpr float32_t CANVAS_PIXEL_GRID_ZOOM = 8.0f; // the pixel grid appears from this zoom up: below it the lines would be closer than they are wide
        // The pixel grid is drawn over the person's picture and not over a token, so it is a neutral
        // grey part-transparent - the color picker's rings are the same argument - which reads over
        // black and over white alike.
        constexpr float32_t CANVAS_PIXEL_GRID_GREY = 0.5f;
        constexpr float32_t CANVAS_PIXEL_GRID_ALPHA = 0.45f;
        constexpr float32_t CANVAS_MARGIN = 64.0f;          // points the container may scroll the image past its edge when it is larger than the view
        constexpr float32_t CANVAS_RULER_THICKNESS = 18.0f; // points across a ruler strip
        constexpr float32_t CANVAS_RULER_FONT = 9.0f;       // points: a ruler's labels
        constexpr float32_t CANVAS_RULER_SPACING = 56.0f;   // points between a ruler's labelled ticks at the least
        constexpr float32_t CANVAS_GUIDE_GRAB = 7.0f;       // points across the strip a guide is picked up by
        constexpr float32_t CANVAS_SNAP_DISTANCE = 6.0f;    // points within which the selection drag snaps to a guide or an image edge
        constexpr float32_t CANVAS_CHECKER_SQUARE = 8.0f;   // points a checker cell under the image, whatever the zoom: it stands for transparency and is not part of the picture

        // the waveform. Its window is in seconds, a notch zooms by the canvas's
        // step, and the deepest zoom holds WAVEFORM_MINIMUM_FRAMES frames across the view.
        constexpr float32_t WAVEFORM_ZOOM_NOTCHES = 3.0f; // wheel notches to a doubling, the canvas's
        constexpr uint32_t WAVEFORM_MINIMUM_FRAMES = 16;  // the deepest zoom: this many frames across the whole view
        // Level 0 of a sound's pyramid is 2^6 = 64 frames a block. With the sum of squares that is
        // half a byte a sample beside the sound's four, and a column's two ragged ends are at most
        // 126 samples read directly; at the line mark's pairs it would be four times the sound.
        constexpr uint32_t WAVEFORM_PYRAMID_BASE = 6;
        constexpr float32_t WAVEFORM_PEAK_OPACITY = 0.45f;      // the extremes, with the RMS body drawn whole inside them
        constexpr float32_t WAVEFORM_DECIBEL_FLOOR = -60.0f;    // dB at the baseline of a `decibels` lane: silence, and anything quieter
        constexpr float32_t WAVEFORM_SELECTION_OPACITY = 0.35f; // the selection's wash when the theme sets no chart brush: `selection` at this, the chart's own fallback
        constexpr float32_t WAVEFORM_RULER_THICKNESS = 18.0f;   // points across the strip of seconds, the canvas's ruler's
        constexpr float32_t WAVEFORM_RULER_SPACING = 72.0f;     // points between labelled ticks at the least: an `m:ss.mmm` is wider than a pixel's number
        constexpr float32_t WAVEFORM_DOT_SIZE = 3.0f;           // points across a sample's dot, once the samples themselves are drawn
        // **The envelope's columns at most**: a column a device pixel of the element, up to 2^24 - past it
        // an element's own coordinates are no longer whole pixels in float32, so nothing drawn there is exact anyway, and
        // below it nothing changes. Past it the columns are widened to span the whole window still: coarser, never cut.
        constexpr uint32_t WAVEFORM_COLUMNS_MAXIMUM = 1u << 24;
        constexpr float32_t WAVEFORM_PLAYHEAD_MARK = 8.0f; // points across the playhead's triangle in the ruler
        // a docked panel's texts, inline in its record - nothing allocated, nothing refused. Each room holds
        // its terminator; a text past it is cut at a codepoint and ends with an ellipsis, so it never reads as whole.
        constexpr uint32_t DOCK_TAB_LABEL_CAPACITY = 256;              // bytes: any platform's longest file name (255) whole
        constexpr uint32_t DOCK_TAB_DETAIL_CAPACITY = 128;             // bytes: the tab's second text
        constexpr uint32_t DOCK_TAB_TOOLTIP_CAPACITY = 4096;           // bytes: a full path on every platform (Linux's PATH_MAX)
        constexpr char DOCK_PANEL_NAME_SEPARATOR[] = " \xe2\x80\x94 "; // "label - detail" with an em dash, as a macOS title writes it
        // The composed name whole - a floating window's title, which the Window menu and accessibility read whole: each
        // text's bytes, the separator's and one terminator, so a change to either room carries over
        constexpr uint32_t DOCK_PANEL_NAME_CAPACITY = (DOCK_TAB_LABEL_CAPACITY - 1) + (sizeof(DOCK_PANEL_NAME_SEPARATOR) - 1) + (DOCK_TAB_DETAIL_CAPACITY - 1) + 1;
        constexpr uint32_t CODE_BLOCK_MAXIMUM_LINES = 100000;          // lines a code_block keeps and draws: the rest is one muted "N more lines", counted and never copied, lexed or laid out
        constexpr uint32_t CODE_BLOCK_MAXIMUM_BYTES = 8 * 1024 * 1024; // and bytes: whole lines up to it, the rest as past the line bound - one line may be a whole fence
    } // namespace ui

    namespace text
    {
        constexpr uint32_t MAXIMUM_CONTEXTS = 4; // text contexts (faces, the glyph atlas) alive at once; one per device, shared by its windows
        constexpr uint32_t MAXIMUM_FACES = 128;  // faces per context (the built-in ones, the derived ones and the system's included); a glyph's atlas key holds the index in seven bits
        // Emoji sequences: the system's answers for a face's sequences - CoreText's, a CTLine each - kept
        // per context, and cleared whole when full or when the languages change: an answer is cheap to ask again, and an
        // editor scrolling a file of emoji, or a chat log, would otherwise grow the table without end.
        constexpr uint32_t MEASURE_STACK_GLYPHS = 64;          // code points `measure` shapes on the stack: a label, a digit or a tick is measured with nothing to refuse
        constexpr uint32_t SEQUENCE_CACHE_CAPACITY = 1024;     // sequences remembered at once
        constexpr uint32_t SEQUENCE_CODEPOINTS_MAXIMUM = 16;   // codepoints of a sequence matched at all: past it a cluster draws as its parts (the longest Unicode lists are ten)
        constexpr uint32_t LIGATURE_RECORDS_BUDGET = 1u << 18; // GSUB records one sequence's match may read - subtables, coverage steps, ligatures - before it is no match: a font's offsets may all name one record, so the counts' product is unbounded where each count is not. Noto Color Emoji's worst cluster reads about 30 500 (2 lookups x 16 places x 2 subtables x its largest set, 477): eight times that
        constexpr uint32_t ATLAS_EVICTION_FRAMES = 600;        // an atlas entry untouched for this many compact() calls is evicted when the atlas is under pressure

        // Editing. Behaviour, not look: how long typing keeps joining one undo
        // step is no more a theme's business than how long a double click takes.
        constexpr uint32_t MAXIMUM_CARETS = 1024;          // carets in one editor; add_caret_* refuse past it
        constexpr float64_t UNDO_COALESCE_INTERVAL = 0.7;  // seconds of continuous typing that join one transaction (editor_options_t::undo_coalesce_interval overrides)
        constexpr uint32_t UNDO_LIMIT = 8 * 1024 * 1024;   // bytes of undo text kept per editor; the oldest transactions are dropped past it
        constexpr uint32_t LINE_CACHE_ENTRIES = 256;       // laid-out lines a view's cache keeps: the visible ones plus a margin
        constexpr uint32_t MAXIMUM_SPANS_PER_LINE = 256;   // styled spans a highlighter may give one line
        constexpr uint32_t BUFFER_FEED_SCAN_LIMIT = 64;    // line feeds inside a piece searched linearly before the search bisects
        constexpr uint32_t HIGHLIGHT_BUDGET_LINES = 20000; // lines one highlighter_ensure may tokenise when the caller names no budget: a few milliseconds of the spec scanner, and the end of a million-line file within a second of frames
        constexpr uint32_t LANGUAGE_NAME_MAXIMUM = 64;     // bytes of a name `language_named` reads: a longer one is no language's, refused - never matched on a cut prefix
        constexpr uint32_t TOKENIZE_LINE_BYTES = 20000;    // bytes of a line the highlighter tokenises (VS Code's 20 000): past them a line is drawn plain and its exit state is its entry state; a document sets its own with set_code_token_bound
        constexpr uint32_t EDIT_JOURNAL_ENTRIES = 4096;    // edits a buffer remembers for the consumers that map their positions through them (a typing burst of a minute); a watermark older than what is kept is answered with "resynchronise"

        // What a file is: the bytes sniffed for a NUL - Zed's window, VS Code reads 512 - and
        // the lines read for the indentation, VS Code's bound.
        constexpr uint32_t TEXT_SNIFF_BYTES = 1024;
        // The spec scanner's forms: the string forms a language lists, a counted run's length, a nested
        // block comment's depth - each kept in a byte of the line's state - and how soon a short string must close.
        constexpr uint32_t SPEC_STRING_FORMS = 32;   // more are not read
        constexpr uint32_t SPEC_RUN_MAXIMUM = 255;   // a longer run opens nothing
        constexpr uint32_t SPEC_COMMENT_DEPTH = 255; // deeper is counted as this: the closes past it end the comment early
        constexpr uint32_t SPEC_SHORT_BYTES = 16;    // a STRING_SHORT string's bytes, its delimiters and escapes included
        // The largest changed block a diff refines to its words, a side: a larger one is one edit, marked whole, since a
        // block that size changed reads as rewritten and its words' diff tells less than it costs. Four times Zed's 8 lines
        // and 512 bytes, so a review's changed words show in a hunk of a screenful (a page of changes); the token diff is
        // bounded by a cost either way.
        constexpr uint32_t DIFF_WORD_LINES = 32;
        constexpr uint32_t DIFF_WORD_BYTES = 4096;
        constexpr uint32_t INDENTATION_GUESS_LINES = 10000;
        // The UTF-8 a UTF-16 save converts at a time: a piece of the buffer can be the whole file, and
        // the scratch it is written through is twice this plus 8, so it is bounded whatever the file.
        constexpr uint32_t ENCODE_SLICE_BYTES = 64 * 1024;
        // A language server's semantic tokens (semantic_decode, semantic_apply): the numbers one answer may hold, five
        // a token - 1.6 million tokens, the most a generated file of tens of megabytes is sent - and so the most a
        // client keeps of the last answer for a delta, 32 MB. The types a legend resolves: the standard 23 and a
        // server's own (rust-analyzer adds about forty).
        constexpr uint32_t SEMANTIC_TOKENS_NUMBERS = 1u << 23;
        constexpr uint32_t SEMANTIC_LEGEND_TYPES = 128;
        // Regular expressions (regex_compile): what a stranger's pattern may reach, each refused in words at the compile.
        // The bytes a pattern may hold (find's strip holds 255; an app's own pattern up to this), the program's
        // instructions once every counted repeat is written out - what a search's time and memory are a multiple of - a
        // counted repeat's count (RE2's), groups nested, and the groups a match reports, the whole match among them.
        constexpr uint32_t REGEX_PATTERN_BYTES = 4096;
        constexpr uint32_t REGEX_PROGRAM_INSTRUCTIONS = 10000;
        constexpr uint32_t REGEX_REPEAT_MAXIMUM = 1000;
        constexpr uint32_t REGEX_NESTING = 100;
        constexpr uint32_t REGEX_CAPTURES = 32;
        // The nodes one compile may visit writing its program out: what emits nothing is never visited, so each visit
        // emits or leads through a group to what does, and a program of REGEX_PROGRAM_INSTRUCTIONS takes a few hundred
        // times fewer. Past it, refused - the compile's time is bounded by this whatever the pattern.
        constexpr uint32_t REGEX_COMPILE_VISITS = 1u << 22;
        // ... and what a search may reach: a match's bytes - a thread begun further back than this dies, so `.*` over a
        // minified file never holds a match open for ever, and the most an app's walk in budgets reaches past a budget's
        // end - the bytes one match's replacement may expand to, and the literal every match begins with that a search
        // skips to at memchr's pace.
        constexpr uint32_t REGEX_MATCH_BYTES = 1u << 20;
        constexpr uint32_t REGEX_REPLACEMENT_BYTES = 64 * 1024;
        constexpr uint32_t REGEX_PREFIX_BYTES = 16;
        // A word query (word_query_parse, find in files' words mode), a stranger's: each refused in words at the parse.
        // Its terms - a held term is a bit, so a search's state is a mask - and a term's bytes, far past any word typed.
        constexpr uint32_t WORD_QUERY_TERMS = 16;
        constexpr uint32_t WORD_QUERY_TERM_BYTES = 256;
        static_assert(WORD_QUERY_TERMS <= 32, "a word search's held terms are a uint32_t's bits");
        static_assert(WORD_QUERY_TERM_BYTES <= UINT16_MAX, "a term's place in it is a uint16_t");
    } // namespace text

    namespace shaders
    {
        constexpr uint32_t MAXIMUM_FEATURES = 16;       // features per variant set
        constexpr uint32_t MAXIMUM_FEATURE_VALUES = 64; // values per feature ("0" .. "63")
        // The combinations one variant set holds: the product of its features' value counts, made in 64
        // bits - MAXIMUM_FEATURES of MAXIMUM_FEATURE_VALUES is 2^96, and in 32 bits six of 64 wrapped to 0. Past it
        // variant_count() answers 0 and compile_variants refuses as "more than 4096 variants". A set compiles every
        // program it holds at once, and 4,096 is already minutes of compiles.
        constexpr uint32_t MAXIMUM_VARIANTS = 4096;
        // **How deep a shader nests**: counted where each depth is made - as the parser descends, in the
        // height every node stores when it is finished (a statement's counts the expressions beneath it), and down a
        // chain of structs - and refused as "nested too deeply" at its place. Every walk of the tree is then this deep at
        // most: a compile at 256 uses about 722 KB of stack at the most (the sanitizers' build, about 2.8 KB a level;
        // the nesting group prints the exact number), within three quarters of THREAD_STACK_BYTES (1 MiB).
        // pyco base's own shaders nest 13 at the most.
        constexpr uint32_t MAXIMUM_NESTING_DEPTH = 256;
        constexpr uint32_t MAXIMUM_CONDITION_DEPTH = 32; // an #if's parentheses and unary operators, and ?:'s arms
        // Macros expanding macros, on one path: past it refused as "macros nested too deeply". A macro is
        // never expanded inside its own expansion (C's rule), so a macro naming itself ends by that, not by this.
        constexpr uint32_t MAXIMUM_MACRO_DEPTH = 32;
        // The macros one compile holds: the compile call's defines, the source's #defines and the
        // predefined target together; past it refused as "more than 4096 macros". They are kept sorted, so a lookup is
        // 13 compares at the most whatever names a file chooses. pyco base's own shaders define 2; a variant set's
        // features are MAXIMUM_FEATURES.
        constexpr uint32_t MAXIMUM_MACROS = 4096;
        // **How large a shader is**: every size its bytes make is counted where it is made, in 64 bits,
        // and refused there with a diagnostic - never narrowed, never left to an allocator's refusal.
        // - A shader's text: the source as given, the text the preprocessor makes of it, and the text every #if of the
        //   compile makes together, each at most this. Macros double a level, so 500 bytes asked 4 GiB before it. The
        //   tokens cost about 76 bytes a byte of text at their densest, about 80 MB at the bound. pyco base's largest
        //   shader, ui.psl, is 27,918 bytes.
        constexpr uint32_t MAXIMUM_SHADER_TEXT_BYTES = 1024 * 1024;
        // - The text a compile makes (the MSL or HLSL, and the C++ declarations of its uniform blocks). HLSL writes one
        //   zero a scalar for a zero initializer - about 196 KB for a type at MAXIMUM_TYPE_SCALARS - so it is the
        //   source's order plus a handful of large locals.
        constexpr uint32_t MAXIMUM_COMPILED_TEXT_BYTES = 4 * 1024 * 1024;
        // - The scalars of one type: a vector's rows, a matrix's rows times columns, a struct's members (an empty one
        //   counts 1), an array's count times its element's. Every 16-byte row of the pyco base layout - the largest of
        //   the layouts - holds a scalar, so no type's size in bytes reaches 32 bits' end. 16 times D3D's largest
        //   constant buffer.
        constexpr uint32_t MAXIMUM_TYPE_SCALARS = 65536;
        // - An identifier's bytes, refused where the lexer reads one: every spelling that takes a name -
        //   a type's, a message's, a symbol's, an owned HLSL name - is then bounded by construction. A struct's type is
        //   spelled whole wherever it is named, so a file of E erroring statements naming a struct of L bytes asks E x L:
        //   at most 255 bytes a spelling here, where a 512 KiB name asked some 44 GB of 87,000 lines. 255 is what every
        //   shading language's own tools keep to; a name a person writes is tens.
        constexpr uint32_t MAXIMUM_IDENTIFIER_BYTES = 255;
        static_assert(16ull * MAXIMUM_TYPE_SCALARS <= UINT32_MAX, "a type's size in bytes is a uint32_t in every layout");
        // - The messages one compile writes: every line's room in 64 bits, a line that would pass this
        //   counted and not kept, and the count said in a line of its own where the messages are handed out - before, the
        //   sum was made in 32 bits and wrapped at 4 GiB. 1 MiB, the text's own bound: some 20,000 lines, where a broken
        //   shader a person wrote says tens; a compile's file name rides every line, and 1 MiB of source makes very many.
        constexpr uint32_t MAXIMUM_SHADER_MESSAGES_BYTES = 1024 * 1024;
        // - The flattened member names one result's reflection holds, summed: a nested member's name is
        //   its path, every enclosing member's name and a dot, so the names grow as leaves x depth x a name - 65,536
        //   leaves 255 levels deep under 255-byte names asked some 4.3 GB of a result from a 1 MiB file. Summed in 64
        //   bits as each is made and refused past this in words, the result not handed out. 1 MiB is 16 bytes a leaf at
        //   MAXIMUM_TYPE_SCALARS; a block a person writes holds tens of names.
        constexpr uint32_t MAXIMUM_REFLECTION_NAME_BYTES = 1024 * 1024;
        static_assert(MAXIMUM_SHADER_TEXT_BYTES <= INT32_MAX && MAXIMUM_COMPILED_TEXT_BYTES <= INT32_MAX, "a line's or a name's length is an int in a message's %.*s");
        static_assert(2ull * MAXIMUM_SHADER_MESSAGES_BYTES + 256 <= INT32_MAX, "the messages kept and a line past them fit an int: a `%.*s` of them, and a count's line beside");
    } // namespace shaders

    namespace jobs
    {
        constexpr uint32_t MAXIMUM_CONTEXTS = 4;         // worker pools alive at once
        constexpr uint32_t MAXIMUM_WORKERS = 64;         // per context
        constexpr uint32_t QUEUE_CAPACITY = 4096;        // pending jobs per context; run() fails when full
        constexpr uint32_t MAIN_QUEUE_CAPACITY = 1024;   // pending run_on_main jobs per context
        constexpr uint32_t WAIT_SPIN_ITERATIONS = 64;    // pause-loop iterations in wait() before yielding, when there is nothing to help with
        constexpr uint32_t WAIT_SLEEP_MICROSECONDS = 50; // sleep after the spins, until the group empties or a job appears
    } // namespace jobs

    namespace process
    {
        constexpr uint32_t MAXIMUM_CONTEXTS = 4;           // process contexts alive at once, each with its thread
        constexpr uint32_t MAXIMUM_PROCESSES = 256;        // per context, running or exited and not yet released
        constexpr uint32_t MAXIMUM_ARGUMENTS = 4096;       // per spawn
        constexpr uint32_t OUTPUT_BUFFER_BYTES = 1u << 20; // per piped output stream, at most: held as it comes, never reserved
        constexpr uint32_t INPUT_QUEUE_BYTES = 64u << 20;  // per piped input, at most: written and not yet taken by the child
        constexpr uint32_t PIPE_CHUNK_BYTES = 64u << 10;   // one read from a pipe, and the chunk its bytes are held in
        constexpr float64_t STOP_GRACE_SECONDS = 5.0;      // stop's grace before the group is killed (VS Code's MaximumShutdownTime)
        constexpr uint16_t TERMINAL_COLUMNS = 80;          // a terminal's size when the spawn names none
        constexpr uint16_t TERMINAL_ROWS = 24;
    } // namespace process
} // namespace pyco
