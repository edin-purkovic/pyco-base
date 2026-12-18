#pragma once
// pyco_base/src/ui/internal.h - the ui core's private state, shared by the files under
// pyco_base/src/ui/: tree.cpp (contexts, builders, elements, frames, parts), state.cpp (the
// store), layout.cpp (the solver), style.cpp (paints, the scope fold, the named styles and the
// image registry), render.cpp (the recording API and the emission of the frame's buffer),
// render_software.cpp and render_gpu.cpp (the two renderers). Never public. What tests/core
// reads - the element record, the primitive record, the tree and buffer read-back - is in
// ../internal.h, next to the other testable ui maths.

#include "../internal.h"

namespace pyco
{
    namespace ui
    {
        // ---- builders -------------------------------------------------------------------

        enum class _open_kind_t : uint32_t // what opened an element, so a mismatched close is a diagnostic
        {
            box = 0,
            forced_state,
            control_size,
            root,
        };

        struct _open_t // one open container: the chain from the root to the innermost
        {
            uint32_t element;
            uint64_t seed;  // the id its children derive from: the element's own, or the nearest named ancestor's
            uint32_t scope; // the scope its children inherit
            _open_kind_t kind;
            uint32_t last_before; // `last` when this container was opened: what closing a *floating* root puts back, since a layer is not the element beside the next one
        };

        struct _id_set_t // open addressing from the ids declared so far to their elements: the duplicate check, end's while_declared sweep, anchor lookups
        {
            uint64_t *slots; // 0 = empty
            uint32_t *indices;
            uint32_t capacity;
            uint32_t count;
        };
        bool _id_set_has(const _id_set_t *set, uint64_t id);
        uint32_t _id_set_find(const _id_set_t *set, uint64_t id);                     // the element index, 0 when absent
        bool _id_set_init(_id_set_t *set, allocator_t *allocator, uint32_t expected); // tree.cpp; false when its room was refused: an empty set, which finds nothing
        enum class _id_insert_t : uint32_t
        {
            placed = 0,
            present, // already in the set: the index there stands
            refused, // its room refused when it would grow: the set as it was
        };
        _id_insert_t _id_set_insert(_id_set_t *set, allocator_t *allocator, uint64_t id, uint32_t index);
        bool _id_set_reserve(_id_set_t *set, allocator_t *allocator, uint32_t more); // room for `more` inserts that then never grow; false when refused, the set as it was

        struct _state_operation_t // a write (the value in the builder's arena) or a release (value null), applied at end
        {
            uint64_t id;
            uint32_t kind;
            void *value;
        };

        struct _operation_run_t // a spliced part's operations, applied after the frame's own, in splice order
        {
            const _state_operation_t *operations;
            uint32_t count;
        };

        struct _virtual_t // a virtual container's callback, by element
        {
            uint32_t element;
            virtual_t content;
            uint64_t seed;  // what the ids its callback declares derive from: the container's id
            uint32_t scope; // what they inherit: the container's derived scope
            bool declared;  // the callback ran this frame
        };

        // A box that asked to be called once the frame is solved (box_t::placed)
        // or placed by a function in the solve (box_t::anchor), by element: the seed
        // and the scope its children have, which the call is run in. Both are rebased with the
        // element when a part is spliced.
        struct _placed_t
        {
            uint32_t element;
            uint64_t seed;
            uint32_t scope;
        };

        struct _floating_t // a floating root's anchor and placement, by element
        {
            uint32_t element;
            uint64_t anchor_id;
            vector2_t anchor_point; // window points, when anchor_id is 0; with anchor_id and at_point, the anchor element's own points from its top-left
            placement_t placement;
            float32_t arrow;              // points; 0 = none
            bool at_point;                // floating_options_t::at_point: `anchor_point` is an anchor even at the window's origin, where a point otherwise reads as none and the root is centred
            bool inside_when_crowded;     // the core's drag image on the focus: where it fits on neither side of its anchor it stands inside the anchor's edge on the side asked for, and is never capped
            bool overlay;                 // begin_overlay's root: solved after every layer, so its anchor may be declared anywhere in the frame, and hidden whole where the element it names is not in the frame
            bool no_narrower_than_anchor; // floating_options_t's: the root's extent along its anchor's edge is at least the anchor's, in pixels
        };

        // What the solve made of a root's arrow, for the emission: the side the placement came
        // out on (which a flip may have turned round) and where along that edge the anchor's
        // middle fell - pixels, window space. Not the sheet's middle: the clamp that keeps a
        // layer on screen slides it along its edge, and an arrow at the sheet's middle would
        // then point at nothing.
        struct _arrow_result_t
        {
            uint32_t element;
            side_t side;
            float32_t center; // along the edge, window pixels
            float32_t size;   // pixels
        };

        struct _scroll_result_t // what the solve made of a scroll container, for the thumbs (emission) and the wheel: pixels, the container's own space
        {
            uint32_t element;
            float32_t content[2];  // the whole content extent
            float32_t viewport[2]; // the content box: what is visible
            float32_t offset[2];   // the clamped offset in effect
            // The same offset **in points and whole**: the store's own number while the clamp
            // left it alone and the corrected one where it did not (`_solve_t::offset_points`,
            // what a virtual callback is handed). What is added to - a wheel's distance - is
            // added to this and never to `offset / scale`: the pixels are a float32, whose step
            // past sixteen million is more than a point, so a point added to them is a point
            // the next solve narrows away, and a container far enough down stood still under a
            // swipe's last points.
            float64_t offset_points[2];
            // ... and the furthest it goes, in points: the solve's own limit over the scale - the
            // whole content less the viewport, the whole being the float64 extent for a virtual
            // container - for every axis that scrolls. Where the content ends
            // is asked of this beside `offset_points` and never of `content - viewport`: those
            // are float32 pixels too, and far enough down a container claimed a wheel it could
            // not move at its end, or stopped every write a point short of it.
            float64_t limit_points[2];
        };

        struct _item_record_t // one item() call: what it declared, read by the *next* frame's resolve
        {
            uint32_t element;
            uint64_t id;
            bool disabled;          // the scope's, at declaration: a disabled item is neither hit nor focusable
            item_options_t options; // the chord arrays copied into the builder's arena
        };

        struct _root_layer_t // one entry per builder root, parallel to `roots`
        {
            uint32_t element;      // the root
            uint64_t layer;        // the floating layer's id; 0 = the frame's own tree
            layer_kind_t kind;     //
            uint32_t layer_number; // draw and hit order: 0 the frame, then popups, menus and modals in open order, then tooltips, then overlays
            bool inspector;        // one of the inspector's own roots: always the topmost layers, drawn in BAND_INSPECTOR, and no modal dimmer under the picker
            bool drag_image;       // the core's drag image: over every layer an app can open, overlays included, and under the inspector
            bool inert;            // the layer is leaving: drawn, and hit-tested by nothing
        };

        struct _thumb_t // a scrollbar thumb as emission drew it: what the next frame's press is classified against
        {
            uint32_t track; // the track element
            rectangle_t rectangle;
        };

        struct _layer_operation_t // open / close / the live options, applied at end in submission order
        {
            uint64_t id;
            uint64_t parent; // the layer that was open where this one was opened
            floating_options_t options;
            bool close;   // close it and its children
            bool refresh; // begin_floating's options for a layer already open, not an open of its own
        };

        // ---- the render buffer, builder side ------------------------------------------------
        // Element-local commands (element_render) and the overlay buffer (overlay_render) are
        // recorded into the builder that declares the element, in pixels from the element's
        // top-left (the element's scale applied at recording), with their own clip and transform
        // stacks; end moves them into the frame's buffer at the element's solved position. A
        // spliced part's records come along with their indices rebased, like its elements.

        struct _local_t // one buffer: an element's, or the overlay
        {
            uint32_t element;     // 0 = the overlay buffer (window pixels, BAND_OVERLAY)
            uint32_t first, last; // its primitives: a chain through local_next, in recording order
            uint32_t count;
            uint32_t clip;      // the local clip in effect (index into local_clips; 0 = the element's own clip)
            uint32_t transform; // the local transform in effect (index into local_transforms; 0 = the element's space)
            float32_t scale;    // what its points are recorded at: the element's own scale, a zoom's included; the context's for the overlay
        };

        // **A mask to make**: what `add_path` and `add_icon` record into a buffer - its tiles are made at
        // emission, where the record's place, clip and transform are known, and only the tiles seen there. `width` and
        // `height` are the whole mask's, in pixels; its top-left is (`origin_x`, `origin_y`) in the buffer's pixels. The
        // source is a path - a view of the builder's own copy of its commands and points, made in the builder's arena -
        // or an icon, drawn by its set, index, pixel size, turn and mirror.
        struct _pending_mask_t
        {
            uint64_t key; // the whole mask's; a tile's is this and its place in the mask
            float32_t origin_x, origin_y;
            int64_t width, height;
            bool icon;
            shapes::path_t path; // a path's
            shapes::fill_rule_t rule;
            float32_t scale;
            shapes::figure_set_t set; // an icon's: the view, copied - an app's may stand on its stack; the data it views lives through the frame
            uint32_t index;
            rotation_t turn;
            bool mirror;
        };

        // **A decoration to make**: a wavy or a dotted run, recorded into a buffer whole. Its points or
        // squares are made at emission for the stretch of the line the frame shows, on the line's own grid from
        // `line_box.x`, so a scroll never moves the phase. `line_box`, `top` and `thickness` are the buffer's pixels;
        // `opacity` and `scale` the sink's it was recorded into.
        struct _pending_decoration_t
        {
            text_decoration_t kind; // squiggle or dotted
            paint_t paint;
            rectangle_t line_box;
            float32_t top;       // the underline's top
            float32_t thickness; // whole pixels, at least 1
            float32_t opacity;
            float32_t scale;
        };

        struct _local_transform_t
        {
            _transform_t transform; // composed with the ones pushed before it: local pixels -> the element's space
            uint32_t previous;      // what pop restores
        };

        struct _context_t;
        struct _share_t;

        // ---- when the context next needs a frame -------------------------
        // A context can be left alone: what a frame leaves is **when the next one is needed with
        // no input**, and why. Everything that asks goes through one record of this shape - a
        // call of the app's or a component's on the builder it was made on (`ui::request_frame`),
        // a clock of the core's, and the three terms of the settle, which `end` asks for itself.
        // The nearest time wins and every term that asked is kept, so that "why was this frame
        // asked for" has an answer: the inspector shows it, and the suite's instruments read it.
        constexpr uint32_t FRAME_ASKED_INPUT = 1u << 0;     // the resolve did something: the queue was not empty, it made an edge by itself, or its own state moved
        constexpr uint32_t FRAME_ASKED_LANDED = 1u << 1;    // what landed at `end` changed something: the focus, a layer, a pick-up or a cancel, the store
        constexpr uint32_t FRAME_ASKED_SOLVED = 1u << 2;    // what the next resolve reads of this frame is not what the last one read of the frame before
        constexpr uint32_t FRAME_ASKED_CLOCK = 1u << 3;     // a clock of the core's that is running: motion, a layer, an eased scroll, a repeat, an edge, a dwell
        constexpr uint32_t FRAME_ASKED_REQUEST = 1u << 4;   // ui::request_frame: an app's or a component's own
        constexpr uint32_t FRAME_ASKED_INSPECTOR = 1u << 5; // the inspector's one frame after a frame anything else asked for
        constexpr uint32_t FRAME_ASKED_REFUSED = 1u << 6;   // a frame abandoned on a refused room: the next one asks again, never a rest on the last

        struct _frame_request_t
        {
            bool asked;        // nothing asked where false, and the rest is then nothing
            float64_t by;      // the nearest time asked for, on the context's own clock (`ui::time`'s) - never infinite: a time of no end is nothing asked
            uint32_t terms;    // FRAME_ASKED_*: everything that asked, the nearest or not
            const char *asker; // who asked the nearest - a literal ("animate", "request_frame", "the solved tree"), or a store kind's own ("the store: ui.tree"), which lives as long as the context
            source_t source;   // ... and from where, where it was a call that says: {} for the core's own
        };
        struct _builder_t;
        // The nearer of the two wins, and every term is kept (tree.cpp). Three doors onto one
        // record: the record itself; a builder's, from declaration on any thread a builder may
        // be used on - `seconds` from the frame's time; and the context's own, from the steps of
        // `begin` and from `end`, on the main thread.
        void _frame_ask(_frame_request_t *request, float64_t by, uint32_t terms, const char *asker, source_t source);
        void _frame_ask(_builder_t *builder, float32_t seconds, uint32_t term, const char *asker, source_t source = {});
        void _frame_ask(_context_t *state, float32_t seconds, uint32_t term, const char *asker);
        // **At a time**: a clock whose change is a time of the frame clock asks
        // for that very time, the one its own judgement compares with - never a difference narrowed
        // on the way, which is a hair early or a hair late. The builder's door and the context's.
        void _frame_ask_at(_builder_t *builder, float64_t time, uint32_t term, const char *asker, source_t source = {});
        void _frame_ask_at(_context_t *state, float64_t time, uint32_t term, const char *asker);
        // What the last frame that ended left - the answer `next_frame` is read from, whole: for
        // the inspector's line and for the suite's instruments, which ask which terms asked.
        // Null for an invalid context; nothing asked while a frame is open. `less_solved` is the
        // same answer with the settle's third term left out of it - the nearest of everything
        // else that asked, the inspector's one frame more not among it: what the suite's
        // on-demand run follows where it asks that a clock which moves the solve brings its own
        // frames, the solve's moving being a second road to every one of them.
        const _frame_request_t *_frame_asked(context_t context, bool less_solved = false);

        // The store's key: a state kind's entry for one id - the store's map's, and a builder's map of the copies it
        // handed out this frame.
        struct _state_key_t
        {
            uint64_t id;
            uint32_t kind;
            uint32_t _reserved;
        };
        inline uint64_t hash_key(_state_key_t key) { return hash_combine(key.id, key.kind); }
        inline bool key_equals(_state_key_t first, _state_key_t second) { return first.id == second.id && first.kind == second.kind; }

        struct _builder_t
        {
            _context_t *state;
            builder_t self;
            bool part;  // begun by begin_subtree (false: the frame's)
            bool ended; // end_subtree ran: spliceable
            // **A refusal met while it was built**: the ui's own - a text's glyphs or lines, the measure's list -
            // counted here, and the text context's count as it stood when the builder was begun, so a frame that met one
            // writes no solved geometry back into lasting state (`_frame_refused`). A part folds the text context's into
            // its own at end_subtree; the splice adds a part's to its frame's.
            uint32_t refused;
            uint32_t text_refusals;
            uint32_t frame;      // the frame it is for
            uint32_t arena_slot; // part: index into the context's arena pool
            float32_t scale;     // the context's, copied at begin: what an element's scale is made from (times its zoom)
            // **The clock the builder was begun under**: the frame's time and
            // its delta, and the motion's scale, copied with the scale above where the builder
            // takes its frame's number - under the context's mutex, where `begin` writes them. A
            // part is built on any thread, and one begun between two frames may be built while
            // the main thread runs the next `begin`: read off the context there, each of these
            // was a read against that `begin`'s write. So whatever asks *through* a builder -
            // the motion's steps, `ui::delta`, `ui::time` - reads these, and a part begun between
            // two frames is built with the clock as the last frame left it.
            float64_t time;
            float32_t delta;
            float32_t motion_scale;  // a part's: the frame's own builder reads the context's, which `set_motion_scale` changes at once
            bool window_focused;     // the frame's: whether the context's window had the keyboard as `begin` found it (true without a window) - `ui::window_focused`
            float64_t focused_since; // ... and the frame time a `begin` first found it so
            vector2_t size;          // the frame's root in points, copied with the scale - `ui::frame_size`
            // **A frame reads one theme from `begin` to `end`, its parts with it**:
            // the frame's builder points at the context's, which nothing writes while the
            // frame is open; a part points at a copy in its own arena, taken under the context's
            // mutex at `begin_subtree` - the request the next `begin` will apply, for a part begun
            // between two frames, else the theme in force. `ui::theme`, the motion's defaults and
            // a text leaf's paint read this.
            const theme_t *theme;
            theme_t own_theme; // a part's copy, read only when its room in the part's arena was refused - the part is abandoned then
            // A part begun before its frame's input was resolved - between two frames, or inside
            // `begin` ahead of the resolve: what the resolve answered is the last frame's, and is
            // being written while it would be read. The doors that read it - an item's results,
            // `interaction`, `element_result` - answer nothing for it and say so once.
            bool ahead;
            bool ahead_said;
            // The box whose `placed` call is running (frame, inside `end`), 0 = none: every
            // declaring door refuses while it is set (_declaring), and `element_result` answers
            // this frame's solve. `placing_said`: the refusal was said in this frame.
            // `placing_anchor`: the call is an anchored box's function (box_t::anchor), inside the
            // solve - `element_result` answers only what of the box's root is placed.
            uint32_t placing;
            bool placing_said;
            bool placing_anchor;
            // **An abandoned frame**: a room the frame's own building was refused latches it (`_abandon`), and
            // it counts as a refusal. From then nothing is declared - every element door answers nothing, an item its
            // resolved input - and `end` keeps the last whole frame's tree and buffer, applies the store's operations and
            // sweeps nothing. What would have been opened is kept as a shadow chain of seeds, so an id - and a state
            // written under it - is what it would have been: `abandoned_seeds` the containers opened since the latch, to
            // ABANDONED_DEPTH, and `abandoned_depth` counts them, past it too; with none, the real chain's top is the seed
            // (a close past the shadow pops it), and `abandoned_base` only a builder's with no root - the root's own. A part latches quietly and keeps what was
            // refused in `abandoned_what`: its splice says it, once for the frame.
            bool abandoned;
            const char *abandoned_what;
            uint64_t abandoned_base;
            uint32_t abandoned_depth;
            uint64_t abandoned_seeds[ABANDONED_DEPTH];
            arena_t *arena;                    // the frame's arena, or the pooled part arena
            allocator_t allocator;             // arena_allocator(arena): what the lists below grow through
            list_t<_element_t> elements;       // [0] unused, so that 0 means none
            list_t<box_t> boxes;               // [0] unused; _element_t::box indexes it (0 = an element without a box: a root, a scope element)
            list_t<scope_t> scopes;            // [0] = the base scope
            list_t<_open_t> open;              // the open chain, the root first
            list_t<uint32_t> roots;            // the builder's root, then every floating root, in declaration order
            list_t<uint32_t> root_walks;       // frame, after _derive_walks: where each root's tree begins in the preorder (one entry per root, plus the end)
            list_t<_virtual_t> virtuals;       // virtual containers, in declaration order
            list_t<_placed_t> placed;          // boxes that asked to be called once the frame is solved, in declaration order
            list_t<_placed_t> anchors;         // absolute boxes placed by a function in the solve (box_t::anchor), in declaration order
            list_t<_floating_t> floatings;     // floating roots' anchors, in declaration order
            list_t<_arrow_result_t> arrows;    // frame, written by the solve: the roots that draw a pointer at their anchor
            list_t<_scroll_result_t> scrolls;  // frame, written by the solve
            list_t<_text_leaf_t> texts;        // [0] unused; _element_t::text indexes it
            list_t<_item_record_t> items;      // [0] unused; _element_t::item indexes it
            list_t<_root_layer_t> root_layers; // one per root, in declaration order
            list_t<_thumb_t> thumbs;           // frame: filled at emission, read by the next frame's track presses
            list_t<_layer_operation_t> layer_operations;
            list_t<uint64_t> floating_asked;       // begin_floating's ids that named no layer yet: what an open landing at end was answered by
            list_t<uint64_t> layer_stack;          // the floating layers open around the current element: what open() records as a parent
            list_t<_state_operation_t> operations; // writes and releases in submission order
            // **This builder's copy of each (id, kind) written**: a second write of the pair in the frame is
            // handed the same copy - the first's value continued, never a fresh copy of the store's entry beside it, so
            // what one copy made or freed the other never makes or frees again. A release ends the pair's copy. A
            // part is its own builder and keeps its own.
            map_t<_state_key_t, void *> written;
            list_t<_operation_run_t> part_operations; // frame: the spliced parts' runs
            list_t<diagnostic_t> diagnostics;
            _id_set_t ids;
            uint32_t last;          // element_t last
            uint64_t mount_id;      // part: the root's id
            uint64_t focus_request; // focus(): applied at end, the last write of the frame winning
            bool focus_requested;
            bool focus_request_ring;        // and whether it shows the ring: focus_reason_t::keyboard does, pointer does not
            uint64_t focus_default_request; // focus_default(): applied only when nothing asked outright and nothing holds the keyboard
            bool focus_default_requested;
            uint64_t pick_up_request; // drag_pick_up(): carried out at end, after the focus requests; the first of the frame stands
            bool pick_up_requested;
            bool cancel_requested; // drag_cancel(): at end it remembers the session in flight then, which the next resolve ends
            // What was asked of the frame after this builder's, through it: `ui::request_frame`
            // and the core's motion called on it. A part's is folded into the frame's at
            // `splice`, the nearer winning, and goes with a part that is never spliced. **Its
            // `by` is seconds from this builder's own frame and not a time** - a builder reads no
            // clock, being used on any thread and for a frame that may not have begun: it is
            // turned into a time where it is folded into the context's, at `end`.
            _frame_request_t request;
            // ... and what it asked **at a time** (`request_frame_at`): a time of
            // the frame clock, kept as it was handed and folded as it is - the time of a change,
            // which a builder's own frame and the frame a part is spliced into share one clock for.
            _frame_request_t request_at;
            uint32_t *preorder; // frame, after _derive_walks
            uint32_t *reverse;
            uint32_t walk_count;
            // the render buffer, builder side (render.cpp)
            list_t<_local_t> locals;                         // [0] unused; _element_t::render_local indexes it
            uint32_t overlay_local;                          // the overlay buffer's index in locals, 0 until asked for
            list_t<_primitive_t> local_primitives;           // [0] unused
            list_t<uint32_t> local_next;                     // parallel to local_primitives: the chain
            list_t<_clip_t> local_clips;                     // [0] unused; parent and transform are local indices
            list_t<_local_transform_t> local_transforms;     // [0] unused
            list_t<_image_slot_t> images;                    // the textures image records point at, one slot per distinct texture or surface
            list_t<_gradient_entry_t> local_gradients;       // [0] an empty header: the runs local records carry, mapped into `gradients` at emission
            list_t<_pending_mask_t> local_masks;             // [0] unused: a mask_pending record's source, its header[3] the index
            list_t<_pending_decoration_t> local_decorations; // [0] unused: a decoration_pending record's source, likewise
            uint32_t local_gradient_last;                    // the header of the last run appended to it, which the next equal run reuses
            // the frame's finished buffer (render.cpp, at end)
            list_t<_primitive_t> primitives;
            list_t<_clip_t> clips;               // [0] = none
            list_t<_transform_t> transforms;     // [0] = the identity
            list_t<_gradient_entry_t> gradients; // [0] an empty header
            uint32_t gradient_last;              // as local_gradient_last, for this table
        };

        // ---- frames ---------------------------------------------------------------------

        struct _frame_t // one of the two alternating frames: what end leaves behind for the next frame to read
        {
            arena_t arena;
            uint32_t number;
            bool ended;   // holds a finished frame's data
            bool refused; // it met a refusal (`_frame_refused` at its end): what was solved in it derives no lasting state
            const _element_t *elements;
            uint32_t element_count;
            const uint32_t *preorder;
            const uint32_t *reverse;
            uint32_t walk_count;
            const scope_t *scopes;
            uint32_t scope_count;
            const diagnostic_t *diagnostics;
            uint32_t diagnostic_count;
            const _primitive_t *primitives; // the render buffer
            uint32_t primitive_count;
            const _clip_t *clips;
            uint32_t clip_count;
            const _transform_t *transforms;
            uint32_t transform_count;
            const _gradient_entry_t *gradients; // the gradient table: a run's header, then its stops
            uint32_t gradient_count;
            const _image_slot_t *images;
            uint32_t image_count;
            const _text_leaf_t *texts; // the text leaves ([0] unused)
            uint32_t text_count;
            const _item_record_t *items; // the interactive elements ([0] unused): what the next frame's resolve reads
            uint32_t item_count;
            const _root_layer_t *root_layers;
            uint32_t root_layer_count;
            const _thumb_t *thumbs;
            uint32_t thumb_count;
            const _scroll_result_t *scrolls; // what the solve made of each scroll container: the wheel's targets
            uint32_t scroll_count;
            const box_t *boxes; // the box records ([0] unused): what the focus scopes and the wheel read
            uint32_t box_count;
            const uint32_t *root_walks; // where each root's tree begins in the preorder, plus the end
            _id_set_t ids;              // the ids declared in it: what element_result and the anchor rules look up
            uint32_t layer_count;       // the frame's tree plus its floating roots
            uint32_t width, height;     // the frame's pixels
            float32_t scale;
            uint32_t held_arenas[2 * MAXIMUM_SUBTREES_PER_FRAME]; // the part arenas spliced into it, returned when the next frame ends
            uint32_t held_count;
            // The payload drag this frame's declarations were made in view of - the session its
            // snapshot saw (drag.cpp) - or 0 when they saw none. A target that takes a drag only
            // for what is in it has declared a verdict about *that* drag, so the resolve that
            // reads this frame honours its targets for one drag only: this one, or - when it is 0 -
            // the first that begins (input.cpp, `_resolve_t::drag_answered`).
            uint64_t drag_seen;
            // What the next resolve reads of this frame, folded as it ended (tree.cpp,
            // `_solved_fold`): the settle's third term is this against the frame before's.
            uint64_t solved;
        };

        // ---- the store ------------------------------------------------------------------

        // ---- motion (motion.cpp) ---------------------------------------------------------
        // One animated scalar. `touched` is the frame animate() or spring() last ran for this id:
        // the sweep at end drops every entry that was not, so an animation nobody reads is not
        // running and an id never asked about again costs nothing without being released. It is
        // the value's own field rather than the store entry's stamp, because _store_sweep stamps
        // any entry whose id was declared and would hide an untouched one.
        struct _motion_t
        {
            float32_t start;    // where this leg began: what an eased value interpolates from
            float32_t value;    // where it is now
            float32_t velocity; // spring only
            float32_t target;
            float32_t elapsed; // seconds into this leg
            uint32_t touched;
            bool settled;
        };
        // A control's state weights, one entry per control that is mid-ramp or has been.
        struct _state_motion_t
        {
            float32_t weight[CONTROL_STATE_COUNT]; // linear presence per state; the easing is applied at blend time
            uint32_t touched;
            uint32_t asked; // the state the last call asked for, by its index: a ramp begins where one that had arrived is asked for another
            bool settled;   // ... and whether that call answered that it had arrived
        };
        // An element easing into the place the solve gives it. The position is
        // kept in the nearest scroll container's content space, so scrolling is invisible to it
        // and reordering is not - and in the nearest zoom root's own points, from its snapped
        // origin, so a zoom that moves moves nothing inside it.
        struct _placement_t
        {
            float32_t drawn[2];  // where it is being drawn: what the offset is measured from
            float32_t start[2];  // where this leg began
            float32_t target[2]; // where the solve puts it
            float32_t elapsed;
            uint32_t touched;
            // **The space the three places are numbers of**: the nearest zoom
            // root's identity - 0 for none, where they are pixels - and that space's pixels per
            // unit when they were taken. Where this frame's space is another, what crosses is the
            // element's offset from its own target, never a place.
            uint64_t space;
            float32_t space_scale;
        };
        // Called by the placement pass, before an element's children are placed, so the whole
        // subtree follows its parent with no work of its own. Answers the offset to apply, in
        // pixels. `space`, `origin` and `space_scale` are the space the place is remembered in:
        // the nearest zoom root's identity across frames, its snapped origin less the scroll above
        // it and its scale - 0, {0, 0} and 1 outside every zoom, where the place is the pixels as
        // they were.
        void _placement_offset(_context_t *owner, uint64_t id, const motion_t &motion, const float32_t position[2], const float32_t scrolled[2], uint64_t space,
                               const float32_t origin[2], float32_t space_scale, float32_t offset[2]);

        void _layers_advance(_context_t *owner);         // begin: every layer's entrance and exit weight
        void _scroll_advance(_context_t *owner);         // begin: every container scroll_to is easing
        easing_t _theme_easing(const _context_t *owner); // the preset's curve, else out_cubic
        void _motion_sweep(_context_t *owner);           // end: every entry nothing read this frame
        void _motion_init(_context_t *owner);
        void _motion_free(_context_t *owner);
        // A revealed height clips by being revealed: what is uncovered is bounded by the element,
        // and a box that said `visible` would simply draw its whole content and reveal nothing.
        // One answer for the two places that ask - the solve's clip chain and the emission - so
        // the two cannot disagree about which elements cut their children.
        inline overflow_t _box_overflow(const box_t *box)
        {
            return box->overflow == overflow_t::visible && box->height.kind == extent_kind_t::revealed ? overflow_t::clip : box->overflow;
        }

        // An entry **belongs to a context**: the one whose frame last declared its
        // id, or the one that made it where none has yet - and, for a `frame` kind, the one that
        // last wrote it, its pointer being into that context's frame. A context sweeps its own
        // entries and no other's, so in a share group an entry is swept by the window that shows
        // it; in a context in no group it is every entry, as it always was.
        struct _state_entry_t
        {
            void *data; // in one of the kind's slabs; stable while the entry lives
            uint32_t kind;
            uint32_t frame;      // a `frame` kind's: the frame of its owner that wrote it, its word being to the frame after that one
            uint32_t owner;      // the context_id of the context it belongs to
            bool declared;       // a context of the group has declared its id at least once: an entry dropped with this false is an orphan (state_orphan_id)
            bool marked;         // its owner did not declare it at its last end, in a group: kept until every other member has ended a frame, any of them declaring it taking it over
            bool lapses;         // a scroll offset whose element asked to be forgotten with it (box_t::scroll_while_declared), as the declaring element said at its last end: it goes as a while_declared entry does
            uint64_t marked_at;  // ... the group's end count when it was marked (_share_t::ends)
            uint32_t taken_from; // the context it was taken from by a declaration, 0 = none: a context that declares again what was taken from it in the same round declares what another window declares too
            uint64_t taken_at;   // ... the group's end count when it was taken
        };
        void _store_drop(_context_t *owner, _state_key_t key); // state.cpp: release, give back the slab slot, remove
        // A context going hands what it owns to the group's oldest member that stays (state.cpp):
        // what it held for its own frame is dropped, and the rest is that member's, marked - so
        // a panel on its way between the two keeps its state, and what was the going window's
        // own goes a round later unless something declares it.
        void _store_hand_over(_context_t *from, _context_t *to);

        struct _state_kind_t
        {
            const char *name;
            uint32_t size;
            uint32_t alignment;
            state_lifetime_t lifetime;
            uint32_t stride; // size rounded up to hold a free-list link and to the alignment
            uint32_t entries_per_slab;
            list_t<void *> slabs;    // freed at destroy
            void *free_list;         // intrusive: a free entry's first word is the next
            uint32_t count;          // live entries (the inspector)
            state_release_t release; // called on an entry the store drops; null when the value owns nothing
            void *user_data;
            // Who asked, when an entry of the kind asked for the next frame: the store's words
            // with the kind's name, made once at registration and given back at destroy, so the
            // inspector's "why this frame" and a run that names what keeps a context awake can
            // say which component it was.
            char *asker_write; // "the store: <name>": made, written with other bytes, or released
            char *asker_sweep; // "the store's sweep: <name>": dropped with its element
        };

        void _store_init(_share_t *share);
        void _store_free(_share_t *share); // every entry's hook run once, then the slabs and the kinds
        void _store_apply(_context_t *state, const _state_operation_t *operations, uint32_t count);
        void *_store_value(_context_t *state, uint64_t id, state_kind_t kind, bool create);   // the live entry, for the input resolve at begin (declaration goes through write_state); null when absent and not created, which makes it this context's
        void _store_sweep(_context_t *state, _builder_t *builder, const _id_set_t *declared); // the entries whose id was declared this frame are this context's; of its own, the while_declared ones it did not declare go - in a group a round later - and one no context ever declared is said

        // ---- styles and images (style.cpp) ------------------------------------------------

        // Which of a fill's sub-fields a record said in its own words, after the fill it said
        // them about: what a sprite fill keeps when it is resolved again, and all that
        // styles_save writes of a fill a record named.
        constexpr uint32_t _FILL_SAID_TINT = 1u << 0;
        constexpr uint32_t _FILL_SAID_EDGES = 1u << 1;
        constexpr uint32_t _FILL_SAID_CENTER = 1u << 2;
        constexpr uint32_t _FILL_SAID_SCALE = 1u << 3;
        constexpr uint32_t _FILL_SAID_ROTATE = 1u << 4;
        constexpr uint32_t _FILL_SAID_SAMPLING = 1u << 5;
        constexpr uint32_t _FILL_SAID_DENSITY = 1u << 6;
        constexpr uint32_t _FILL_SAID_TEXEL = 1u << 7;

        // What a fill was made from, per state, which a paint cannot carry. **A sprite fill is
        // derived** from three things: the sheet registered under the name, the sprite in it and
        // the words the record said - the scale being the emission's, which a paint says as its
        // density. The paint in the style is only the result, so it is
        // resolved again from all three whenever one of the first two changes
        // (_styles_resolve_sprites) - and `said` is what keeps the third apart from the sheet's
        // numbers, which the paint alone cannot. An **image** fill is the record's whole, its
        // region and slices said in the fill itself and its density its registration's, and is
        // never resolved. Set by styles_load alone; set_style from code clears it.
        struct _fill_origin_t
        {
            const char *name; // "sheet/sprite", or the name a record gave a registered image; in the context's allocator
            bool sprite;      // `name` is a sprite: derived, and resolved again
            uint32_t said;    // _FILL_SAID_*
        };

        // **A paint a `token` names stays bound to the theme's color**, as a
        // sprite fill stays bound to its sheet: the paint in the style is only the result, worked
        // out again against the new tokens whenever the theme changes (_styles_resolve_tokens).
        // `key` is _theme_color_key's answer, 0 for a paint bound to nothing. Set by styles_load
        // alone; set_style from code clears it.
        struct _token_binding_t
        {
            uint32_t key;
            float32_t opacity; // multiplies the token's alpha, 0 to 1
        };
        constexpr uint32_t _TOKEN_FILL = 0; // the paints a token may name, in a binding's row
        constexpr uint32_t _TOKEN_BORDER = 1;
        constexpr uint32_t _TOKEN_TEXT = 2;
        constexpr uint32_t _TOKEN_PAINTS = 3;

        struct _named_style_t
        {
            const char *name; // in the context's allocator
            named_style_t style;
            // What `styles_save` needs and a paint cannot carry: where a fill came from, per state,
            // the name a face was registered under, and the theme color a paint is bound to. Empty
            // for a style set from code, which is why saving one falls back to the registered image
            // and can refuse.
            _fill_origin_t fill[CONTROL_STATE_COUNT];
            const char *face_source[CONTROL_STATE_COUNT];
            _token_binding_t tokens[CONTROL_STATE_COUNT][_TOKEN_PAINTS];
        };

        struct _face_entry_t // register_face's table: a name a style file refers to a face by
        {
            const char *name;
            pyco::text::face_t face;
        };

        enum class _gradient_origin_t : uint32_t // who registered a named gradient, which is what decides the file it is saved back to
        {
            code = 0, // register_gradient: the app's, written by no file
            theme,    // a `gradient` record theme_load(context, path) read
            styles,   // ...and one styles_load read
        };

        struct _gradient_slot_t // register_gradient's pool: a slot never moves, so a paint may point at `value`
        {
            const char *name; // null: a free slot
            gradient_t value;
            _gradient_origin_t origin;
        };

        struct _image_entry_t
        {
            const char *name;
            _image_slot_t image;
            const sheet_t *sheet; // register_sheet's: what turns "sheet/sprite" into a region and its insets. Null for a plain register_image
        };

        void _styles_init(_share_t *share);
        void _styles_free(_share_t *share);
        // register_gradient's pool, with the origin a file's loader records - which is what decides the
        // file each named gradient is written back to - and the name a paint's run pointer has,
        // which is how a paint that came from a named gradient is saved as its name. A **batch** is
        // one operation: the names that are new are counted against the free slots, the pool and
        // every new name's copy are allocated, and only then is a slot written - so a batch that is
        // refused leaves the pool as it was, and one that is accepted cannot fail half way, which
        // is what lets a theme file's load be all or nothing. `where` begins the error;
        // `registered`, when given, receives each name's slot. A name twice in one batch is one
        // slot, the later run standing.
        struct _named_gradient_t
        {
            const char *name;
            const gradient_t *value;
        };
        bool _register_gradients(_context_t *state, const _named_gradient_t *gradients, uint32_t count, _gradient_origin_t origin, const char *where, const gradient_t **registered = nullptr);
        const gradient_t *_register_gradient(_context_t *state, const char *name, const gradient_t &gradient, _gradient_origin_t origin); // a batch of one
        // A geometry with its points resolved: zero, both, is the kind's default placement. What
        // the renderer lays a run by and what two layings are blended between.
        gradient_geometry_t _gradient_laid(const gradient_geometry_t &geometry);
        const char *_gradient_name(_context_t *state, const gradient_t *gradient); // null for a run that is not in the pool
        // The table's own entry, found or made - register_sheet (sheet.cpp) registers an image and
        // a sheet under one name, so it goes through the same door register_image does.
        _image_entry_t *_image_entry(_context_t *state, const char *name, const char *function);
        const char *_copy_name(_context_t *state, const char *name); // into the context's allocator; freed with the table
        // The named-style table's own doors, for the `.pdoc` serialisation in styles.cpp: the entry
        // found or made, the sources replaced with it, and the two name lookups a file needs.
        _named_style_t *_style_entry(_context_t *state, const char *name);
        void _style_clear_sources(_share_t *share, _named_style_t *entry);
        void _set_style(_context_t *state, const char *name, const named_style_t &style);                                                     // set_style's record alone, its sources cleared: styles_load resolves its fills once, after every record
        void _style_set_source(_context_t *state, _named_style_t *entry, uint32_t state_index, const _fill_origin_t &fill, const char *face); // copies both names
        pyco::text::face_t _face_by_name(_context_t *state, const char *name);
        const char *_face_name(_context_t *state, pyco::text::face_t face); // null when the face was never registered
        const _image_entry_t *_image_by_name(_context_t *state, const char *name);
        // Every sprite fill of the named-style records resolved again from what it is derived from
        // - or, given a sheet's name, every fill from that sheet: what makes registering a sheet
        // again change the skin without reading the file again. Called by styles_load and
        // register_sheet. The records are the group's and a sprite fill holds no scale, so what
        // they hold is what every member draws, each at its own scale.
        void _styles_resolve_sprites(_context_t *state, const char *sheet_name);
        // Every paint bound to a token worked out again against `theme`, the group's new tokens: what
        // set_theme does in both its forms, and so theme_load into a context.
        void _styles_resolve_tokens(_context_t *state, const theme_t &theme);
        // The colors of the base `theme` record, by the key a theme file gives them (theme.cpp): what
        // a style file's `token <name>` names. A key is the field table's index plus one, 0 for a
        // name that is no color of the base record.
        uint32_t _theme_color_key(string_t name);
        const char *_theme_color_key_name(uint32_t key);
        color_t _theme_color(const theme_t &theme, uint32_t key);
        // One sprite fill made from the sheet registered under its name, with the words its record
        // said laid over it (styles.cpp); `fill` holds those words on the way in.
        void _sprite_fill(_context_t *state, const _fill_origin_t &origin, paint_t *fill);
        paint_t _sprite_paint_named(_context_t *state, const char *qualified_name); // "sheet/sprite" through the registered sheets (sheet.cpp)
        // The density a picture registered under a name has: its sheet's, 1 for a plain image.
        float32_t _registered_density(const _image_entry_t &entry);

        // ---- the renderers ----------------------------------------------------------------

        // **What a draw run binds, said once** for the GPU renderer that draws runs and the inspector that counts them:
        // a record's coverage page (glyph, mask), color page (color glyph) or image (image), and whether a record joins
        // a run - it does where each texture it needs is the run's or the run has none yet.
        constexpr uint32_t NO_TEXTURE = 0xffffffffu;
        struct _run_textures_t
        {
            uint32_t page, color_page, image; // NO_TEXTURE: none
        };
        _run_textures_t _primitive_textures(const _primitive_t &primitive);
        bool _textures_join(const _run_textures_t &run, const _run_textures_t &record);
        void _textures_merge(_run_textures_t *run, const _run_textures_t &record); // the run takes what the joining record needs

#if !defined(PYCO_NO_GRAPHICS)
        struct _draw_run_t // one draw: consecutive records sharing their textures, inside one record chunk
        {
            uint32_t chunk;
            uint32_t first; // within the chunk
            uint32_t count;
            _run_textures_t textures; // what it binds: a coverage page, a color page, an image (NO_TEXTURE: none)
            uint32_t band;
            uint32_t primitive; // the frame's index of the run's first record, for primitive_limit
        };

        struct _atlas_mirror_t // the ui context's copy of one atlas page
        {
            graphics::texture_t texture;
            uint64_t version; // the page version the texture holds
            uint32_t size;
        };

        struct _chunk_t // the frame's records, RECORD_INDEX_CAPACITY at most per storage buffer, so first_instance stays addressable
        {
            graphics::buffer_t buffer;
            uint32_t capacity; // records the buffer holds: a power of two, written with the records it carries and cycled
        };

        struct _meet_t // where rectangles meet: empty when right < left or bottom < top
        {
            float32_t left, top, right, bottom;
        };

        struct _clip_weight_t // one clip's facts, worked out once a frame so a record's weighing against it is a few compares
        {
            bool valid;   // its transform and parent in the frame's tables (the parent pushed before it), its numbers finite, its sizes not negative
            bool square;  // no radii: its rounded-box distance inside is the rectangle's
            bool aligned; // valid, square, the identity, whole numbers no larger than 2^22: its factor is exactly 1 at every centre inside
            float32_t left, top, right, bottom;
            float32_t magnitude; // the largest of its bounds and its inverse's offset: what the slack grows with
            // the chain from it to the root, summed up from its parent's
            uint32_t depth;            // its clips, MAXIMUM_CLIP_CHAIN + 1 for any deeper
            bool chain_plain;          // every clip of it valid, square and under the identity
            _meet_t meet;              // where all their rectangles meet
            _meet_t aligned_meet;      // ... the aligned clips' (everything when none is)
            _meet_t other_meet;        // ... the others' (everything when none is)
            float32_t chain_magnitude; // the largest magnitude of its clips
        };

        struct _gpu_t
        {
            bool ready;
            graphics::shader_t shader;
            graphics::pipeline_t pipeline;       // no depth test: every pass shape it meets, graphics builds
            graphics::pipeline_t depth_pipeline; // depth tested, never written: a pass with a depth target
            graphics::sampler_t linear_sampler;  // clamp
            graphics::sampler_t nearest_sampler;
            graphics::texture_t white;        // 1 x 1, bound where a run needs no texture
            graphics::texture_t checkerboard; // 2 x 2, checkerboard_paint's
            list_t<_chunk_t> chunks;
            graphics::buffer_t clip_buffer;
            uint32_t clip_capacity;
            graphics::buffer_t transform_buffer;
            uint32_t transform_capacity;
            graphics::buffer_t gradient_buffer;
            uint32_t gradient_capacity;
            list_t<_atlas_mirror_t> mirrors;
            list_t<_atlas_mirror_t> color_mirrors; // the color pages', rgba8, premultiplied
            list_t<_draw_run_t> runs;              // the frame upload prepared
            uint32_t uploaded_frame;               // its number; draw refuses another frame's
            list_t<uint8_t> verdicts;              // the weighing's, one a record of the uploaded frame: GPU_VERDICT_*
            list_t<_primitive_t> staged;           // the records upload stages - the kept ones - the verdicts' bits in their header[1] (GPU_RECORD_*)
            list_t<uint32_t> staged_index;         // each staged record's index in the frame: what primitive_limit counts by
            list_t<_clip_weight_t> clip_weights;   // the frame's clips, weighed once a frame
            list_t<float32_t> transform_stretch;   // each transform's smallest stretch, worked out once a count (-1: not yet)
            uint32_t counted_frame;                // the frame whose pixels were last counted, when frame_statistics_t asked
            uint64_t counted_shaded;
            uint64_t counted_clipped;
            uint64_t uploaded_bytes; // what the last upload handed graphics::update: records, tables, atlas pages
        };

        // ---- the weighing ------------------------------------------------------------------------------------
        // One pass of `upload` over the frame's records before they are staged. A record's **cover** is the quad ui.psl's
        // vertex stage emits for it, and its one duty is that outside it the record's color is zero. The weighing counts
        // what the covers ask of the gpu (frame_statistics_t's shaded_pixels, clipped_pixels, culled) and gives each
        // record its verdict, kept parallel to the frame's records; the frame's own records are never written.
        //
        // A **pixel-exact** draw is one into a single-sample pass under the default projection with the viewport over the
        // whole target: one unit one pixel, a fragment shaded at a pixel's centre. ui.psl reads it from `settings.y`, and a
        // verdict changes what is drawn only under one; any other draw is drawn as it always was.
        //
        // **Tight**: the record's transform is the identity and its rectangle whole numbers no larger than 2^22,
        // its width and height not negative, and it is a glyph, a mask, a color glyph, an image, or a rect whose shadow's
        // color has no alpha. Under a pixel-exact draw it shows only at pixel centres strictly inside its rectangle, so its
        // cover is its rectangle.
        constexpr uint8_t GPU_VERDICT_TIGHT = 1u << 0;
        // **Dropped**, right for every draw: for some clip of the record's chain all four corners of its wide
        // cover lie beyond one side of the clip's rectangle by 0.5 + CLIP_SLACK or more, so its factor is 0 on all of it -
        // and outside the wide cover, where a multisample pass may shade, every kind's own color is 0. Not staged.
        constexpr uint8_t GPU_VERDICT_DROPPED = 1u << 1;
        // **Contained**: for every clip of the chain (the MAXIMUM_CLIP_CHAIN the shader walks), either the record
        // is tight, the clip aligned and the record's rectangle inside the clip's (by pixels), or every corner of its wide
        // cover is at a rounded-box distance of -(0.5 + CLIP_SLACK) or less in the clip's space (by distance). Under a
        // pixel-exact draw every clip's factor is then exactly 1 wherever it shows, and the chain is not walked.
        constexpr uint8_t GPU_VERDICT_CONTAINED = 1u << 2;
        constexpr float32_t CLIP_SLACK = 1.0f / 16.0f; // room for the cpu's floats and the gpu's to differ
        constexpr float32_t QUAD_COVER_TURN = 0.05f;   // ui.psl's: a quad's corner turning less than this keeps today's cover

        // The verdicts' bits in a staged record's header[1], above its clip's index - the staged copy's only, never the
        // frame's. ui.psl's twins: GPU_RECORD_TIGHT, CLIP_INDEX_MASK. A frame of 2^30 clips or more gets no bits.
        constexpr uint32_t GPU_RECORD_TIGHT = 1u << 30;
        constexpr uint32_t GPU_RECORD_CONTAINED = 1u << 31;
        constexpr uint32_t GPU_RECORD_CLIP_MASK = (1u << 30) - 1;
        struct _weighing_t
        {
            float64_t shaded_pixels; // summed in float64, rounded once into the statistics
            float64_t clipped_pixels;
            uint32_t culled;
        };
        // Whether a record is tight (above).
        bool _gpu_tight(const _primitive_t &primitive);
        // The cover twin of ui.psl's vertex_main: the record's quad, its corners in the frame's pixels in the order of the
        // stage's `unit` - (0, 0), (1, 0), (1, 1), (0, 1). Under a pixel-exact draw a tight record's is its rectangle and a
        // quad record's its own shape pushed out; otherwise, and for every other record, the wide cover. The
        // vertex stage and this are edited together.
        void _gpu_cover(const _frame_t *frame, const _primitive_t &primitive, bool pixel_exact, bool tight, vector2_t corners[4]);
        // ui.psl's rounded_box, the twin the weighing and the runner's judge measure a clip with: the signed distance to
        // the rectangle's edge, negative inside, the corner's radius the smaller of its own and the half sizes, never
        // floored at 0 (the software renderer's `_rounded_box_distance` is not this: it clamps a radius to 0 and above).
        float32_t _gpu_rounded_box(vector2_t point, const float32_t rectangle[4], const float32_t radii[4]);
        // The area of a convex quad (corners in order) inside the rectangle 0..width x 0..height, in float64.
        float64_t _gpu_cover_area(const vector2_t corners[4], float32_t width, float32_t height);
        // The weighing of `frame` into gpu->verdicts, gpu->staged, gpu->staged_index and `weighing->culled`. False, said,
        // when a room was refused: the frame is not uploaded.
        bool _gpu_weigh(_gpu_t *gpu, const _frame_t *frame, _weighing_t *weighing);
        // **The pixels counted when asked, never in upload**: the weighed frame's
        // covers summed into `weighing->shaded_pixels` and `clipped_pixels` from gpu->verdicts. False when the verdicts are
        // not the frame's or a room was refused.
        bool _gpu_count(_gpu_t *gpu, const _frame_t *frame, _weighing_t *weighing);
        // frame_statistics_t's two counts for `frame`, worked out once a frame and kept: 0 and false unless it is the frame
        // the context last uploaded.
        bool _gpu_counted_pixels(_context_t *state, const _frame_t *frame, uint64_t *shaded, uint64_t *clipped);

        bool _gpu_init(_context_t *state); // the shader, the samplers, the white texture; false + error when the device refuses
        void _gpu_free(_context_t *state);
#endif

        struct _software_t
        {
            shapes::surface_t surface;                     // the frame's pixels
            application::_window_surface_t window_surface; // what presents them; `window` null without one
            bool screenshot_requested;
            char screenshot_path[filesystem::MAXIMUM_PATH];
            bool size_refused_said; // a present refused its size: said once a spell, cleared by a size drawn
        };
        bool _software_init(_context_t *state); // the window's presenter, when there is a window
        void _software_free(_context_t *state);
        // The checkerboard's texels, CHECKERBOARD_DARK and CHECKERBOARD_LIGHT as RGBA8, row-major:
        // dark, light / light, dark - a dark cell at the top-left, where the color picker's own
        // checkerboard always had one. One array, so the texture and the surface cannot differ.
        void _checkerboard_texels(uint8_t out[16]);
        bool _checkerboard_init(_context_t *state); // the surface, on every backend
        void _checkerboard_free(_context_t *state);
        // The scale the next frame will be solved at - requested, else the window's, else the last
        // frame's - which a paint made in points outside a frame has to be made at (tree.cpp).
        float32_t _context_scale(const _context_t *state);
        // How many paths the software rasteriser fills a frame's quads with: a run of quads that
        // share their paint, clip, transform and band is one stroke and one path. Counted with the
        // rasteriser's own rule, so a case about merging cannot drift from what is drawn.
        uint32_t _quad_runs(const _primitive_t *primitives, uint32_t count);

        // ---- interaction (input.cpp, focus.cpp, layers.cpp) --------------------------------

        struct _queued_event_t // one input event waiting for the next begin; `text` is an offset into the context's pool, since the application's copy dies at the next poll
        {
            application::event_t event;
            uint32_t text_offset;
            // A record of a drag from another application (`application::_drop_record_t`), queued
            // as the event of its kind - drop_begin, drop_position, drop_complete - with what the
            // public event does not say: which OS drag, whether x, y are a position at all, and
            // whether a complete is a drop.
            uint64_t drop;
            bool placed;
            bool dropped;
            // A record of where the group's held drag is (`application::_drag_place_record_t`),
            // queued as no public event: 0 none, else 1 + its kind. x, y are the
            // event's, in this window's points.
            uint32_t place_kind;
            uint64_t place_session;
            bool place_inside;
            bool place_other;
            // **Where it stands among the group's input**: the iteration and its
            // index in `application::events()` - the one ordered list every member's queue is
            // taken from - or, queued by a case, the group's own count. What the hand and asleep
            // are ordered by, so that the last word is the last event and not the last member the
            // app happened to begin.
            uint64_t stamp;
        };

        // The payload drag this context began (drag.cpp), for as long as application's
        // session is in flight. **Data**, so a window whose ui did not begin the drag can draw it
        // from here, and nothing in it points into a frame.
        struct _drag_scroll_t // the edge scroll on one axis: the edge a drag is resting at, whether it has rested there long enough to be armed, and how long it has been held there since
        {
            uint64_t container; // the container whose edge it is; 0 = none
            int32_t side;       // -1 towards the start, +1 towards the end
            float32_t waited;   // seconds rested within DRAG_SCROLL_TOLERANCE of that edge while it is not armed: DRAG_SCROLL_DELAY of them arm it
            bool armed;         // it scrolls, and the band steers; it is this container's until it lets go
            float32_t held;     // seconds within the tolerance since it was armed: what raises the edge's rate
            bool at_edge;       // armed, and within the tolerance when the frame began: the seconds held are counted from the frame after the one it is first there in
        };

        // **The payload drag in flight is the group's**: one session for the
        // windows of one application, which the one pointer carries between them - the record of
        // what it is (`_share_t::drag`, `_group_drag_t`) beside each member's view of where it is
        // in its own window (`_drag_t`). A context in no group has a group of its own, and the
        // record is what it always kept.
        struct _group_drag_t
        {
            uint64_t session; // the serial its begin answered; 0 = none. Its claim is that the session in flight is this one (_drag_owned, _drag_flying)
            uint32_t member;  // the member that began it (`_context_t::member`): the one whose gesture holds it, whose item is its source, and whose resolve tells that source
            uint64_t source;  // the item the drag started on - drop_t::source in the member that began it, and what never takes its own drag
            // **Held or carried** is the session's own to say and is not kept
            // here: application's session says it from its begin (`application::_drag_carried`).
            // Held, the active gesture holds it: it began when that gesture's press crossed the
            // threshold and it ends with that gesture, whatever ends it. Carried, nothing holds
            // it: it was picked up and is put down, and a gesture may run beside it that is none
            // of its - so everything that used to read "this context owns a session" as "the
            // active gesture carries it" asks first (`_drag_held`, `_drag_carried`).
            bool put_back;      // the source's own (drag_source_t::put_back), at the begin: the walk asks it of a source that may declare otherwise by then
            bool start_pending; // carried, and `drag_started` is still owed to its source: said in the first resolve after the pick-up
            // **From another application**: begun by a member from what
            // `application` holds of the OS's drag over its window (`_drop_session`), and so held
            // by neither a gesture nor carried - by the OS, for its whole length. Its place is the
            // position the OS reports; it has no source, no image and no key ends it. It is the
            // member's alone: the OS's drag is over one window, and the others know nothing of it.
            bool external;
            uint64_t drop; // ... of which OS drag
            // Input was lost while it was carried - the window is in the background, or its queue
            // filled - and nothing has arrived since: its clocks stand. Lost input does not end a
            // carried drag, nothing holding it, but the dwell and the edge scroll run on time
            // alone, and left running they open a tab and scroll a list under a thing nobody is
            // looking at.
            bool asleep;
            uint64_t asleep_stamp; // ... since the input stamped this was lost: input stamped later, in any window of the group, wakes it
            drag_image_t image;    // the source's, at the begin
            size_t label_size;     // the image's label, copied into the group's allocator: what its free takes
            uint32_t button;       // held: the gesture's button (a POINTER_BUTTON_*), what its source is told with at the end; 0 carried
            // **Let go over another window**: held, and its button came up with
            // the place in another window of the group - so no gesture holds it any more
            // (`_drag_held`), and the drop is that window's to decide, now or, where its
            // declarations have not seen the drag yet, published there for a frame first.
            bool released;
            // Carried, and put down in another window where nothing took it: its source is told
            // `drag_refused` by the resolve of the member that began it, the drag going on.
            bool refused;
        };

        // **What became of the group's drag, for its source**: decided by the
        // member the place was in - a drop, a put-down, a cancel - and written by that member's
        // resolve into a slot of the member that began it (`_interaction_t::outcome`), which tells
        // its source the first time its own resolve runs after the decision: no member walks or
        // tells another's frame. One slot a member is enough: the tell is the first thing that
        // member's resolve does, and a drag it begins is begun after it - at a threshold in that
        // resolve, or by a pick-up at that frame's `end` - so a second outcome of its own can only
        // be decided once the first is told, however many frames the app leaves it out of.
        struct _drag_outcome_t
        {
            uint64_t session;   // 0 = nothing to tell
            uint64_t source;    // the item that began it
            uint32_t operation; // what it was taken with, 0 nothing
            bool released;      // let go or put down - not cancelled
            uint32_t button;    // a held drag's button
            bool start_pending; // carried, and its `drag_started` not said yet: said with the end
        };

        // A member's view of the drag in flight: where it is in this window, what that lights.
        struct _drag_t
        {
            // **Which drag it is a view of**: the group's record's session as
            // this member's resolve last began, or as this member began one. A drag stopped in
            // another window's resolve, with the next begun there before this one resolved again,
            // leaves a view of the first, which is nothing to the second: it is let go at the top
            // of the resolve as a stop lets it go (`_drag_view_follow`).
            uint64_t session;
            // **A frame has shown it** (`drag_payload_t::began`): the session the snapshot last
            // showed in flight, so the first frame that sees a drag can say so. Kept here and not
            // read off `_frame_t::drag_seen`, which says which drag a frame's declarations
            // *answer*: a pick-up stamps the frame that asked, and that frame's snapshot was taken
            // before the drag existed.
            uint64_t shown;
            // A drop from another application taken and waiting for a frame declared in view of
            // it - its content came with the drop, or what was read ahead was not what was
            // dropped, or the whole drag came inside one frame's events - so that a target that
            // decides by content has said its verdict: **published**, in flight and over nothing,
            // at the place it was dropped.
            bool drop_pending;
            vector2_t drop_point; // pixels
            bool drop_placed;     // ... if the OS ever said where it was
            // **The window that holds a drag that crosses windows**, told by
            // `application` as it translates the holding window's pointer: the place is not in
            // this window (`away`) - it may be over this window's rectangle with another window of
            // the group, or of another application, in front - and is in another window of the
            // group (`elsewhere`), whose resolve decides a release there. Nothing is written for a
            // drag that crosses nothing, and both stay false.
            bool away;
            bool elsewhere;
            // **Every other window lends its pointer to the drag** while `application`'s records say
            // where the place is in it - a held button keeps the real pointer's events the holding
            // window's, so nothing of its own says where the pointer is meanwhile - and is given its
            // own back when the place leaves it or the drag stops flying here: what its own events
            // last said, which is what the OS will go on from. An event of its own ends the loan.
            bool pointer_lent;
            vector2_t own_pointer; // pixels
            bool own_inside;
            // What the last resolve made of it, for `end` and for this frame's emission. All of
            // it is about the drag **in flight**, never one that ended in that resolve.
            // **Where it is**: at the pointer - always, for a held one - or, carried with the
            // keyboard or a pad last moving the cursor, on the focused element. Two questions of
            // what was one flag: is the place **in this window**, which the walk, the dwell, the
            // highlight and the image ask, and is it **at the pointer**, which the edge scroll
            // asks - a thing on the cursor must not scroll whatever the pointer is left resting in.
            bool inside;              // the place is in this window: the pointer is, or something has the focus
            bool on_focus;            // ... and it is the focused element, not the pointer
            uint64_t place;           // that element; 0 at the pointer
            uint64_t over;            // the item that takes it there, 0 = none: what the highlight is drawn on
            uint32_t over_operation;  // ... and what a release now would do: the image's badge
            uint64_t hover;           // the drag_hover item it is held over, 0 = none
            float64_t hover_since;    // ... since when
            _drag_scroll_t scroll[2]; // per axis, each with its own clock
            bool image_drawn;         // the image was declared last frame ...
            vector2_t image_at;       // ... for the pointer here, in pixels: which side of it the sheet came out on is read against this
            uint64_t image_on;        // ... or anchored to this element, on the focus: 0 at the pointer
        };

        // The drag the last resolve ended, kept for **the frame that reports its end** and no
        // longer: application hands its bytes over instead of freeing them, so a drop's `data`
        // points into them, drag_payload / drag_data / drag_offers answer about it for that one
        // frame more - an element that exists only while something is dragged is still declared
        // in the frame its drop is reported - and nothing was copied to make that true. Only the
        // drag the frame's results are about leaves any (`_resolve_t::drag_answered`); they are
        // given back at the top of the next resolve, and at destroy.
        //
        // **In a group it has a reader a member**: every member showed the drag
        // in flight, and each shows it ended once - the member that decided it reporting the drop,
        // the member that began it its end - so the group keeps it until each has resolved past the
        // frame that showed it (`_share_t::endings`). A drag from another application was one
        // member's alone and has that one reader. Whether a member's frames saw it in flight
        // before - `drag_payload_t::began` - is asked of that member's view as it is shown.
        struct _drag_ended_t
        {
            application::_drag_remains_t remains; // block null = none; `remains.session` is which drag
            uint64_t source;                      // the item it was dragged from ...
            uint32_t member;                      // ... in this member, the one that began it: 0 in every other
            uint32_t count;                       // what its image said: how many things
            bool carried;                         // ... and whether it was carried: asked of the session before it ended
            bool external;                        // ... and whether it came from another application
            bool released;                        // ... and whether it was let go or put down, not cancelled
            uint32_t readers;                     // the members still to show it and resolve past it, a bit a context (`_context_t::context_id` - 1)
        };

        // **Who a swipe belongs to**. A swipe and its glide are one
        // gesture with one number (`application::event_t::wheel_gesture`), and they go where the
        // swipe's first wheel went, as a pinch does: routed afresh at every frame, a glide under a
        // pointer that has moved on scrolls whatever it now lies over, and one that reaches a
        // list's end walks out into the page around it. No end is ever told - SDL drops the
        // lift and the glide's end, both travelling nowhere - so what ends it is the next swipe,
        // a wheel that is none, a press, lost input and its target going.
        enum class _wheel_latch_state_t : uint32_t
        {
            none = 0, // no swipe: every frame's wheel is routed where the pointer is
            looking,  // a swipe nothing has taken yet: routed afresh until something does
            held,     // ... taken: the rest of it goes to `target`, and nowhere else
            stopped,  // ... ended by a press, lost input or its target gone: the rest of it is nobody's
        };
        struct _wheel_latch_t
        {
            uint64_t gesture; // the swipe it is about; 0 = none
            _wheel_latch_state_t state;
            uint64_t target; // what took it: a scroll container, or an item that takes the wheel
            bool item;       // ... an item, handed the wheel; else the container scrolled (one element can be both: a virtual item)
            bool zoom;       // ... an item, under a modifier it asks for: the fingers zoom, and the glide goes nowhere
        };
        // **The axis a swipe keeps to**, decided once its own travel reaches
        // `WHEEL_AXIS_LOCK_TRAVEL` and kept for the swipe and its glide. Before that, and for a
        // wheel with no swipe to belong to, each event keeps to its own larger axis.
        enum class _wheel_axis_t : uint32_t
        {
            undecided = 0,
            free, // begun along neither axis: both, for the whole swipe
            x,
            y,
        };
        struct _wheel_lock_t
        {
            uint64_t gesture; // the swipe it is about; 0 = none
            vector2_t travel; // its distance so far, in the wheel's own signs, until it is decided
            _wheel_axis_t axis;
        };
        // One event's distance as a container that does not pan freely takes it, and the lock
        // stepped by it: pure, so the threshold is asked as arithmetic. `gesture` is the event's.
        vector2_t _wheel_lock_step(_wheel_lock_t *lock, uint64_t gesture, vector2_t points);

        struct _interaction_t // what persists between frames; everything else is per frame, in the frame arena
        {
            uint64_t hot;    // the element under the pointer, as the last begin resolved it
            uint64_t active; // the item a button is held on
            uint32_t active_button;
            uint64_t track_id;                // the scroll container whose thumb is being dragged; 0 = none
            uint32_t track_axis;              // which of its two
            float32_t track_grab;             // where inside the thumb the press landed, pixels from its start
            uint64_t focused;                 //
            uint64_t reported_focus;          // the focus the last frame's results were computed against: what focus_gained and focus_lost are measured from, since a request lands after them
            bool show_focus;                  // focus arrived by keyboard: the ring shows
            _drag_scroll_t gesture_scroll[2]; // a bare gesture's edge scroll, per axis, for an item that asks (item_options_t::edge_scroll): the gesture's, cleared with it - a payload's is its session's
            uint64_t drag_id;                 // the id a drag's deltas are reported on (item_options_t::drag_target re-keys them)
            uint64_t drag_source;             // the item the drag actually started on
            bool drag_pending;                // pressed, under the threshold: still a click
            bool dragging;                    //
            bool relative;                    // the pointer is hidden and the deltas are relative
            vector2_t relative_restore;       // where to put it back, window points
            vector2_t drag_total;             // pixels the pointer has travelled since the press
            float64_t repeat_time;            // when the held press repeats next
            vector2_t last_click_position;
            float64_t last_click_time;
            uint64_t last_click_id;
            uint32_t last_click_count;   // presses in the run so far: what item_t::click_count reports
            uint64_t text_input_id;      // the item an OS text input session is open on; 0 = none
            rectangle_t text_input_area; // the area last given to the OS, pixels
            vector2_t pointer;           // the last position the context knows about, pixels
            uint32_t modifiers;          // the modifier keys as the last event that carried them had them: what a gesture reads its sensitivity from
            bool pointer_inside;
            uint64_t pinch_id;                               // the item a pinch gesture belongs to, picked at its begin and kept until its end; 0 = none wanted it
            bool pinching;                                   // ... and whether one is in flight, which no frame boundary ends
            _wheel_latch_t wheel_latch;                      // who the swipe in flight belongs to
            _wheel_lock_t wheel_lock;                        // ... and the axis it keeps to
            bool over_track;                                 // the pointer is on a scrollbar track: the core's own drawing, so the cursor is the core's answer and not the hot item's
            bool wants_mouse, wants_keyboard, wants_gamepad; // wants_gamepad: a pad press or a held direction did something this frame
            application::cursor_t cursor;                    // what this frame asked for through set_cursor
            bool cursor_requested;                           // ... and whether it asked at all: the arrow is a request like any other, and 0 cannot say "nothing asked" for it
            application::cursor_t resolved_cursor;           // and what that came to once the hot item was consulted: what cursor() answers
            application::cursor_t last_cursor;               // what was last handed to the OS: the core sets one only when its own answer changes, so an app's cursor is not stomped every frame
            bool cursor_set;                                 //
            float64_t hot_since;                             // when the current hot element became hot
            input_source_t last_input;                       // the device the most recent input came from: what last_input() answers
            // The pad's held direction and its repeat, which is one state whichever source
            // produced it: the d-pad's button edges and the left stick's threshold crossings both
            // arrive as "this direction is down now". `none` = nothing held. Forgotten with the
            // stick's latch only when input is lost (_input_lost), never at a mouse release.
            application::key_t pad_direction;
            float64_t pad_repeat_time;
            int32_t stick[2]; // the left stick's latched direction per axis: -1, 0 or +1, with hysteresis
            // One bit per key_t scancode, set at key_down and cleared at key_up: what
            // `key_held` answers. Held state and not an edge, which is what a gesture gated on
            // a key needs and what no chord can say. Forgotten when input is lost (_input_lost),
            // whose key_up may be going elsewhere, and never by a button coming up: a Space held
            // across two pans is held for the second.
            uint64_t held_keys[4];   // key_t runs to 231 (right_super)
            _drag_t drag;            // this window's view of the payload drag in flight, the group's (`_share_t::drag`)
            uint64_t ended_shown;    // the group's ended drag (`_share_t::endings`) this member's snapshot last showed: those up to it are released at its next resolve
            uint64_t held_session;   // the payload session the pointer's gesture holds, from its threshold until the gesture is over: what a told end lets go silently
            _drag_outcome_t outcome; // what became of a drag this member began, decided in another member's resolve: told to its source at this member's next
            // The drag from another application that is over this window now, by its identity; 0 =
            // none. Kept beside the session because there may be no session of it: where nothing
            // is known of what it carries until it is dropped, and where a drag of this context's
            // own was in flight when it came. The pointer is the OS's for its length either way.
            uint64_t os_drag;
            // **The hand**: what the person last pointed with - false, the
            // pointer; true, the cursor a key or the pad moves. A latch the interaction keeps
            // **always**, drag or no drag, written in the event walk in order: the pointer by a
            // mouse move and by any button's press; the focus by what moves the cursor (Tab, a
            // menu's arrows, spatial navigation, a pad's direction) and by Enter, Space or south
            // arriving at the focused item - as its activation, its chord or, while something is
            // carried, the put-down. Never by typing, and never by `last_input`, which a modifier
            // and the wheel move. A carried drag is where this says. **The group's**:
            // `_share_t::hand_on_focus`, written through `_hand` with the input's stamp.
        };

        struct _layer_state_t // one open floating layer
        {
            uint64_t id;
            uint64_t parent;        // the layer it was opened from; 0 = top level
            uint64_t focus_restore; // what had focus when it opened, given back when it closes
            floating_options_t options;
            uint32_t order;     // open order: what the layers are stacked by
            bool declared;      // begin_floating ran for it in the frame that just ended
            bool answered;      // begin_floating has asked for its id: in any frame since it opened, or in the frame its open landed in, before it was open - a layer that closes without this was named by an open nothing answers
            bool took_focus;    //
            bool pending_focus; // a modal: its first tab stop takes focus once it has been declared
            // Leaving: dismissed, and drawn on its way out. Everything else
            // about it changed at the moment of the dismissal rather than at the end of the fade -
            // is_open answers false, it is hit-tested by nothing, it blocks nothing, it is not the
            // innermost layer and its focus has already gone back. **A leaving layer is a
            // picture**, and the one thing it still does is draw.
            bool leaving;
            float32_t weight; // 0..1: 1 shown, falling while leaving, rising while entering
            bool began;       // dismissed by the resolve of the `begin` now running while it was shown whole: its exit begins in this frame and takes nothing of it (_layers_advance puts this down)
        };

        struct _resolved_t // the frame's interaction results, in the frame arena; read by declaration on any thread
        {
            item_t *items;   // one per interactive element of the previous frame, in that order
            uint32_t count;  //
            _id_set_t by_id; // id -> its index + 1
            const char *typed;
            const char *editing; // the IME's preedit this frame, for the focused item
            int32_t editing_start, editing_length;
            // The payload drag as the resolve left it - taken **after** its events - which is the
            // one this frame's results are about: in flight, or ended in this resolve and kept for
            // this frame (`_drag_ended_t`). What drag_payload, drag_data and drag_offers answer
            // from, on any thread.
            const drag_payload_t *drag;                          // null when this context has none to show
            const application::clipboard_flavor_t *drag_flavors; // the session's own or its remains', in the source's order
            uint32_t drag_flavor_count;
            uint64_t dropped_on; // the item a drop was reported to in this resolve, 0 for none: what `end` checks was declared (drop_target_gone)
        };

        // ---- the inspector --------------------------------------------------
        // The inspector is a component the core declares for itself in end(), after the app's
        // tree and before the solve, so an app turns it on and does nothing else. It reads the
        // previous frame - the last one that was solved - and declares two or three roots of
        // its own: the highlight (an overlay kind, never hit), the picker while pick mode is
        // on (a modal kind, so the press reaches nothing beneath it) and the panel. All three
        // are marked `inspector` and take the topmost layer numbers in declaration order.

        struct _timing_t // one frame's phases, microseconds; the ring the Timing pane draws
        {
            uint32_t number;       // the frame it measures
            float64_t input;       // begin's resolve
            float64_t declaration; // the app's, from begin's return to end's entry
            float64_t inspector;   // the inspector's own declaration, which end does after it
            float64_t measure;     // the text measure pass, inside the solve
            float64_t layout;      // the rest of the solve
            float64_t emit;
            float64_t upload;
            float64_t draw;
            uint32_t elements;
            uint32_t primitives;
            uint32_t texts;          // text leaves measured
            uint32_t parallel_texts; // of them, measured on the jobs workers
            uint32_t culled;         // upload's weighing: frame_statistics_t's; its two pixel counts are worked out when asked
        };

        enum class _key_fate_t : uint32_t // who took a chord, for the Input pane
        {
            unconsumed = 0,
            item,
            core, // Tab moved focus, Escape closed a layer, an arrow walked a menu
        };

        struct _key_log_t // one chord the previous frame routed, for the Input pane
        {
            application::key_t key;
            uint32_t modifiers;
            uint64_t id; // the item that took it; 0 unless `fate` is `item`
            bool repeat;
            _key_fate_t fate;
        };

        enum class _pane_t : uint32_t
        {
            tree = 0,
            element,
            state,
            render,
            input,
            timing,
            warnings,
            count,
        };

        struct _inspector_t
        {
            bool shown;
            bool show_own; // include the inspector's own elements in its views
            bool picking;  // the next press on the frame selects instead of activating
            bool no_shortcut;
            chord_t shortcut;
            _pane_t pane;
            // The selection outlives the frame it was made in, and an element index does not:
            // the tree is rebuilt every frame. It is kept as the id of the nearest ancestor
            // with one (0 = the frame's root) plus the child ordinals from there down, which
            // is stable for an anonymous element too - and an anonymous element is what a
            // pick usually lands on, since only a named box has an id.
            bool has_selection;
            uint64_t selection_anchor;
            uint32_t selection_path[INSPECTOR_PATH_DEPTH];
            uint32_t selection_depth;
            uint32_t selected_element; // the selection resolved against the frame the panes are reading; 0 = gone
            uint32_t pick_element;     // while pick mode is on: the element under the pointer, worked out by the resolve at begin
            uint32_t primitive_limit;  // the step slider: 0 = the whole buffer
            float32_t step_grab;       // the track's fraction where the drag started: a slider must not stop tracking when the pointer leaves it
            char filter[INSPECTOR_FILTER_CAPACITY];
            uint32_t filter_length;
            _timing_t timings[INSPECTOR_TIMING_FRAMES];
            uint32_t timing_count; // frames recorded, capped at the ring
            _timing_t open;        // the frame being measured
            float64_t phase_start; // when the phase now running began
            _key_log_t keys[INSPECTOR_KEY_LOG];
            uint32_t key_count;
        };

        void _inspector_init(_context_t *state, const description_t &description);
        void _inspector_declare(_builder_t *builder);                                       // end(): the inspector's roots, after the app's tree
        uint32_t _inspector_layers(const _frame_t *frame);                                  // how many of the frame's roots are the inspector's: what the pick's hit test leaves out
        bool _inspector_contains(const _frame_t *frame, vector2_t point);                   // the point is inside the inspector's panel
        void _inspector_select(_context_t *state, const _frame_t *frame, uint32_t element); // the selection, kept as an anchor id plus child ordinals so it survives the next frame
        void _inspector_pick(_context_t *state, const _frame_t *frame, uint32_t element);   // pick mode's answer: select it and show the Element pane
        void _inspector_log_key(_context_t *state, application::key_t key, uint32_t modifiers, bool repeat, uint64_t id, _key_fate_t fate);
        void _inspector_keys_clear(_context_t *state);
        bool _inspector_shortcut(_context_t *state, application::key_t key, uint32_t modifiers); // the chord that toggles it; true when it was the chord
        void _inspector_phase(_context_t *state, float64_t *field);                              // stops the phase now running and charges it to `field`; null starts one without charging
        void _inspector_frame(_context_t *state, const _builder_t *builder);                     // end(): the frame's counts, and the record into the ring
        uint32_t _inspector_primitive_limit(const _context_t *state, const _frame_t *frame);     // the step slider's as an index into the frame's buffer, 0 = no limit
        void _inspector_measure(_context_t *state, bool upload, float64_t started);              // upload / draw happen after end: they are charged to the record the frame already left in the ring
        void _inspector_texts(_context_t *state, uint32_t measured, uint32_t on_workers);
        // upload's weighing, charged to the frame's record as _inspector_measure is
        void _inspector_weighed(_context_t *state, uint32_t culled);

        // ---- the share group -------------------------------------------
        // What a panel needs to be the same panel in whichever window declares it, and so what
        // is the application's rather than a window's: the state store with its kinds, the
        // registries an app fills once - named styles, images, gradients, faces - and the text
        // context those faces are handles of. Every context has one; a context made alone has one
        // of its own, which is everything it ever had, held by pointer.
        struct _share_t
        {
            allocator_t *allocator; // the allocator of the context it was made with, kept until it is freed: everything below is on it
            uint32_t members;       // live contexts holding it: freed with the last. Written under `mutex`, a part asking whether its context is grouped from any thread
            uint32_t joined;        // contexts that have ever joined it, its maker the first: a member's order, and what its seed is made from - never reused while the group lives
            uint64_t ends;          // frames any member has ended: the group's clock for the store's round and its duplicates
            uint32_t open;          // the context_id of the member whose frame is open, 0 = none: one at a time in a group, which is what orders every write of the store against every read
            list_t<_state_kind_t> kinds;
            map_t<_state_key_t, _state_entry_t> store;
            list_t<_named_style_t> styles; // set_style's table
            map_t<uint64_t, uint32_t> style_names;
            list_t<_image_entry_t> images; // register_image's table
            map_t<uint64_t, uint32_t> image_names;
            _gradient_slot_t *gradients; // register_gradient's pool: MAXIMUM_GRADIENTS slots, allocated on the first registration
            list_t<_face_entry_t> faces; // register_face's
            map_t<uint64_t, uint32_t> face_names;
            pyco::text::context_t text; // the text context every member draws with
            bool owns_text;             // made with the group: destroyed with it
            // **The theme is the group's** - a panel looks the same in whichever window it stands -
            // set through any member and applied by each at its own `begin` into its frame's copy
            // (`_context_t::theme`), each context keeping its own. Under `mutex`: a set may come
            // from any thread, and a part begun between two frames copies the request.
            mutex_t mutex;
            theme_t requested_theme; // the group's tokens: what the next begin of each member applies
            theme_preset_t requested_preset;
            uint64_t theme_version;   // moves with every set_theme: a member whose frame's copy is of an older one applies this at its begin
            bool theme_reset_pending; // a set_theme(preset) the app's own tokens have not followed yet: the first begin to apply it runs the reset, once
            void *theme_storage;      // set_theme_fields: the app's own token struct, never owned
            size_t theme_storage_size;
            const theme_field_t *theme_fields; // the app's table; outlives the group
            uint32_t theme_field_count;
            theme_reset_t theme_reset;
            void *theme_reset_user_data;
            // **The motion scale is the group's too**, a person's setting and not a window's -
            // written and read live as it always was: the frame's own builder at once, a part
            // copying it at `begin_subtree`. Written under `mutex`, and a part
            // copies it under `mutex`: the setter is any member's, on the main thread, and a part
            // of another member may be begun on a worker as it lands. The main thread reads it bare,
            // being the setter's thread. 0 = no motion at all; 1 until set.
            float32_t motion_scale;
            // **What a press on a track beside its thumb does is the group's as well**
            // (`set_scrollbar_press`): a person's setting, and a window that paged beside one that
            // jumped would be two applications. Read by a resolve and written by the setter, both
            // on the main thread, so bare.
            scrollbar_press_t scrollbar_press;
            // **The payload drag in flight**: what it is, written by the member
            // whose resolve begins and ends it; each member keeps its own view of where it is.
            // Read and written on the main thread alone, every resolve being there.
            _group_drag_t drag;
            list_t<_drag_ended_t> endings; // ended drags kept for the frames that show them ended, oldest first; on `allocator`
            uint64_t cancel_session;       // drag_cancel(): the session it was called about, ended by the next resolve of any member; 0 = none
            // **The hand is the group's**: what the person last
            // pointed with, in whichever window - the pointer, or the cursor a key or the pad moves
            // in `member`'s window - with the stamp of the input that said so. Kept always, drag or
            // no drag, and written in the events' order across the group: a write stamped before
            // the last one changes nothing.
            bool hand_on_focus;
            uint64_t hand_stamp;
            uint32_t hand_member;
            uint64_t stamp_high; // the latest stamp handed to a queued event of the group's: what one queued by a case, or a poll, is stamped after
        };

        // ---- the context ----------------------------------------------------------------

        struct _hit_frame_t // one transform root on the hit test's stack (input.cpp)
        {
            uint32_t depth;
            shapes::transform_t inverse;
        };

        // **The window's own hit test asks the core's** (titlebar_drag_at): the hit
        // test of the frame the next resolve reads, so the press the OS is asked about and the
        // press the resolve takes are answered against one tree by one walk. This is its
        // working memory - the layers in their order, the ones out of play, the transform
        // stack - the context's own and reused: it runs inside the loop's pump, on macOS at
        // every motion of the mouse (to keep the window's `movable` in step), where the
        // temporary allocator is not its to use.
        struct _window_hit_t
        {
            list_t<uint32_t> order;
            list_t<bool> closed;
            list_t<_hit_frame_t> stack;
        };

        // ---- the leader (leader.cpp) ----------------------------------------------------------------------------------
        // A row of the table as kept: its keys counted, its label in the table's own text.
        struct _leader_row_t
        {
            application::key_t keys[LEADER_DEPTH];
            uint32_t shift;
            uint32_t key_count;
            uint64_t command;
            uint32_t label_offset, label_length;
        };
        struct _leader_state_t
        {
            leader_t settings;
            _leader_row_t *rows; // the table, in the context's allocator; `text` its labels
            uint32_t row_count;
            char *text;
            uint32_t text_bytes;
            // The tap: the modifier's down seen and nothing between, then its up - armed - waiting for the key.
            bool down;
            float64_t down_time;
            bool armed;
            float64_t armed_time;
            // Open: the keys typed after it, the frame time of the last (the panel's rest), a key no row has.
            bool composing; // an input method's preedit is open (a text_editing with text, until one without or a commit)
            bool open;
            application::key_t typed[LEADER_DEPTH];
            uint32_t shift;
            uint32_t typed_count;
            float64_t rest_since;
            bool shown; // the panel was shown: it stays until the leader ends
            bool unbound_said;
            application::key_t unbound_key;
            uint32_t unbound_shift;
            leader_state_t frame; // this frame's report: began, ended, command, unbound
            rectangle_t area;     // set_leader_area's, in the window's points: {} = the window
        };
        void _leader_free(_context_t *state);
        void _leader_frame_begin(_context_t *state);                                                     // a resolve's start: the frame's report cleared
        void _leader_observe(_context_t *state, const application::event_t &event, const char *editing); // every event, in order, before it is routed
        bool _leader_key(_context_t *state, const application::event_t &event, bool blocked);            // a key_down: true when the leader took it (it then types nothing); `blocked`: a drag in play
        void _leader_declare(_builder_t *builder);                                                       // end(): the hint panel, among the context's own roots

        struct _context_t
        {
            bool active;
            context_t self;
            uint32_t context_id;
            allocator_t *allocator;
            mutex_t mutex;                                  // the part pools (begin_subtree on any thread, splice / begin / end on the main one) and the frame counter they read
            pool_t<_builder_t> builders;                    // the frame's plus the parts
            uint64_t masks_made;                            // mask tiles rasterized at emission: `_masks_made`, a case's count
            shapes::_shape_counts_t mask_counts;            // what making them flattened and emitted: `_mask_counts`, likewise
            arena_t arenas[2 * MAXIMUM_SUBTREES_PER_FRAME]; // the part arenas: a frame's parts plus the previous frame's spliced ones
            uint32_t free_arenas[2 * MAXIMUM_SUBTREES_PER_FRAME];
            uint32_t free_arena_count;
            _frame_t frames[2];     // the one being built (`building_slot`) and the last that ended whole (`ended_slot`)
            uint32_t building_slot; // the open frame's: the other slot than `ended_slot`, taken at begin
            uint32_t ended_slot;    // the last frame that ended whole: an abandoned one leaves it, so its tree is the one kept
            uint32_t frame;         // begins so far; the open frame's number while one is open
            bool frame_open;
            bool frame_resolved; // the open frame's input is resolved: a part begun before it is `ahead` (written under the mutex)
            builder_t frame_builder;
            uint32_t last_element_count; // the previous frame's, for the next frame's reservations
            uint32_t last_id_count;
            application::window_t window; // invalid = headless
            backend_t backend;            // gpu or software, resolved at create
#if !defined(PYCO_NO_GRAPHICS)
            graphics::context_t graphics;
            _gpu_t gpu;
#endif
            _software_t software;
            shapes::surface_t checkerboard; // 2 x 2, checkerboard_paint's on the software backend - and carried on the gpu's, where the texture is what is drawn
            pyco::text::context_t text;
            bool text_frame_held;            // begin took a text frame (the atlas entries the buffer points at stay put) that upload / present gives back
            pyco::text::font_t default_font; // description_t::font
            pyco::text::face_t default_face; // its face: what a text leaf inherits when no scope sets one
            jobs::context_t jobs;            // the measure pass's workers; invalid = the main thread
            // interaction
            list_t<_queued_event_t> events; // input waiting for the next begin
            list_t<char> event_text;        // the queued events' text, cleared when the queue drains
            bool events_overflowed;         // the queue filled and an event was lost: the next resolve cancels the gesture in flight rather than leaving a button held for ever
            _interaction_t interaction;
            list_t<_layer_state_t> layers;
            uint32_t layer_order; // the open counter the layers are stacked by
            _resolved_t resolved; // this frame's results, in the frame arena
            float64_t time;       // the clock the gestures measure against
            bool time_overridden; // a test drives it (_set_time)
            // Whether the context's window has the keyboard, read **once a frame**, at `begin`,
            // and kept for the frame: what `ui::window_focused` answers and what the resolve's
            // `_takes_gamepad` asks. True for a context with no window (its app drives it), which
            // `_takes_gamepad` still refuses, a headless context taking no pad.
            bool window_focused;
            float64_t focused_since; // the frame time a `begin` first found it so
            bool no_blur_on_click_outside;
            bool spatial_navigation;
            bool spatial_navigation_requested; // the description's own, kept apart so set_gamepad_navigation(false) can put it back
            bool gamepad_navigation;           // ...and the pad on it, plus south and east (description_t, set_gamepad_navigation)
            bool no_cursor_changes;
            _inspector_t inspector;      // shown or not, it keeps the phase timers
            _leader_state_t leader;      // the leader: its settings, its table, the tap and what is typed (leader.cpp)
            bool hooked;                 // application::_add_hook took the update hook
            theme_t theme;               // what the open (or last) frame was begun with: what theme(builder) reads - the group's request as this context's last begin applied it
            theme_preset_t theme_preset; // the preset the frame's tokens came from; deferred with them
            uint64_t theme_applied;      // the group's theme version that `theme` is (_share_t::theme_version): a begin applies a newer one
            vector2_t size;              // the frame's root, points
            float32_t scale;             // points -> pixels; what the open frame solves with
            float32_t requested_scale;   // set_scale / the description: 0 = the window's (1 without one)
            float32_t scrollbar_width;   // points
            state_kind_t scroll_kind;    // _scroll_state_t, registered at create
            // Motion lives in a table of its own rather than in the state store, and behind a lock
            // of its own. Two reasons, and the second is the one that decides it. A motion entry
            // is a fixed POD with no release hook and a lifetime rule the store cannot express
            // ("while something reads it", not "while its id is declared"). And animate() has to
            // *write* while it answers - the value must be current in the frame that advances it -
            // where the store's live door is main-thread only; a component is built on a jobs
            // worker through begin_subtree, and the core's motion puts an animate() call inside every
            // control, so a control that raced when it was declared in a part would be a landmine
            // rather than an edge case. One uncontended lock per call, which is nothing beside the
            // measure pass it sits next to.
            map_t<uint64_t, _motion_t> motions;
            map_t<uint64_t, _state_motion_t> state_motions; // animated_state's, under the same lock
            map_t<uint64_t, _placement_t> placements;       // box_t::motion's, under the same lock
            mutex_t motion_mutex;
            float64_t previous_time;          // the time the last frame resolved at: what the delta is measured from.
            bool has_previous_time;           // ... and whether there has *been* one. Not `previous_time > 0`: a process's
                                              // first frame can be at time 0 exactly, and a zero that means "unset" on a
                                              // value that is legitimately zero is the trap this library names elsewhere.
                                              // Not read back out of `time` at begin, because _set_time has already
                                              // overwritten it by then - a driven clock would report no delta at all
            float32_t delta;                  // the frame's elapsed seconds, clamped: what ui::delta answers
            _share_t *share;                  // what is the application's and not the window's: the store, the registries, the text context's ownership
            uint32_t member;                  // its order in the group: 0 for the context the group was made from
            uint64_t seed;                    // what its frame's top level is folded from: 0 for the group's maker, so a context in no group has the ids it always had
            uint64_t last_end;                // the group's end count at its last end: what says it has run a frame since an entry was marked
            map_t<uint64_t, uint32_t> logged; // diagnostics logged once: hash(kind, element name) -> the frame it was first seen in
            _window_hit_t window_hit;         // titlebar_drag_at's working memory: it walks the last ended frame, outside any frame
            // **When it next needs a frame**. `asking` is the open frame's:
            // what the steps of its `begin` and its `end` ask for the frame after it, put to
            // nothing as `begin` begins. `asked` is the answer the last frame that ended left -
            // `asking` with the frame's own builder's request folded in - which `next_frame`
            // reads and `end` hands to application where the context is hooked and its window
            // can be seen; `begin` forgets it. `came_for` is that answer as the open frame found
            // it: why this frame was asked for, if it was, which is what the inspector shows -
            // its own data being the frame before's - and what its one frame more is asked of.
            _frame_request_t asking;
            _frame_request_t asked;
            _frame_request_t asked_less_solved;    // `asked` before the third term and the inspector's frame were asked: the suite's (_frame_asked)
            _frame_request_t asked_less_inspector; // `asked` before the inspector's own frame was: what everything else left
            _frame_request_t came_for;
            _frame_request_t came_for_others; // `asked_less_inspector` as the open frame found it: whether this frame was asked for by anything but the inspector, and by when
            bool drag_press_latched;          // the left button is down and titlebar_drag_at has latched its press-time answer (see there)
            bool drag_press_answer;
        };

        _context_t *_context(context_t context); // null for an invalid handle
        // ---- the share group's questions of its members (tree.cpp, which holds the registry) ----
        inline bool _grouped(const _context_t *state) { return state->share->members > 1; } // two or more live members now: a group shrunk to one is no group
        uint64_t _round_floor(const _context_t *state);                                     // the oldest last end of every other live member of its group; UINT64_MAX when there is none
        _context_t *_heir(const _context_t *state);                                         // the group's oldest live member but this one; null when there is none
        void _ask_between_frames(_context_t *state, const char *asker);                     // a frame asked of a context whose own frame is not open: folded into what its last frame left, and handed on
        // A box's scope fields (disabled, forced_state) are what its descendants inherit *and*
        // what the element itself is: an item declared with `.disabled` takes no press, one
        // with `.forced_state` draws in that state. The scope record an element carries stays
        // the inherited one - that is what a descendant reads - so every reader of an
        // element's own state folds its box over it here, once: the item's state at
        // declaration, interaction(), the focus ring, the inspector's Element pane.
        scope_t _own_scope(const scope_t &inherited, const box_t *box); // box may be null (a root, a scope element)
        // A zoom as it is read (box_t::zoom, scope_t::zoom): 0 is none, and what is no zoom -
        // negative, infinite, not a number - is none too, said where a box is declared. 1 for none.
        float32_t _zoom_read(float32_t zoom);
        // Points to pixels where the builder declares now: its scale times the open scope's zoom.
        float32_t _open_scale(const _builder_t *builder);
        // **A number handed across a zoom is in the points of the scope it is asked or handed in,
        // measured from the window's origin**: window pixels over that scope's
        // scale. The rule's two directions at the doors, both where the builder declares now -
        // what a door hands out (`pointer`, `drag_place`), and what a layer's anchor is kept in,
        // window points, so the solve turns it into pixels by the context's scale alone.
        vector2_t _scope_points(const _builder_t *builder, vector2_t pixels);
        vector2_t _window_points(const _builder_t *builder, vector2_t points);
        // The id a box gets under a seed: the seed folded with its `id`, then its `key`. 0 and
        // `named` false for an anonymous box. The one place the rule is written: declaration,
        // id(builder, label, key) and interaction(builder, box) all answer from it. Takes the
        // two fields, not the box: a tree view asks it once per row.
        uint64_t _box_id(uint64_t seed, const char *id, uint64_t key, bool *named);
        _builder_t *_builder(builder_t builder); // null for an invalid or expired handle; any thread
        // **State that outlives the frame is never derived from a frame in which a refusal was met**: the
        // builder's own, a part's spliced into it, or the text context's since the builder was begun - from any door,
        // any thread. Every write-back of solved geometry into lasting state asks it and skips that frame.
        bool _frame_refused(const _builder_t *builder);       // a component asks element_result_t::refused, the public face of it
        const _frame_t *_last_ended(const _context_t *state); // the most recently ended whole frame, or null
        _frame_t *_frame_now(_context_t *state);              // the frame numbered `state->frame`: the one being built while one is open, else the last whole one
        // **The abandoned frame**. `_abandon` latches a refused room of the frame's own building, said once and
        // counted as a refusal; it answers 0, the "no element" a declaring door then returns. `_seed_now` is the seed an
        // id folds - the innermost open container's, or the shadow chain's once abandoned - and `_seed_known` is false past
        // ABANDONED_DEPTH, where no id can be told. `_abandoned_open` pushes a container's seed onto the shadow chain and
        // `_abandoned_close` pops it, or the real chain past it.
        uint32_t _abandon(_builder_t *builder, const char *what);
        const scope_t &_scope_now(const _builder_t *builder); // the scope a declaration inherits now
        uint64_t _seed_now(const _builder_t *builder);
        bool _seed_known(const _builder_t *builder);
        void _abandoned_open(_builder_t *builder, uint64_t seed);
        void _abandoned_close(_builder_t *builder);
        void _text_frame_release(_context_t *state);        // gives the text frame begin took back: upload / present once the pages are consumed, begin and destroy otherwise
        float32_t _default_font_size(const theme_t &theme); // points: the theme's, else the default face's natural size

        // tree.cpp <-> layout.cpp. The frame's roots are solved in turn: the frame's tree,
        // then each virtual container's content (declared through the frame's builder during
        // the solve), then the floating roots against their anchors. _derive_walks fills the
        // builder's preorder, reverse and root_walks; _diagnose records on the builder.
        void _derive_walks(_builder_t *builder);
        void _diagnose(_builder_t *builder, diagnostic_kind_t kind, uint32_t element, const char *format, ...) PYCO_PRINTF_LIKE(4, 5);
        uint32_t _declare(_builder_t *builder, const box_t &box, uint32_t flags, const char *name, source_t source, const scope_t *scope_override, _open_kind_t kind, bool container, uint64_t explicit_id); // explicit_id: the element's id outright (a layer's root), else derived from the box's id and key under the open chain's seed
        const char *_copy_text(_builder_t *builder, const char *text);                                                                                                                                       // into the builder's arena
        const char *_box_name(_builder_t *builder, const box_t &box);
        void _declare_tracks(_builder_t *builder, const box_t &box);    // the scrollbar tracks of a container that asked for them: begin_box, begin_item and virtual_box all open one
        _builder_t *_live(builder_t handle, const char *function);      // null + set_error for a dead handle
        _builder_t *_declaring(builder_t handle, const char *function); // _live for a door that declares or closes: null too inside a box's `placed` call, said once a frame
        void _close_element(_builder_t *builder);                       // pops the innermost open container without a diagnostic: the solver's own use around a virtual container's callback
        void _solve_frame(_builder_t *builder);                         // layout.cpp: every root, in the frame's arena; may declare (virtual content) and record diagnostics
        void _run_placed(_builder_t *builder);                          // tree.cpp: each box that asked to be drawn after placement (box_t::placed), once the whole frame is solved and before it is emitted

        // tree.cpp <-> render.cpp.
        void _render_init(_builder_t *builder);                                                             // the builder's lists, in its arena
        bool _render_splice_reserve(_builder_t *frame, const _builder_t *part);                             // its rooms, had first: false when refused, nothing written
        void _render_splice(_builder_t *frame, const _builder_t *part, uint32_t element_offset);            // the part's local buffers and image slots, rebased, after its elements were appended
        void _emit_frame(_builder_t *builder);                                                              // the frame's buffer from the solved tree, into the builder's primitives / clips / transforms
        uint32_t _image_slot(_builder_t *builder, const paint_t &paint, uint32_t *width, uint32_t *height); // the slot for an image paint's texture or surface, made on first use; UINT32_MAX when the paint names nothing drawable
        // **An image paint's rule at a scale**: the device pixels a source
        // texel is drawn as where its element draws at `scale` - `pixel_scale` as said, else a
        // pattern's `texel_points` times the scale exactly, else the scale over the density
        // rounded down to a whole number, never below 1. The one definition, which the emission
        // applies at its sink's scale.
        float32_t _paint_pixel_scale(const paint_t &paint, float32_t scale);
        float32_t _paint_density(const paint_t &paint); // the source's pixels per point: `density`, 0 read as 1

        // tree.cpp <-> input.cpp / focus.cpp / layers.cpp.
        void _input_init(_context_t *state);      // the queue, the layer table, the application hook
        void _input_free(_context_t *state);      //
        void _resolve_input(_builder_t *builder); // begin: drains the queue and resolves it against the previous frame's solved tree
        void _input_end(_builder_t *builder);     // end: applies the layer operations, opens or closes the OS text input session, sets the cursor
        void _layers_apply(_builder_t *builder);  // end: the frame's layer operations, then each spliced part's
        void _layers_order(_builder_t *builder);  // end, before emission: the layer number of every root
        _layer_state_t *_layer(_context_t *state, uint64_t id);
        _layer_state_t *_layer_any(_context_t *state, uint64_t id);          // leaving ones too: declaration, ordering, reopen
        void _layer_remove(_context_t *state, uint64_t id);                  // gone now, with no exit drawn
        void _layer_close(_context_t *state, uint64_t id, bool by_resolve);  // and its children, restoring focus. `by_resolve`: dismissed inside `begin`, before that begin's step of the layers' weights - against a close that lands at `end`
        uint32_t _layer_index(const _frame_t *frame, uint32_t root_element); // its entry in the frame's root_layers, 0 when unknown
        bool _layer_takes_focus(const _layer_state_t *layer);                // the kind's rule unless the options say
        bool _layer_closes_on_outside_press(const _layer_state_t *layer);
        bool _layer_closes_on_escape(const _layer_state_t *layer);
        bool _layer_is_hit_testable(layer_kind_t kind); // a tooltip and an overlay are never hit
        bool _layer_blocks_beneath(layer_kind_t kind);  // a modal: nothing beneath it is hit or hears a key

        // drag.cpp: the payload drag's ui half. The resolve calls it at the threshold,
        // while the drag runs, at the release and at every other end; declaration copies its two
        // options through it and reads the snapshot it takes.
        const drag_source_t *_copy_drag_source(_builder_t *builder, uint32_t element, const drag_source_t *source); // into the builder's arena: invalid_drag_source for what cannot be carried, null when nothing can
        const drop_target_t *_copy_drop_target(_builder_t *builder, const drop_target_t *target);                   // into the builder's arena; null when it names no format
        // The threshold, and a pick-up: the payload built - the flavours declared, then each
        // announced format asked of the provider once, into `frame` - and application's session
        // begun with it, held (the active gesture's, from its threshold) or `carried` (picked up,
        // with nothing held). False leaves a bare gesture, or nothing at all: nothing to carry,
        // or a session already in flight.
        bool _drag_start(_context_t *state, const _item_record_t *record, allocator_t *frame, bool carried);
        // Every end, whatever ended it: the session ended with what became of it (a DROP_* or 0)
        // and the image's copy given back. Its bytes are **kept for the frame that reports the
        // end** when it is the drag that frame's results are about - `answered`, the resolve's
        // `drag_answered`; 0 from outside a resolve - and freed at once otherwise. A context with
        // no drag is left as it is, and a session that ended under it - its serial stale - is
        // left to whoever has one in flight now.
        // **In a group**, from a member that did not begin it, what became of it is
        // left for that one to tell (`_share_t::outcome`): `released` - let go or put down, and not
        // cancelled - beside the operation. `cancel` ends it through the session's cancel.
        void _drag_stop(_context_t *state, uint32_t operation, uint64_t answered, bool released = false, bool cancel = false);
        // The ended drags this member has shown given back - every one it reads, with `all`: the top
        // of the next resolve, and destroy. The last reader frees one.
        void _drag_forget(_context_t *state, bool all = false);
        // end, after the app's tree is closed and before the inspector's roots: what follows the
        // pointer while this context's drag is in flight and the pointer is in the window - an
        // overlay root of the core's own, never hit, declared only while there is one to draw.
        void _drag_declare_image(_builder_t *builder);
        // The claim: this context began the session in flight, and it is still that one. What the
        // resolve, the snapshot, the walk and every end ask - never "is any drag in flight", which
        // cannot tell this context's from one another began after it.
        bool _drag_owned(const _context_t *state);
        // **In flight here**: the group's session in flight is one this member
        // shows - every drag of the group's but one from another application, which is the window's
        // the OS's drag is over. What the snapshot, the walk, the image and the place ask.
        bool _drag_flying(const _context_t *state);
        // The group's record of the drag (`_share_t::drag`).
        inline _group_drag_t *_drag_record(const _context_t *state) { return &state->share->drag; }
        // Its source **in this window**: the item it began on, in the member that began it; 0 in
        // every other, where no item is that one - an id is a path, and a path of another window's
        // may be the same.
        uint64_t _drag_source_here(const _context_t *state);
        // **The item a drag of the group began on, wherever it is declared**: what
        // the walk and the dwell leave out, in every window. Under `frame_seed` only an `id_root`
        // subtree carries one id into another window - a dock's panel moved there mid-drag - so where
        // that id is declared it is that item, and a drag is no target of its own item. What a target
        // is told (`drop_t::source`) stays the beginning window's word, `_drag_source_here`.
        uint64_t _drag_own_item(const _context_t *state);
        // **Held in another window**: in flight here, and held by a gesture of
        // another member - so it is the OS's drag's kind to this one: nothing in it is hot, its
        // place is where `application`'s records say, and a release there is this member's to decide.
        bool _drag_held_elsewhere(const _context_t *state);
        // **Let go**: in flight, released or put down, its drop being decided - over
        // another window of the group, published there until that window takes it. Nothing ends
        // such a drag but its drop: Escape from another window and a cancel by a call are nothing to
        // it, and its source is told once, of what that window decides.
        bool _drag_let_go(const _context_t *state);
        // The group's live members (tree.cpp): a bit a context, `context_id - 1`; and their windows,
        // what a drag may cross between, into `windows` (at most `capacity`), the count answered.
        uint32_t _group_mask(const _share_t *share);
        uint32_t _group_windows(const _share_t *share, application::window_t *windows, uint32_t capacity);
        _context_t *_group_member(const _share_t *share, uint32_t member);                       // the live member of that order in the group, or null
        uint32_t _group_members(const _share_t *share, _context_t **members, uint32_t capacity); // the live members, into `members` (at most `capacity`), the count answered
        void _group_ask(const _context_t *state, const char *asker);                             // every other live member of the group asked for its next frame, between its frames
        void _share_ask(const _context_t *state, const char *asker);                             // every live member of the group, this one too, asked for its next frame: a frame open asks it of its own record
        // **Three kinds**: held by a gesture of this context, carried by nothing, or held by the OS
        // - dragged in from another application. Every "does a gesture of mine hold this" asks
        // `_drag_held`, which the third is not: no release, key or lost input of this context ends
        // what the OS holds.
        bool _drag_held(const _context_t *state);     // ... and the active gesture holds it: what a gesture's end, a release and the sweep ask before they touch a session
        bool _drag_carried(const _context_t *state);  // ... and nothing holds it: it was picked up, and no gesture's end is its end
        bool _drag_external(const _context_t *state); // ... and the OS holds it: it came from another application, and ends when the OS says
        struct _drop_match_t                          // the item a payload drag would be dropped on, and how
        {
            uint32_t element; // in the frame walked
            uint64_t id;
            const application::clipboard_flavor_t *flavor; // the session's own, in the format it is taken in
            uint32_t operation;
        };
        enum class _drop_answer_t : uint32_t // what the walk finds for a drag where it is
        {
            nothing = 0, // nothing takes it
            takes,       // an item does: `match`
            own_source,  // it is over the item it came from, for a source that says `put_back`: nothing is lit, and let go or put down there it is put back
        };
        // From the place - the innermost element under the pointer, or the focused element - out
        // to its layer's root: the first item that is not disabled, is not `source` and takes
        // `session` - one of its patterns matching one of the drag's formats, and an operation
        // both allow - or, where an item on the way does not, the item it names
        // (`item_options_t::drop_onto`) when that one does. With `put_back`, the source itself
        // met on the way before anything that takes the drag ends the walk: over its own source.
        // Without `takers` nothing is asked whether it takes the drag, and the source alone is met:
        // a drag the frame's declarations do not answer yet. Nothing for none, and for a stale session.
        _drop_answer_t _drop_walk(const _frame_t *frame, uint32_t from, uint64_t session, uint64_t source, bool put_back, bool takers, uint32_t modifiers, _drop_match_t *match);
        // **A container a payload's edge scroll passes over**: the drag at `from`
        // is taken by an item strictly round `container` and no item inside `container` takes it,
        // both asked by the walk's own predicate of `frame` - so scrolling it brings nothing a drop
        // could land in into view. False where nothing takes the drag at `from`.
        bool _drop_lands_round(const _frame_t *frame, uint32_t container, uint32_t from, uint64_t session, uint64_t source, bool put_back, uint32_t modifiers);
        bool _is_within(const _frame_t *frame, uint32_t element, uint32_t ancestor); // `element` is `ancestor` or inside its subtree, the chain stopping at a root
        // begin, after the events: what declaration reads this frame, and on the frame being
        // declared the session they are made in view of (`_frame_t::drag_seen`)
        void _drag_snapshot(_context_t *state, allocator_t *frame);

        // focus.cpp
        const _item_record_t *_frame_item(const _frame_t *frame, uint32_t element); // its interaction record, null when it is not an item
        bool _item_is_focusable(const _item_record_t *record);
        uint32_t _focus_scope_of(const _frame_t *frame, uint32_t element);       // the innermost scope containing it: a focus_scope box, or the root of its tree
        uint32_t _focus_default_scope(_context_t *state, const _frame_t *frame); // where Tab starts with nothing focused
        uint64_t _focus_first(const _frame_t *frame, uint32_t scope, allocator_t *allocator);
        uint64_t _focus_first_declared(_builder_t *builder, uint32_t scope);                     // over the frame being ended
        bool _collect_top_items(const _frame_t *frame, uint32_t scope, list_t<uint32_t> *items); // the items with no item above them inside the scope; false, said, on a refused room
        void _focus_move(_context_t *state, const _frame_t *frame, bool forward, allocator_t *allocator);
        // A gamepad event carries no window - a pad belongs to the process - so the context that
        // takes one is the one whose window has the **keyboard** focus, since the pad drives what
        // the keyboard would. No context takes it when none has focus, and a context with no
        // window takes nothing at all. Named so the rule has one place and a case can ask it.
        bool _takes_gamepad(const _context_t *state);
        // The left stick's latched direction on one axis: in at GAMEPAD_STICK_ENTER, out at
        // GAMEPAD_STICK_LEAVE. The hysteresis is the whole of it - one threshold would chatter a
        // menu up and down while a thumb rests on the edge of it.
        int32_t _stick_direction(int32_t latched, float32_t value);
        // Would the latch move, were the stick read now? What a turn of the loop asks of the
        // stick as it is - a stick that crosses its threshold is no event anybody is told, and
        // the latch is moved by `begin`, in a frame this is the reason for. Pure.
        bool _stick_would_move(const int32_t latched[2], const float32_t axes[2]);
        // What one wheel event scrolls, as a distance in points and in the wheel's own signs: the
        // points the platform said with it where it said any, else its deltas as notches of
        // WHEEL_SCROLL_POINTS. The one place a wheel's delta becomes a distance (input.cpp). Pure.
        vector2_t _wheel_points(const application::event_t &event);
        bool _focus_spatial(_context_t *state, const _frame_t *frame, application::key_t key, allocator_t *allocator);
        void _text_session(_builder_t *builder);

        // render.cpp: the affine helpers the hit test shares with emission
        shapes::transform_t _affine_of(const _transform_t &record);
        shapes::transform_t _affine_invert(const shapes::transform_t &transform);
        shapes::transform_t _box_affine(const transform_t &transform, float32_t scale);
    } // namespace ui
} // namespace pyco
