#pragma once
// pyco_base/src/ui/components/internal.h - what the component files share with each other, and
// nothing else. A component is built on the *public* core - pyco_base.h - so
// that an app writing its own control has the same surface; this header holds only the helpers
// the components share among themselves (the theme reads a control derives its look from, the
// row construction every labelled control repeats). It reaches into no private state, and no
// file here includes the core's own internal.h. If a component needs something the core does
// not expose, the core is given it as public API - never a private back door.

#include "pyco_base.h"

namespace pyco
{
    namespace ui
    {
        // The nodes outline's rows built as nodes_outline builds them, with no frame, and their count answered:
        // the suite's and pyco-nodes-benchmark's seam, defined in components/nodes.cpp.
        uint32_t _nodes_outline_build(nodes::tree_t *tree, nodes_outline_t *outline, const nodes_outline_options_t &options);

        // The tree view's maths sits one level out from the components, in `ui`: `tree_t`,
        // `tree_node_t` and every function that drives a tree from outside are public API there,
        // and the state a caller owns is not a component's to re-home. It is defined in
        // components/tree.cpp and checked by tests/core without a window.
        // The tree view's pure maths - flattening, filtering, type-ahead, the sorted id set -
        // none of which draws, which is what lets tests/core exercise them headlessly.
        // The sorted set and the matcher are shared by every component that keeps a set of ids
        // or filters by label (the tree, the table, the combo's list, the property grid), which
        // is why neither carries a `_tree_` prefix any more.
        // These four live in lists.cpp, not in whichever component first wanted them.
        bool _id_listed(const uint64_t *ids, uint32_t count, uint64_t id); // binary search in a sorted array
        // Insert / remove keeping the order; the list's allocator must be set. An insert refused: false,
        // said, the set as it was - a single call lets it go (a press not taken); a loop has the room first.
        bool _id_set_listed(list_t<uint64_t> *ids, uint64_t id, bool listed);
        // The room for the set to become the ids of the positions [low, high], had before a range press
        // empties it: the count made in 64 bits, a range past UINT32_MAX refused; refused, false, said once, the set as it
        // was - and the inserts after it are into room had.
        bool _id_set_range_room(list_t<uint64_t> *ids, uint32_t low, uint32_t high);
        // The set becomes exactly these ids, given in any order and any number of times - a
        // range, which is a run of the caller's display order and not of the ids' own. One sort,
        // where inserting them one at a time is a memmove each.
        bool _id_set_assign(list_t<uint64_t> *ids, const uint64_t *values, uint32_t count); // false, said, the set as it was, when its room was refused
        char _lower_ascii(char character);                                                  // what both of those compare with, and the type-ahead too

        // What a press at a position does to a selection, decided once for every list-shaped
        // component here - the tree's rows, the table's, the property grid's, and later the data
        // grid's cells. Positions rather than ids, so the rule needs nothing of the caller's
        // shape and the caller maps them back itself; the *rule* is the thing that must not drift
        // between four components, and it is subtle in exactly one place: the anchor does not move
        // on a range press.
        // The cursor and the anchor are two different positions, and conflating them is what makes
        // a second shift-arrow select the same two rows again instead of extending to three. The
        // cursor is always `index` - the row the arrows move from and the row that wears the ring,
        // so it follows a shift-click as it does a plain one. The anchor is where the current
        // range began, and only a press that *starts* a range moves it.
        struct _selection_press_t
        {
            uint32_t low, high; // the positions the press names, inclusive
            bool replace;       // the selection becomes exactly [low, high]
            bool toggle;        // ... or the single position `low` goes in or out of it
            bool set_anchor;    // and the anchor becomes `index`: a plain press or a plain arrow starts a new range
        };
        _selection_press_t _selection_press(int32_t anchor, uint32_t index, bool additive, bool range, bool multiple_selection); // anchor < 0: there is no range in progress

        // ---- type-ahead ----------------------------------------------------------------------
        // Letters typed at a list jump to the next item whose label begins with them, and a pause
        // begins a new word - otherwise the second search of a session would still be carrying
        // the first one's letters. One rule for every list here (the tree's, moved out of it when
        // the tile view became the second): what a typed prefix matches is the library's to say,
        // not each component's, and not each app's.
        constexpr uint32_t LIST_TYPED_MAXIMUM = 32;
        constexpr float64_t LIST_TYPED_RESET = 1.0; // seconds of quiet that begin a new word
        struct _list_typed_t                        // the word being built: a component's own state, never the caller's
        {
            char text[LIST_TYPED_MAXIMUM];
            uint32_t length;
            float64_t time;
        };
        // What was typed this frame joins the word (control characters dropped, the word begun
        // afresh after the pause); true while there is a word to look for.
        bool _list_typed(_list_typed_t *typed, float64_t now, const char *text);
        // The next item whose label starts with `typed` (ASCII case folded), wrapping around;
        // with more than one letter typed the current item is tried first, so typing further
        // letters refines the match instead of jumping past it. Returns `current` when nothing
        // matches: a mistyped letter must not throw the selection away. The labels are asked
        // through a door, one at a time and in the order walked, so a list whose labels cost
        // something to produce pays for the ones passed over and no others.
        typedef const char *(*_list_label_t)(void *user_data, uint32_t index);
        int32_t _list_type_ahead(uint32_t count, int32_t current, const char *typed, _list_label_t label, void *user_data);

        // ---- a drag from a list ------------------------------------
        // The tree, the table and the tile view each stand between the core and the app's
        // provider, because the app has to be **handed the ids that are dragged** - the selection
        // when the pressed one is in it, the pressed one alone when it is not - and the core asks
        // a provider in the input of the frame *after* the one that declared the item: after the
        // options and the caller's arrays have gone, and after whatever the app did to its own
        // struct in between. So what the core is handed is **the frame's own memory** and points
        // at nothing of the caller's (`frame_allocator`; the tree first kept it in the `tree_t`,
        // and a tree cleared with a row held crashed): the app's provider as this frame's options
        // said it, a record an item naming the item, and - only while more than one id is
        // selected, since otherwise the pressed one is all a drag can carry - a copy of the list
        // in display order and of the selection, from which the order is worked out **once, at
        // the threshold**, by walking the copy. Nothing is remembered between frames, so there is
        // nothing to go stale.
        struct _list_drag_t
        {
            uint64_t list;              // the component's own item id: what the lists' format names
            drag_ids_provide_t provide; // the app's; null where a list carries its own format alone (the tree's reorder)
            void *user_data;
            const uint64_t *ids; // the list in display order, this frame's copy; null while fewer than two are selected
            uint32_t count;
            const uint64_t *selection; // the selected ids, sorted, copied beside it
            uint32_t selection_count;
        };
        _list_drag_t *_list_drag_begin(allocator_t *frame, uint64_t list, drag_ids_provide_t provide, void *user_data);
        // What an item's source announces: the lists' own format first, then the app's (`count`
        // of them, none where there is no provider of the app's) - `count + 1` names in the
        // frame's memory, all of them built at the threshold by `_list_drag_provide`.
        const char *const *_list_drag_formats(allocator_t *frame, const char *const *formats, uint32_t count);
        // The record one item's source hands the core as its provider's `user_data`.
        void *_list_drag_item(allocator_t *frame, const _list_drag_t *drag, uint64_t id);
        // Called with the selection as this frame leaves it. Where a drag could carry more than
        // one - two or more selected - the selection is copied and the array the caller fills
        // with the list's ids in display order (`count` of them) is returned; otherwise null, and
        // nothing is copied.
        uint64_t *_list_drag_selection(allocator_t *frame, _list_drag_t *drag, const uint64_t *selection, uint32_t selection_count, uint32_t count);
        // The ids a drag that began on `pressed` carries, in display order, into `out` (room for
        // `drag.selection_count`, and for one): the selection when `pressed` is in it and more
        // than one is selected, `pressed` alone otherwise. How many.
        uint32_t _list_dragged_ids(const _list_drag_t &drag, uint64_t pressed, uint64_t *out);
        // The same for a list whose ids in display order are **the frame's already** (the tile
        // view copies its array at the call, for the solve): borrowed as they are, and only the
        // selection copied beside them.
        void _list_drag_borrow(allocator_t *frame, _list_drag_t *drag, const uint64_t *selection, uint32_t selection_count, const uint64_t *ids, uint32_t count);
        // **What a drag carries is what is selected**, made true by the function the provider
        // answered by. The provider is asked in the resolve, before any declaration has run since
        // the press, out of the frame before's record; so the declaration that then sees the drag
        // begin asks that same record what it handed over, and the selection becomes exactly
        // that - the selection as it stood where the pressed one was in it, the pressed one alone
        // where it was not. "Select the pressed one alone if it is not selected", which this
        // first was, is the same answer in every order of events but one: a click on another
        // item and then the press that begins the drag, inside one frame's events - a hitch - where the click
        // has changed the selection behind a payload the provider had already built from the
        // old one, and the drag carried two things with one shown. `before` is the frame
        // before's record, which a component keeps in its own store entry - the frame's memory,
        // addressable for exactly the frame it is read in; null = nothing of the app's was
        // carried, and the pressed one alone is. True when the selection changed.
        bool _list_drag_select(const _list_drag_t *before, uint64_t pressed, list_t<uint64_t> *selection);
        // The components' own provider, between the core and the app's (drag_source_t::provide).
        bool _list_drag_provide(void *user_data, const char *mime_type, allocator_t *allocator, void **data, size_t *size);
        // **Every drag a list's item sources names its list, the item it began on and every item
        // it carries**, in a format of the components' own beside anything of the app's: it is
        // the tree's reorder payload under `drag_rows`, and for every drag it is how a list knows
        // the drag in flight as its own, which of its items it began on and **which are among
        // those dragged** - from the drag's bytes, and from nothing remembered: not the
        // selection, which a key under a held drag moves and an app may set at any time. A drag
        // is a copy made when it begins; what it carries is fixed there, and the bytes say all
        // of it. An app that lists `drag_payload_t::formats` sees the name there.
        //
        // The bytes are this header and then the ids carried, a `uint64_t` each, **sorted by
        // id** - so "is this row among them" is a binary search, a hundred thousand carried
        // being seventeen probes a declared row - and they are built by the provider that hands
        // the app its ids, out of the same record by the same rule (`_list_dragged_ids`): the
        // two are one set. The item the drag began on is among them.
        inline constexpr application::format_name_t LIST_ITEM_FORMAT = application::own_format("list-item");
        struct _list_item_payload_t
        {
            uint64_t list; // the component's item id
            uint64_t item; // the caller's id for the row, the node or the tile the drag began on
        };
        // The item a drag's own bytes say it began on, when they say this list; 0 otherwise.
        uint64_t _list_drag_from(const void *bytes, size_t size, uint64_t list);
        // Is `id` among the items those bytes say the drag carries, when they say this list.
        bool _list_drag_carries(const void *bytes, size_t size, uint64_t list, uint64_t id);
        // How many rows a drag of list `list` carries, the one it began on counted once: read from the bytes
        // with `_list_drag_carries`'s own checks and bounded by their size; 0 for a payload not this list's, or cut short.
        uint32_t _list_drag_count(const void *bytes, size_t size, uint64_t list);

        // ---- the row a drop was told on -----------------------------------
        // **A drop resolved on a row the person was looking at is told, whatever the same
        // frame's events did to the window.** A drop is the resolve's, made against the rows the
        // frame before declared - and one frame's events may hold more after the release: a
        // wheel notch, a press on the list's own scrollbar, either of which moves the window
        // before this frame declares. A list that declares its rows from this frame's window
        // then leaves the row out, nobody reads its `dropped`, the source is told the drag was
        // taken and the core says `drop_target_gone`. So a list whose rows take drops writes
        // down which rows it declared - who each was, and which element - in the frame's own
        // memory, kept in its store entry like its record of a drag; and **only in a frame
        // whose drag ended taken**, the one frame a drop can be in, the frame after asks those
        // rows which of them it was, and declares that one wherever the window is, clipped, as
        // a row being renamed is. Every other frame asks nothing and declares nothing more.
        struct _list_declared_t
        {
            uint64_t id;      // the caller's: the node, the row
            uint64_t element; // the element it was declared as, which is what the resolve answers by
        };
        struct _list_rows_t // one frame's, from the frame's allocator
        {
            _list_declared_t *rows;
            uint32_t count;
            uint32_t capacity;
        };
        _list_rows_t *_list_rows_begin(allocator_t *frame, uint32_t capacity);
        void _list_rows_add(_list_rows_t *rows, uint64_t id, uint64_t element); // past the capacity it was begun with, nothing: a row not written down is a row not asked
        // The caller's id of the row this frame's resolve dropped on, among those the frame
        // before declared; 0 where no drag ended taken in this frame, or none of them took it.
        uint64_t _list_dropped_row(builder_t builder, const _list_rows_t *before);

        // **A rename in place**: a row of the tree, a tile of the tile view, its name made a
        // text field. The field, the ways it ends and what is then told are one function,
        // because the two lists had each written them out and had come to differ: the tile
        // view took Escape for a field with nothing to put back and the tree did not, so F2 and
        // then Escape on a tree left a field nobody could leave by the key that leaves it, with
        // the tree's own arrows dead behind it. What a list keeps of its own is where the field
        // stands and what it does with the answer - the tree tells its event in the call that
        // declared the field, the tile view, whose field is declared inside the solve, in the
        // call after.
        //
        // **`renamed` means the name is another than the field was given** - by Enter as by
        // the keyboard leaving the field, an empty name included: refusing a name is the app's.
        // Enter on a name nobody changed, the keyboard leaving one, and an edit taken back all
        // tell nothing; a rename that did not happen is not reported. What the field was given
        // is kept as text - in the store, under the field's own id, for as long as the field is
        // declared - and is taken on the frame the rename begins, which the list's own flag
        // says: a rename begun again while its field is up is given its new name to be
        // compared with.
        constexpr uint32_t LIST_RENAME_CAPACITY = 256; // bytes: `tree_t::rename_text`'s and `tile_view_t::rename_text`'s
        struct _list_rename_t                          // what the field said this frame
        {
            bool ended;    // it is over: Enter, Escape, or the keyboard went elsewhere
            bool renamed;  // ... holding another name than it was given
            bool keyboard; // ... and the keyboard is the list's to take back: it did not go to something that was pressed
        };
        // The field, declared where the builder stands. `text` is the list's own buffer;
        // `begins` its flag that a rename was asked for since the field last ran, consumed here.
        _list_rename_t _list_rename_field(builder_t builder, char *text, uint32_t capacity, bool *begins, source_t source);
        // What a list's own item declares while one of its rows is renamed, and whether it was
        // handed it. The field is the inner one and takes Escape while it has something to put
        // back - which is what lets an unedited field in a dialog pass the key on - so where it
        // has nothing, or has not the keyboard yet, the key is the list's: the rename ends and
        // nothing is told. With no rename a list declares none of this - an Escape there is a
        // dialog's, or nobody's.
        inline constexpr chord_t LIST_RENAME_CHORDS[1] = {{application::key_t::escape, 0}};
        bool _list_rename_escaped(const item_t &list);

        // The rows a viewport shows out of `count`, plus `slack` beyond the bottom. The viewport
        // a component reads is last frame's, so a frame that grows would otherwise stop declaring
        // short of its new bottom edge; `first` floors, so nothing is needed above it. Everything
        // in one unit (points), `row_height` positive - `first` = 0 and `last` = count otherwise,
        // which is the right answer for a container that has not been laid out yet.
        void _visible_window(float64_t offset, float32_t viewport, float32_t row_height, uint32_t count, uint32_t slack, uint32_t *first, uint32_t *last);

        // One visible row, plus what the branch guides need: whether a sibling follows (the
        // last child's guide stops at its elbow) and which shallower columns still carry a
        // running line (bit L of guide_mask = the ancestor chain's row at depth L + 1 has a
        // later sibling). The mask caps guides at 32 levels; deeper rows draw none there.
        struct _tree_row_t
        {
            uint32_t node_index;
            uint32_t guide_mask;
            bool last_child;
        };
        // Writes the visible rows into `rows` (capacity `count`) and returns how many. A
        // non-empty filter ignores expansion entirely: a match must be reachable, so matching
        // rows and their ancestors are shown whether or not their parents were open.
        uint32_t _tree_flatten(const tree_node_t *nodes, uint32_t count, const uint64_t *expanded, uint32_t expanded_count, bool default_expanded, const char *filter, _tree_row_t *rows);
        // The lists' type-ahead (`_list_type_ahead`) over the tree's visible rows.
        int32_t _tree_type_ahead(const tree_node_t *nodes, const _tree_row_t *rows, uint32_t row_count, int32_t current, const char *typed);

        // The state a tree keeps, read and written by one rule each. `default_expanded` makes
        // the `expanded` list hold what was COLLAPSED, so membership means the opposite -
        // these two are the only places that know it.
        void _tree_ensure_lists(tree_t *tree); // the allocator and the two lists, on first use
        bool _tree_row_expanded(const tree_t &tree, uint64_t id);
        void _tree_write_expanded(tree_t *tree, uint64_t id, bool expanded);
        int32_t _tree_active_row(const tree_node_t *nodes, const _tree_row_t *rows, uint32_t row_count, uint64_t active); // -1 when the active id is not a visible row
        // Click semantics, shared by the mouse and the keyboard so that a shift-arrow builds
        // the same selection a shift-click does. `additive` toggles one row, `range` selects
        // from the anchor - and the anchor does not move on a range select, which is what lets
        // a second shift-click grow or shrink the same range instead of walking it away.
        void _tree_apply_selection(tree_t *tree, const tree_node_t *nodes, const _tree_row_t *rows, uint32_t row_count, uint32_t row, bool additive, bool range,
                                   bool multiple_selection, tree_event_t *event);

        // ---- the tile view's maths --------------------------------------------
        // A cell is the picture's square over its label's lines, the same for every tile, so
        // everything here is arithmetic over places: which is what lets the arrows, a reveal and
        // the marquee speak of tiles that are not on screen and were never pulled. Points; a
        // row's top is float64, since a hundred thousand tiles down a float32 has lost the pixel.
        struct _tile_geometry_t
        {
            uint32_t columns, rows;
            float32_t square;                  // the picture's side
            float32_t cell_width, cell_height; // one cell: its padding, the square, the label's lines
            float32_t pitch_x, pitch_y;        // from one cell's corner to the next one's
            float32_t left, top;               // the first cell's corner in the content
            rectangle_t picture;               // the picture's square within a cell
            rectangle_t label;                 // the label's area within a cell: the name's lines, and the detail's where the view has one
            float32_t line_height;
            bool details;
            float64_t content_height;
        };
        // A cell's label is never narrower than this many ems of the scope's font, whatever the
        // picture's size: a small picture keeps a name that can be read. In ems because it is a
        // measure of text - at a number of points it broke `banner.png` after its ninth letter
        // at one font size and wasted a third of the cell at another.
        constexpr float32_t TILE_LABEL_EMS = 6.0f;
        // `tile_size` 0 = TILE_SIZE; `label_width` is the least a label is given (the font's
        // size times TILE_LABEL_EMS). As many columns as `width` holds inside `inset` on either
        // side with TILE_GAP between them, the slack shared out across the gaps so a row is flush
        // on both sides; a width that holds none is one column.
        _tile_geometry_t _tile_geometry(float32_t width, uint32_t count, float32_t tile_size, float32_t line_height, float32_t label_width, bool details, float32_t inset);
        float64_t _tile_row_top(const _tile_geometry_t &geometry, uint32_t row);
        float32_t _tile_column_left(const _tile_geometry_t &geometry, uint32_t column);
        // The rows and columns a rectangle of the content can cross, inclusive; false for none.
        bool _tile_span(const _tile_geometry_t &geometry, float64_t x0, float64_t y0, float64_t x1, float64_t y1, uint32_t *row_first, uint32_t *row_last, uint32_t *column_first, uint32_t *column_last);
        // Whether it crosses the cell there: its picture's square or its label's area. The gap between two cells is neither.
        bool _tile_crossed(const _tile_geometry_t &geometry, uint32_t row, uint32_t column, float64_t x0, float64_t y0, float64_t x1, float64_t y1);
        // Where a key takes the cursor from the place `active` (-1 = nowhere yet) among `count`
        // tiles in that many columns; -1 = this key moves nothing.
        int32_t _tile_key_target(application::key_t key, int32_t active, uint32_t count, uint32_t columns, uint32_t page_rows);

        // ---- the table view's maths ------------------------------------------

        constexpr uint32_t MAXIMUM_TABLE_COLUMNS = 64;          // per table; the layout array is walked on the stack
        constexpr float32_t TABLE_MINIMUM_COLUMN_WIDTH = 24.0f; // points, when a column names no floor of its own: room for a sort chevron and nothing else

        // One column's resolved geometry in points: where it begins and how wide it is. The header
        // and the body both declare from this array, so a cell sits under its own heading without
        // either of them measuring the other - and a cell's x is a lookup rather than a running
        // sum, which is what the data grid's sixteen thousand columns will need and what a body
        // declaring only the visible rows wants anyway.
        struct _table_column_layout_t
        {
            float32_t offset; // from the content's leading edge
            float32_t width;
        };

        // Resolve every column against the room it is given and prefix-sum them; returns the
        // content width, which is what the region scrolls when it is the larger of the two.
        //
        //  - a stored override (what the person dragged) wins over the column's declared width
        //  - a column with neither is a stretch column: it shares whatever room is left over
        //  - every column is held at or above its floor, stretch columns included - so a table
        //    squeezed past its floors scrolls horizontally rather than crushing its columns,
        //    because a floor that can be violated is not a floor
        //
        // Pure, and the table's own state: declaration never reads this frame's solve, so nothing
        // here is measured back out of the layout.
        float32_t _table_columns(const table_column_t *columns, uint32_t count, const table_column_width_t *stored, uint32_t stored_count, float32_t region, _table_column_layout_t *layout);
        void _table_ensure_lists(table_t *table);                                                                  // the allocator and the two lists, on first use
        float32_t _table_stored_width(const table_column_width_t *stored, uint32_t stored_count, uint64_t column); // 0 when the person has not resized it
        void _table_store_width(list_t<table_column_width_t> *stored, uint64_t column, float32_t width);           // the list's allocator must be set

        // ---- the dock's tree maths -------------------------------------------

        // The dock's pure tree maths - attach, detach, split, collapse, the rectangle solve,
        // the layout round trip - none of which draws, which is what lets tests/core
        // exercise a whole session of drops headlessly. Node indices are not stable across a
        // detach (an emptied leaf collapses its parent split and the freed slots are swapped
        // out); an operation that must keep pointing at a node hands `tracked` in and the
        // mutation rewrites it as slots move - which is how a drop detaches its panel first
        // and still splits the leaf it aimed at.
        void _dock_prepare(dock_t *dock);                                                                                                                                                         // seeds the lists' allocators and the root node
        int32_t _dock_panel_index(const dock_t &dock, uint64_t id);                                                                                                                               // -1 when the dock has never seen the id
        uint32_t _dock_panel_ensure(dock_t *dock, uint64_t id);                                                                                                                                   // the panel's index, creating an undocked record on first sight
        uint32_t _dock_first_leaf(const dock_t &dock, uint32_t node);                                                                                                                             // walks `first` children down to a leaf
        bool _dock_copy_text(char *buffer, size_t capacity, const char *text);                                                                                                                    // a panel's text into its room, cut at a codepoint with an ellipsis past it; true where it cut
        void _dock_panel_name(const dock_panel_t &record, char *buffer, size_t capacity);                                                                                                         // "label — detail", or the label alone
        uint32_t _dock_leaf_tabs(const dock_t &dock, uint32_t node);                                                                                                                              // how many docked panels the leaf holds
        void _dock_attach(dock_t *dock, uint64_t id, uint32_t node, int32_t before_panel);                                                                                                        // dock the panel as a tab: before the panel at that index in dock->panels, -1 = last
        void _dock_place(dock_t *dock, uint64_t id);                                                                                                                                              // a panel's *first* dock: where place_panel or move_panel_beside asked - a panel on its way named there docked first - else the end of the first leaf's bar
        bool _dock_detach(dock_t *dock, uint64_t id, uint32_t *tracked);                                                                                                                          // undock; an emptied leaf that is no root collapses its parent split, a floating space's emptied root goes with its space (false: it was not docked)
        uint32_t _dock_split(dock_t *dock, uint32_t node, split_axis_t axis, bool new_first, float32_t ratio);                                                                                    // the node's content becomes one child, a new empty leaf the other; returns the new leaf
        void _dock_solve(dock_t *dock, vector2_t region_minimum, vector2_t region_maximum, float32_t divider, float32_t top_bar, float32_t lower_bar, float32_t minimum_size, uint32_t root = 0); // writes the rectangles of every node of the space whose root that is (all sizes in the same units); a leaf's bar is `top_bar` tall along the top edge and `lower_bar` below another
        uint32_t _dock_root_of(const dock_t &dock, uint32_t node);                                                                                                                                // up its parents to the one that is its own: the root of the space it is in
        int32_t _dock_space_index(const dock_t &dock, uint64_t id);                                                                                                                               // a space by its id: its index in `spaces`, -1 where none stands
        // **A bar along the dockspace's top edge**: a leaf that is the second half of no
        // split into rows, at any depth - asked of the tree and never of a rectangle. The one
        // definition, asked by the solve for a bar's height and by the bar for whether its empty
        // space drags the window.
        bool _dock_along_top(const dock_t &dock, uint32_t node);
        // **A tab's drag is a payload**: the tab is a `drag_source` of this
        // flavour - the dock's identity and the panel's id, a move - and the dockspace's shell
        // its `drop_target`, so the drag outlives the tab's element, Escape cancels it, the core
        // draws its image, and it crosses windows by the road every payload
        // takes. The process's own: under OWN_FORMAT_PREFIX, so never offered to another
        // application nor taken from one, and taken by no pattern but its own name - a trash
        // inside a panel does not take a tab. **The dock's identity is its `dock_t`'s address**:
        // the shell's id is seeded per window, and one dock across windows
        // is one identity. A shell takes only its own dock's tabs, asked of the bytes.
        inline constexpr application::format_name_t DOCK_FORMAT = application::own_format("dock");
        // **The id the dock keeps for the ghost of a torn-out panel**: the record
        // holding that panel's place while its tab's drag is in flight. A panel's id is the app's,
        // nonzero and never this (begin_panel refuses it).
        inline constexpr uint64_t DOCK_GHOST = UINT64_MAX;
        struct _dock_payload_t
        {
            uint64_t dock;  // the dock_t's address
            uint64_t panel; // the panel's id
        };
        float32_t _dock_bar_height(const dock_t &dock, uint32_t node, float32_t top_bar, float32_t lower_bar); // the leaf's bar: `top_bar` along the top edge, else `lower_bar`
        // A bar's tabs, derived from that bar's own height - one function, so a bar below another
        // draws its tabs, their slant and their corners at its height and never at the top bar's:
        // `tab_height` where it is set and less than the bar, else the bar's height; the angled
        // shape's slant and the corner radius from the height that comes out.
        struct _dock_tabs_t
        {
            float32_t height;
            float32_t slant;  // the horizontal run of an angled tab's sides; 0 for a rectangle
            float32_t radius; // the tabs' two top corners
        };
        _dock_tabs_t _dock_tabs(float32_t bar_height, float32_t tab_height, bool angled, float32_t corner_radius);
        // **The system buttons are the dock's to clear, as `begin_titlebar`'s are**.
        // In a `titlebar` dockspace the one bar standing at its window's top-left corner
        // keeps the system buttons' room (`titlebar_metrics().left_inset`) before anything on it, and
        // the one at the top-right corner keeps `right_inset` after everything on it; no other bar
        // moves. Where the bar has no leading content its tabs begin at the larger of `tabs_offset`
        // and the inset, as a titlebar's content begins at the larger of its padding and the inset;
        // where it has some, that content begins past the inset and `tabs_offset` stays the gap
        // after it. The same on the trailing side. `bar` and `window` in the window's points, the
        // bar's rectangle the solve's, at its own corner within half a point.
        struct _dock_bar_room_t
        {
            float32_t leading_edge;  // from the bar's leading edge to its leading content, or to the first tab where there is none
            float32_t leading_gap;   // from the leading content to the first tab
            float32_t trailing_gap;  // from the tabs' row to the trailing content
            float32_t trailing_edge; // from the trailing content, or from the tabs' row where there is none, to the bar's far edge
        };
        _dock_bar_room_t _dock_bar_room(rectangle_t bar, vector2_t window, const application::titlebar_metrics_t &metrics, bool titlebar, float32_t tabs_offset,
                                        float32_t tabs_offset_trailing, bool leading, bool trailing);

        // ---- the property grid's state ---------------------------------------

        void _properties_ensure_lists(properties_t *properties); // the allocator and the list, on first use
        // Collapse honouring the grid's default. With collapsed_by_default the list holds what was
        // EXPANDED, so membership means the opposite - these two are the only places that know it,
        // exactly as the tree's expansion works.
        bool _property_group_is_collapsed(const properties_t &properties, uint64_t key);
        void _property_group_write_collapsed(properties_t *properties, uint64_t key, bool collapsed);

        using namespace pyco; // color_t, vector2_t, rectangle_t: the enclosing namespace, spelled out for a reader

        // The resolved metrics a control is drawn from, read once per call. The theme's
        // fields are "0 means the default" (theme_t), and the default of one is derived from
        // another - control_height from the font size, control_height_small from
        // control_height - so every component would repeat the same three branches. This is
        // that resolution in one place, in points.
        struct _metrics_t
        {
            float32_t font_size;
            float32_t heading_size;
            float32_t control_height; // for the scope's control size
            float32_t corner_radius;
            float32_t corner_radius_large;
            float32_t border_width; // the focus ring is not here: the core draws it, and a component never does
            float32_t padding_x;
            float32_t spacing_x;
            float32_t spacing_y;
        };
        _metrics_t _metrics(builder_t builder);
        // A polyline drawn as dashes `on` long and gaps `off` long, in the buffer's points: the
        // renderer has no dash pattern (text.cpp). A point that is not finite is a gap.
        void _stroke_dashed(render_buffer_t buffer, const vector2_t *points, uint32_t count, const stroke_t &stroke, float32_t on, float32_t off);
        // **A thing being dragged, drawn where it was while the drag is in flight**: a tile among
        // those dragged, a torn-out tab's held place - one fade for both.
        constexpr float32_t DRAG_SOURCE_OPACITY = 0.4f;
        // The color sample a field's leading slot draws: the checkerboard under it when the color
        // is not opaque, the color over that, and the border round it. Shared with the color
        // field's channel run, which draws the same sample as the segment that opens the picker.
        void _swatch(builder_t builder, render_buffer_t buffer, float32_t size, color_t color, color_t border, float32_t radius, float32_t alpha);
        // ...and a sample that claims no color: the plate's frame and nothing in it. A mixed
        // selection's, where drawing any fill - black, or the checkerboard - states a color.
        void _swatch_empty(render_buffer_t buffer, float32_t size, color_t border, float32_t radius, float32_t alpha);
        // The checkerboard a translucent color is read against, over `box` in `square`-point
        // cells: the core's checkerboard_paint, one record, in CHECKERBOARD_LIGHT and
        // CHECKERBOARD_DARK - so the color picker's strips and swatches, a field's swatch and a
        // gradient's ramp and stops are all read against the library's one checkerboard. `alpha`
        // fades it with a dimmed control, `radius` rounds it with the box it sits in, and the box
        // is its clip - its edge is the box's exactly, on the grid or not, so a translucent shape
        // drawn over it with the same box never shows the page or the pattern past its own edge.
        void _checkerboard(builder_t builder, render_buffer_t buffer, rectangle_t box, float32_t square, corners_t radius, float32_t alpha = 1.0f);
        float32_t _resolved_control_height(builder_t builder, control_size_t size); // the theme's height for a size, both defaults applied

        // What a control's face is painted with in one state. Every fill is a paint rather
        // than a color so a named style (theme_style) can put a gradient or a nine-slice
        // skin in the same slot without the component knowing.
        struct _face_t
        {
            paint_t fill;
            paint_t border; // unset = none
            paint_t label;  // the text and icon color: what the control folds into its scope
        };
        _face_t _button_face(const theme_t &theme, button_kind_t kind, control_state_t state);
        // The same, blended across the states this element has recently been in, so a button ramps
        // into its hover fill instead of switching to it. One call per control, and with motion off
        // it is exactly _button_face of the state - which is what keeps every golden page still.
        _face_t _animated_button_face(builder_t builder, uint64_t id, button_kind_t kind, control_state_t state);
        // The general shape of that, for a control whose look is not a button's: a value per state
        // through the core's weights. `by_state` is CONTROL_STATE_COUNT long, indexed the same way.
        _face_t _blend_faces(const state_blend_t &blend, const _face_t *by_state);
        color_t _state_color(builder_t builder, uint64_t id, control_state_t state, const color_t *by_state);
        // The common shape of that: a fill that is one color at rest, another hovered and another
        // pressed, with `focused` reading as rest and `disabled` as whatever the caller passes for
        // it. A control whose mapping is not this triple builds the array itself and calls the one
        // above; nothing here decides what a control looks like, only how it gets between two of
        // its looks.
        color_t _state_fill(builder_t builder, uint64_t id, control_state_t state, color_t rest, color_t hovered, color_t active, color_t disabled = {});
        // Black or white over a fill, by its luminance: a status color is the app's or the
        // theme file's and there is no token that is guaranteed to read on it.
        color_t _contrast_text(color_t fill);
        float32_t _disabled_alpha(); // what a disabled fill keeps of its color
        // What a glyph's own color keeps where the glyph is secondary - a tinted toolbar glyph disabled, a tree row's
        // icon dimmed: the color stays, saying what it says, and reads as secondary as a muted label beside it does.
        constexpr float32_t SECONDARY_GLYPH_ALPHA = 0.5f;
        color_t _fade(color_t color, float32_t alpha); // a color at a fraction of its own alpha

        // A label carries the id: everything before "##" is drawn, the whole string names the
        // control. The visible half is a slice of the caller's string when there is no marker,
        // and a copy in the builder's arena when there is.
        const char *_visible_label(builder_t builder, const char *label);

        // **A label read by the library's one rule**. With no `id`, a label is a name and a text at once:
        // what is before "##" is drawn and is its accessible name, and the whole string names the control, `key` after
        // it. With an `id` - the programmer's own name for the control - the label is a text only, a person's: drawn
        // whole, never cut at "##", its accessible name whole, and naming nothing; the control is `id` and `key`.
        // Nothing is copied past the label's own zero; only a cut half is copied, into the builder's arena, as before.
        struct _label_t
        {
            const char *visible; // what is drawn: "" for none
            const char *id;      // the element's box_t::id
            uint64_t key;        // the element's box_t::key
            const char *name;    // the accessible name, and a tooltip made from the label
        };
        _label_t _label(builder_t builder, const char *label, const char *id, uint64_t key = 0);

        // Should a control declared here be a tab stop? Not while it is disabled, and not in a
        // layer that left the keyboard where it was: a control that took focus inside a combo
        // field's list or a date field's calendar would take it from the field, and a field
        // that has lost the keyboard closes its picker - so the press would close the layer and
        // the release would land on nothing. In the frame, and in a layer that took the
        // keyboard (a menu, a modal), a control is a tab stop as it is in every desktop
        // toolkit: the ring shows for a keyboard user only, and a focused item already
        // activates on Enter and Space.
        bool _control_tab_stop(builder_t builder, bool disabled);

        // ---- the cursor a control asks for ---------------------------------------------------
        // It says what the thing under the pointer *is*, so the library speaks one language
        // about it. The hand (`pointer`) wherever a press acts: every button, in the frame and
        // on every strip, a check, a radio, a toggle, a link, a dropdown's frame, a slider, a
        // calendar day, a palette swatch. The caret (`text`) only where typing lands, which is
        // why a combo field has one and a dropdown does not. And the axis a thing moves on
        // where a gesture has no target to point at - a number field's scrub (`resize_ew`) and
        // a pane's divider. A disabled control needs no test for any of this: the hit test
        // skips it, so the answer is whatever lies behind it. A read-only one is still hot and
        // asks for the arrow itself.

        constexpr const char *FIELD_MIXED_TEXT = "\xe2\x80\x94"; // an em dash: a multi-selection whose values differ, in every field that has one

        // Case-insensitive **subsequence**: "tex" matches "Text and layout". The one filter rule
        // in the library - a combo field's list, a tree, a table, a property grid - so that
        // typing means the same thing wherever a list narrows as it is typed into. An empty
        // filter matches everything. Defined in lists.cpp with the rest of what the list-shaped
        // components share.
        bool _label_matches(const char *label, const char *filter);
        // What orders a completion list is text::fuzzy_score (pyco_base.h), the same subsequence rule `_label_matches`
        // answers yes or no with - a score and a match are the same question asked twice, so the two agreeing is an
        // invariant the tests hold them to.

        // "The caller said nothing about this extent": every field of extent_t{} by name -
        // fit(200) is still a fit with a floor and it is the caller's - never a memcmp, which
        // would compare the padding too.
        bool _extent_unset(const extent_t &extent);

        // ---- dropped text ------------------------------------------------------------------
        // What an element that takes typing takes from a drag: text, as a paste at the point it
        // is let go on. **UTF-8 by name** - application::FORMAT_TEXT, the
        // library's word for text - and no other: the bytes go into a UTF-8 buffer as they are,
        // and a pattern with no parameters would take `text/plain;charset=utf-16` and insert it
        // as if it were. Taken as a copy and as nothing else - a paste leaves its source alone,
        // so a source that offers only a move is refused. One table for the editing element and
        // for the code editor's view, which are the two that take it.
        inline constexpr const char *const TEXT_DROP_FORMATS[] = {application::FORMAT_TEXT};

        // ---- the editing element -----------------------------------------------------------
        // What every text-taking control is built on: a text field's value, a text area, the
        // tag input's entry. It is one item - focusable, tab-stoppable, taking an OS text input
        // session - that draws its own line: the selection behind it, the glyphs, the IME's
        // preedit underlined, the caret blinking on top, scrolled so the caret is inside the
        // element. The value is the caller's byte array and nothing here allocates for it.
        //
        // The editing state (a text::editor_t and its line cache) lives in the state store
        // under the element's id and **only while the element has the keyboard**: an unfocused
        // field is its text, drawn, and costs nothing. Focus arriving loads the caller's array
        // into a fresh editor and records an undo mark; focus leaving commits and releases it.
        // A change the caller makes behind the element's back is noticed and reloaded, so a
        // value driven from elsewhere while the field is focused still shows.
        //
        // The frame around it draws the focused look (the border in `focus_ring`), which is
        // why the item asks for no focus ring of its own: a ring around the value alone,
        // inside a field's frame, is not what a field looks like anywhere.
        //
        // The element is **always a tab stop**, unlike every other control (_control_tab_stop),
        // because a field that could not be typed into would not be a field. That has one
        // consequence worth knowing before writing a picker: a layer that closes when the field
        // that opened it loses the keyboard - a combo field's list, a date field's calendar, a
        // list of times - must contain no text-taking element, or a press on it closes the layer
        // and the release lands on nothing. A layer that does not close that way (a color
        // field's panel, whose hex and channel fields are meant to be typed in) may.
        //
        // Padding is the frame's, never the element's: `overflow` clips what is drawn to the
        // element's own rectangle, so text scrolled sideways stops exactly where the value
        // area does rather than under the frame's padding.
        //
        // `multi_line` is a text area, and it is a different element: a scroll container that
        // takes the keyboard, with one child sized to the whole content and the lines drawn
        // into *that*. The core then owns the scrolling - the wheel, the thumbs, the offset
        // in the store, the clip - and a line is drawn at its place in the content rather
        // than at a place the component worked out from an offset. The one thing left to the
        // element is putting the caret back in view, which is `set_scroll_offset`. A single
        // line still scrolls itself: a field must not grow a scrollbar, and its offset is one
        // number that follows the caret.
        struct _editing_options_t
        {
            const char *placeholder; // in text_muted while the value is empty
            extent_t width;          // {} -> grow()
            extent_t height;         // {} -> the line height of the resolved face and size
            bool read_only;          // focusable, selectable, copyable, not editable
            bool password;           // bullets instead of glyphs, one per grapheme; an IME's preedit is not shown in one
            // **A stand-in for a value the person has not been shown** - a multi-selection's em
            // dash, the caller's array holding one of the selection's several values - drawn in
            // place of the value while the element does not have the keyboard. Two things follow
            // from what it is, and neither is true of a placeholder: the keyboard arrives with the
            // whole value selected, a press included (the person pressed on the stand-in, not on
            // characters they never saw); and **an edit made over one is a change whatever it
            // leaves** - the very value the array holds, typed or pasted over it, is the edit that
            // makes the selection's values one - which is what `_editing_result_t::changed` asks
            // it for. So it is for that and for nothing else: a text to show an empty or an idle
            // element is `placeholder`.
            const char *idle_text;
            bool select_all_on_focus;
            // The element takes no dropped text. Every editing element takes a text drag let go
            // on it as a paste at that point unless its host says this: a
            // number field does, since a number dragged from somewhere is the person's to type.
            bool no_text_drop;
            // Where the caret goes on the frame the element takes the keyboard, in bytes, when
            // `select_all_on_focus` is off - clamped to the value's length. The default 0 means
            // "the end", which is what every caller but one wants and what the element has always
            // done. The one is the grid's cell editor opened by a **double click**: the caret goes
            // where the click landed, and that byte is known only to the thing that took the press
            // - the element the press would have placed it in does not exist yet.
            uint32_t initial_caret;
            uint32_t maximum_length;     // bytes the value may hold, the terminator excluded; 0 -> capacity - 1
            pyco::text::filter_t filter; // what an insertion has to pass: a number field's digits, a hex field's case
            bool multi_line;             // a text area: newlines are text, the element scrolls, and it is as tall as it was given
            bool wrap;                   // multi_line: wrap long lines instead of scrolling sideways
            bool tab_indents;            // multi_line: Tab inserts one indent rather than moving focus to the next control
            // multi_line: the command key and Enter (keypad Enter too) is declared and is `submitted`, consumed - no
            // newline, nothing handed back. A text area's alone: declared in every multi-line element, the chord would be
            // taken from whatever around it declares the same (a grid cell's host, an app's own).
            bool submits;
            role_t role;       // unset -> text_field
            const char *label; // accessibility, when nothing drawn names it
            // Chords the element declares but must not act on, however the keymap binds them:
            // they arrive in `unhandled` instead. A combo field owns Up and Down because they
            // walk its list, and Escape while that list is open because it closes it - and in
            // a single-line editor Up and Down are Home and End, so without this they would be
            // taken. Declared all the same, or they would route past the element to spatial
            // navigation.
            const chord_t *reserved;
            uint32_t reserved_count;
            // Chords the element leaves alone (`text_field_options_t::passed`): never declared, from whichever source
            // would have declared them - the keymap, Escape while edited, `extra_bindings`, `reserved` - so they route
            // on to the ancestors. At most EDIT_PASSED_CHORDS are read.
            const chord_t *passed;
            uint32_t passed_count;
            // Chords bound to an editing command **before** the platform keymap is consulted.
            // The other half of `reserved`: a host that takes a chord away from the editing has
            // to be able to put that chord's *function* somewhere else, or the function is simply
            // gone. The grid's cell editor is the case - it reserves Enter to commit the cell,
            // which leaves a cell with no way to hold two lines, and Alt+Enter is what every
            // spreadsheet spells that. Here rather than in the text keymap because it is this
            // host's rule: binding Alt+Enter globally would take it from an app that wanted it in
            // a code editor, where nothing in pyco base uses it.
            const pyco::text::binding_t *extra_bindings;
            uint32_t extra_count;
            source_t source; //
        };
        struct _editing_result_t
        {
            item_t item;
            // The caller's array was rewritten this frame - or, where the element stands in for a
            // value the person was never shown (`idle_text`), its text was edited this frame,
            // whatever the edit left. An edit is the person's own command changing the text:
            // typed, pasted, dropped, cut, deleted, undone, redone. Not Escape, which puts back and
            // is `cancelled`; not the caller's own value taken in behind the element.
            bool changed;
            bool committed;   // Enter, or focus left after an edit
            bool submitted;   // `submits`: the command key and Enter, which inserted nothing
            bool cancelled;   // Escape: the value the edit began with is back
            bool activated;   // it took the keyboard this frame
            bool deactivated; // it lost the keyboard this frame, edited or not
            // The chords routed here that the editing did not consume - the rule the editing
            // core already has: apply() returning false means the command did nothing, so the
            // key is not the editor's. Backspace at the start of an empty entry is how a tag
            // input takes the last chip back. By value: a frame delivers a handful of chords
            // at most, and a pointer would have to outlive the call that filled it.
            key_event_t unhandled[8];
            uint32_t unhandled_count;
        };
        _editing_result_t _editing(builder_t builder, const char *name, uint64_t key, char *text, size_t capacity, const _editing_options_t &options);

        // What every element that draws a caret over text shares with the editing element - the
        // code editor's view is the second of them, and neither may keep a second copy of these
        // rules. The blink is measured from the last time the caret *moved*, so typing never
        // blinks mid-word and every caret on screen blinks together; a band is a byte range of
        // one paragraph drawn as it is drawn, one per visual line it spans, filled for a
        // selection and ruled along its bottom for a preedit - with a selected hard break shown
        // as a short block past the end of its line, which is what says the newline is selected.
        constexpr float32_t CARET_WIDTH = 1.0f;           // points: a device hairline is too thin to find on a Retina display
        constexpr float32_t UNDERLINE_WIDTH = 1.0f;       // points: the preedit's rule
        constexpr float32_t SELECTION_BREAK_WIDTH = 4.0f; // points of block a selected line break shows as
        constexpr float64_t BLINK_PERIOD = 1.06;          // seconds, the platform's: the caret shows for the first half of it
        // **What a caret shows and what it asks are one function**: called by
        // every caret the two editing hosts draw for the keyboard, and by nothing else - a
        // read-only value and a mark a held text drag draws are not it. False in a window
        // without the focus, asking nothing; else whether the caret shows in this frame, with
        // the frame of its next flip asked for. `moved_at` is when the caret last moved.
        bool _caret_drawn(builder_t builder, float64_t moved_at, source_t source);
        // **The paint a text selection takes, and the one place it is decided**: `selection`
        // exactly where a caret is drawn - its element holds the keyboard and its window has the
        // focus - and `selection_inactive` everywhere else, a token left unset reading as `selection`.
        // Asked by the editing element, the code view's rows and its minimap's marks alike.
        color_t _selection_color(builder_t builder, bool holds_keyboard);
        // `ends_at_break`: the text this paragraph holds is followed by a newline the paragraph
        // itself does not contain - which is every line of a code view, laid out on its own. A
        // paragraph that holds its own breaks (the text area's) says so with `line_t::hard_break`
        // and leaves this false.
        pyco::text::filter_t _number_filter(bool whole); // a number field's filter - digits and a sign, and a decimal's point and exponent unless `whole` - for a case
        void _draw_text_bands(render_buffer_t buffer, const pyco::text::paragraph_t &paragraph, uint32_t from, uint32_t to, float32_t top, float32_t scale, color_t color, bool underline,
                              bool ends_at_break = false);
        // ... and the bands alone, in points, for a caller that paints them its own way - the code
        // view's grounds, a box among them. `out` holds a band per visual line.
        uint32_t _text_bands(const pyco::text::paragraph_t &paragraph, uint32_t from, uint32_t to, float32_t top, float32_t scale, bool underline, bool ends_at_break, rectangle_t *out);

        // The line box of the face and size a value would be drawn in, in points: what a text
        // area's rows are counted in and what a field's height is measured against.
        float32_t _editing_line_height(builder_t builder);
        // The rows a value takes at the width the element had last frame, wrapping included:
        // what a text area that grows with its content asks before it declares the frame the
        // value goes in. `value_id` is the element's - child_id from the field's - because
        // this is asked outside the frame, where id(builder, "value") would answer about a
        // different element. Laid out exactly as the element lays it out, so the rows counted
        // are the rows drawn.
        uint32_t _editing_rows(builder_t builder, uint64_t value_id, const char *text, const _editing_options_t &options);
        // Points a horizontal thumb would take from the rows. The core's tracks are drawn over
        // the far edges of the content rather than beside it, so an area whose lines run past
        // its width is that much taller and keeps the rows it was asked for whole. 0 while
        // there is nothing to scroll sideways.
        float32_t _editing_bar_height(builder_t builder, uint64_t value_id);

        // ---- numbers -------------------------------------------------------------------------
        // Everything the number field's four overloads differ by, resolved once so the work
        // over them is one function on a float64 - and shared with the sliders, which are the
        // same arithmetic pointed at a track instead of at a scrub.
        struct _number_shape_t
        {
            float64_t minimum, maximum;
            float64_t step;
            uint32_t decimals;
            bool bounded;
            bool whole; // an integer overload: the value never leaves the integers
        };
        _number_shape_t _number_shape(const number_field_options_t &options, bool whole);
        float64_t _number_settle(const _number_shape_t &shape, float64_t value);                       // whole, then clamped
        void _number_text(const _number_shape_t &shape, float64_t value, char *text, size_t capacity); // never snprintf: a German locale would write "1,5"
        // The element that takes the keyboard in a vector field's component, 0 the first: for what
        // stands outside the run and has to name one - the color field, whose channels are a vector
        // field, asking the keyboard for its first. Asked in the scope the vector field is declared
        // in, with the label and key it is declared by; the names are the vector field's own, said
        // beside the loop that gives them.
        uint64_t _vector_field_value_id(builder_t builder, const char *label, uint64_t key, uint32_t index);

        // ---- the field frame ---------------------------------------------------------------
        // What a press on a field's frame does - and so what the frame's cursor says. A field
        // is one control from its border in, so the answer is the same over its padding as
        // over the value inside it, and the padding press is made to do the same thing.
        enum class _field_gesture_t : uint32_t
        {
            types = 0, // the caret: typing lands in the value. Every text-taking field, and the default
            acts,      // the hand: a press opens or acts and nothing is typed - a dropdown
            scrubs,    // the axis: a press-and-drag changes the value - a number field, where a click still enters its editor
        };
        // One anatomy for every field: the frame in `surface` / `border` / `corner_radius`, its
        // leading decorations, the value, and the trailing decorations and controls. A field is
        // then only "what goes in the middle", which is what keeps a search field an option on
        // a text field rather than a control of its own.
        //
        // _field_begin declares the row (the frame and, after it, the label), the frame itself
        // and everything leading; the caller declares the value element named "value"; and
        // _field_end declares everything trailing, closes the frame, draws the label and closes
        // the row. The frame is the item: it carries the look, catches a press anywhere in its
        // padding and hands it to the value, and is `hovered` whenever the pointer is inside it.
        // The index of a built-in icon by name, for the components that draw one of their own -
        // a date field's calendar, a time field's clock. The set is committed beside the code, so
        // a name in it is never missing at runtime; a mistyped one answers 0.
        uint32_t _builtin_icon(const char *name);

        // The leading zone's highlight is a wash of the text color rather than a surface token,
        // because it has to read *inside an already hovered field*: the frame itself turns
        // `surface_hovered` when the pointer is anywhere in it, so a zone painted the same token
        // would be invisible exactly when a person is pointing at it. A wash steps over whatever
        // is beneath it on every preset, light or dark. Shared, because the color field's channel
        // run composites the same zone by hand - a segment of a run rather than a child of a frame.
        constexpr float32_t LEADING_ZONE_HOVER = 0.09f;
        constexpr float32_t LEADING_ZONE_ACTIVE = 0.16f;

        struct _field_decorations_t
        {
            const shapes::figure_set_t *leading_set; // null = no icon
            uint32_t leading_icon;
            const char *leading_text;
            const shapes::figure_set_t *trailing_set;
            uint32_t trailing_icon;
            const char *trailing_text;
            const color_t *swatch; // a color sample in the leading slot, ahead of the icon; null = none. A pointer, because a color field's swatch may legitimately be fully transparent
            bool swatch_empty;     // the sample claims no color: its frame alone - a mixed selection's, where black or the checkerboard would each claim a color
            // A leading slot the caller draws itself, in the same square the swatch gets and into
            // that plate's own buffer: a curve field's thumbnail, a gradient field's ramp. The
            // third face the slot can wear beside the sample and the glyph, and it is here rather
            // than in the component because the slot's geometry - the square, the zone around it,
            // the padding that makes the zone reach the frame's edge - is the field's anatomy and
            // not something a component may measure for itself.
            void (*leading_draw)(render_buffer_t buffer, float32_t size, float32_t alpha, void *user_data);
            void *leading_user_data;
            // The leading slot is the **door** to the field's layer rather than a decoration:
            // whatever fills it - the color sample, the calendar glyph, the clock - sits in a
            // zone of its own, the frame's full height from its leading edge, that lights up
            // under the pointer and takes the press. A field that has one carries no chevron:
            // a second mark into the same layer only takes width from the value, and the thing
            // a person aims at is the picture of what is being chosen.
            bool leading_opens;
            const char *leading_label; // what that zone is called for a screen reader ("color", "calendar", "clock")
            bool clear_button;         // an x on the trailing edge, drawn only while `has_value`
            bool has_value;
            bool steppers; // a minus and a plus, one step each
            bool chevron;  // the disclosure mark of a field that opens a list
            bool browse;   // a folder on the trailing edge, outermost: a field whose value can be picked in the platform's dialog
            // What the **frame** takes from a drag, when the field takes one whole: a path field's
            // file, a reference field's asset. The core's highlight is then on the frame, with the
            // frame's own rounding. (A value that takes text is the editing element's own target,
            // inside this one - the walk gives each drag to the one that takes it.) Copied at
            // declaration; null = nothing.
            const drop_target_t *drop_target;
            color_t accent_line; // a strip down the leading edge - a vector field's axis; {} = none
            bool invalid;
            bool read_only;           // no hover fill: hovering implies "you can type here", and you cannot
            _field_gesture_t gesture; // what a press on the frame does, which is what the frame's cursor says
            bool disabled;            //
            float32_t padding_y;      // points above and below the value: 0 leaves the frame one row tall with the value centred in it, which is every field but a text area
            // The element that carries the keyboard, when it is not the frame's own `value` child.
            // A code field's is the *view* inside the editor it hosts, one level deeper, and the
            // frame's border draws for whatever actually has the keyboard rather than for the
            // shell in between. 0 = the usual child.
            uint64_t value_id;
            // **Toggles inside the trailing edge** (public as `field_toggle_t`): a search field's match case and whole
            // word, as small squares of a word's letters that light while on. Up to FIELD_TOGGLES, after the trailing icon
            // and before the steppers; each named by its id, its letters drawn, its tooltip shown on hover. Those pressed
            // are `_field_result_t::toggled`'s bits. A toggle's `chord` is the host's to read (`_field_toggle_chords`).
            const field_toggle_t *toggles;
            uint32_t toggle_count;
        };
        struct _field_t
        {
            item_t surface;    // the frame
            uint64_t value_id; // the element inside it that carries the keyboard
            control_state_t state;
            bool focused; // it has the keyboard, or a scope forces it: what the border draws
            float32_t height;
            const char *label;      // what is drawn of it, after the frame; null when nothing is
            bool leading_disclosed; // the leading zone was pressed this frame (leading_opens)
        };
        struct _field_result_t // what the trailing controls did this frame
        {
            bool cleared;
            bool disclosed;   // the chevron was pressed
            bool browsed;     // ... the folder
            int32_t stepped;  // -1 / +1 from the steppers
            uint32_t toggled; // a bit per trailing toggle pressed this frame, by its index: two pressed in one frame both answer, as two buttons would
        };
        _field_t _field_begin(builder_t builder, const _label_t &label, float32_t width, float32_t height, const _field_decorations_t &decorations, source_t source);
        // A field's toggles' chords, for its editing element: those set are added to `reserved` (room for FIELD_TOGGLES more
        // after `*count`), so the element declares them and hands them back unhandled, never as an edit - and the tooltips,
        // with each chord's name after its words, into `shown` (FIELD_TOGGLES of them), the toggles to draw.
        void _field_toggle_chords(builder_t builder, const field_toggle_t *toggles, uint32_t toggle_count, chord_t *reserved, uint32_t *count, field_toggle_t *shown);
        // ... and the bits of those an editing element handed back unhandled this frame, by index.
        uint32_t _field_toggles_chorded(const field_toggle_t *toggles, uint32_t toggle_count, const key_event_t *unhandled, uint32_t unhandled_count);
        // A path field's dialog, the two halves a case drives by hand since a headless run cannot
        // answer an OS dialog: the field's - an answer in flight for the field named, with no
        // dialog shown - and the dialog's, which is the callback `filesystem` would call.
        struct _path_browse_t;
        _path_browse_t *_path_field_browse(builder_t builder, uint64_t field);
        void _path_browse_answer(void *user_data, const char *const *paths, uint32_t count);
        _field_result_t _field_end(builder_t builder, const _field_t &field, const _field_decorations_t &decorations, source_t source);

        // **A field that asks for the keyboard as it appears** (`auto_focus` on its options): one
        // function, for every field that has the option. The keyboard is asked for on the first
        // frame the field is drawn - where the element that takes it, `value_id`, was not there
        // the frame before - so a field that goes away and comes back asks again, and one that
        // stays never asks twice: a person who pressed elsewhere is not pulled back. A disabled
        // field asks for nothing, and none stands waiting for the frame it is enabled in, since by
        // then it has been drawn. The reason is `keyboard` - a field that wants the keyboard as it
        // appears is somebody about to type - so the ring shows, a number field's scrub hands over
        // to its editor and a date's run puts its caret on its first part, as each does for Tab
        // arriving. Of two that ask in one frame the one declared last has it: `focus`'s own rule.
        // **`now`, the app's word** (`focus` on the options): asked this frame, drawn before or not, by the same rule.
        void _field_auto_focus(builder_t builder, uint64_t value_id, bool wanted, bool now, bool disabled);

        // **A value that is not text, typed as text** - a color's hex, a number - and the one
        // rule every such field has: the text is the person's while the element has the keyboard
        // and nobody else moved the value; it is printed from the value where the element has no
        // keyboard, or the value is not the one this field last left; the value is written where
        // the text **changed** and reads as one; and Escape puts back the value the keyboard
        // found - the value, to the bit, and not its printing.
        //
        // It stands where a field calls `_editing(builder, "value", ...)`, between `_field_begin`
        // and `_field_end`, and declares that element itself. The text is its own, kept in the
        // store under `value_id` - the caller's `_field_t::value_id`, the element's own id, so the
        // entry lives exactly while there is an element. That is the whole of why: an array
        // re-made from the value every frame is, to the editing element, the caller changing the
        // value behind it on every frame the text is not the value's own printing - a half-typed
        // hex, a short form - and the element then takes "theirs" and the typing is gone.
        //
        // The value is **bytes**: compared, kept and put back as `size` of them, so `value` has to
        // be the whole value with no padding in it (a float64, a color's four floats - `memcmp`
        // on a struct reads its padding too). Bytes and not `==` on purpose: a NaN is then the
        // value it was last frame, where under `==` it never is and its field would be printed
        // over on every frame; and a -0 set where a +0 stood is another value, as its printing is.
        //
        // **The frame after this field wrote the value, the value handed in is that write as its
        // caller holds it.** A caller seldom keeps what it is handed: a float32 behind a float64
        // field keeps the nearest float32, an integer its clamp, a percent of a fraction the
        // fraction's nearest float times a hundred, and an app with a rule of its own whatever
        // that rule made of it - a snap, a clamp, a refusal. None of those is somebody else
        // setting the value, and the conversion is the caller's to know and not this function's,
        // so it is learned by reading it back: where the last call **wrote** - left other bytes
        // than it found, by a text that read as a value or by Escape; a text read to the same
        // bytes wrote nothing - the bytes handed in now are taken as the field's own. They become
        // the ones it last left, nothing is printed, and what Escape goes back to **does not
        // move**: it is the value the keyboard found, and the field's own write read back is not
        // that. (Read as somebody else's, as it was, the field printed its own number over the
        // typing on every key: "12.5" typed into a percent of a fraction came out 1.0, and "0.15"
        // could be typed into no float32 field at all.) So where the caller keeps another number
        // than was typed, the text stays the person's while the element has the keyboard and reads
        // what the caller kept once it has gone - what a field's own bounds have always done.
        //
        // **Its cost**: a write by somebody else that lands in that one frame is taken for the
        // field's own - not printed, and not what Escape goes back to. A caller that itself sets
        // the value the field is over says so with `_typed_value_forget`, as the number field does
        // after a step.
        constexpr uint32_t TYPED_VALUE_TEXT = 64; // bytes of text a typed value may be, the terminator among them
        constexpr uint32_t TYPED_VALUE_SIZE = 16; // bytes of the largest value: a color
        struct _typed_value_t
        {
            void *value; // the caller's own value, where the caller keeps it
            size_t size; // its bytes, at most TYPED_VALUE_SIZE
            // The value as text, terminated, into `capacity` bytes.
            void (*print)(const void *value, char *text, size_t capacity, void *user_data);
            // The text as a value: false where it is none (yet), and then nothing was written.
            // `value` is a copy of the caller's on the way in and the value the text means on the
            // way out - read **and settled**, by the caller's own rule: a number's clamp and
            // rounding, the alpha a six-digit hex says nothing about and so leaves as it came.
            bool (*parse)(const char *text, void *value, void *user_data);
            void *user_data;
        };
        struct _typed_result_t
        {
            _editing_result_t typed; // the element's own answer
            bool changed;            // this call wrote another value: a text that changed and read as one, or Escape putting one back
        };
        // `editing` is the caller's whole: its filter, its cap, read-only, the stand-in for a
        // mixed selection. Nothing is added to it here.
        _typed_result_t _typed_value(builder_t builder, uint64_t value_id, const _typed_value_t &value, const _editing_options_t &editing);
        // The entry under `value_id` given back (`release_state`: dropped when the frame ends), so
        // the next call finds none and prints the value as it then stands - with whatever its
        // caller's print is by then - and takes it as what Escape goes back to. For a caller that
        // set the value itself, and for one whose element was somebody else's until now: a number
        // field's editor taking over from its scrub, an entry of an earlier visit still there
        // because both halves declare the one element.
        void _typed_value_forget(builder_t builder, uint64_t value_id);

        // ---- a tooltip's dwell --------------------------------------------------
        // The one dwell both families' tooltips wait on, each under its own state kind (a
        // registration of `_tooltip_dwell_t`, `while_declared`) and its own delay. It is measured
        // against `hovered`, not `hot` - a composite control is hovered while an item inside it is
        // the hot one - and until the delay is reached it asks for the frame it is reached in. A
        // forced `hovered` shows one at once, with no pointer and no clock: a headless picture's
        // only way to have one. **A press puts it away until the pointer leaves**: a press of any
        // button the anchor takes, or its activation from the keyboard, while the pointer is on it
        // - a control just used has said what it is, and a tooltip coming back over the menu it
        // opened was in the way.
        struct _tooltip_dwell_t
        {
            float64_t since; // the frame time the pointer arrived
            bool hovering;   // ... and whether it is still there, since a frame time may itself be 0
            bool put_away;   // pressed or activated with the pointer on it: no tooltip until the pointer leaves
        };
        bool _tooltip_dwell(builder_t builder, uint64_t anchor, const item_t &anchored, state_kind_t kind, float64_t delay, source_t source);

        // ---- popups ------------------------------------------------------------------------
        // A menu row for a layer that left the keyboard where it was, with its cursor driven
        // from outside. A menu takes focus and the arrows walk its tab stops, so `menu_item`
        // needs nothing; a combo field's list, a picker's presets and a list of times leave the
        // keyboard in the field, so these rows are **not** tab stops - one that took focus
        // would take it from the field, and a field that has lost the keyboard closes its
        // picker, which would close the layer on the press and leave the release nothing to
        // land on.
        bool _menu_row(builder_t builder, const char *label, bool selected, bool highlighted, source_t source);
        // The box a floating layer of either kind is declared with: the raised, outlined,
        // rounded, scrolling sheet a popup and a picker's panel share. `minimum_width` is a least
        // width of the layer's own, in its points - a picker's panel - and 0 = the widest row; a
        // list as wide as its control says `floating_options_t::no_narrower_than_anchor`, which
        // the solve applies in pixels.
        box_t _popup_box(builder_t builder, popup_kind_t kind, float32_t minimum_width);
        constexpr float32_t POPUP_GAP = 4.0f; // points between a control and the layer it opens
        // Scroll `container` so that `element` is inside it, and **only when it is not**: the
        // wheel and the thumb are the person's, and a view that scrolled itself back every
        // frame could not be read past its cursor. Both rectangles are last frame's, which is
        // exact because they were measured together; the write is live (set_scroll_offset), so
        // this frame's solve places the children with it.
        void _reveal_element(builder_t builder, uint64_t container, uint64_t element);

        // ---- the property row's label scrub --------------------------------------------------
        // A gesture offered by one element and taken by another: a property row's label
        // driving the number field in its value cell. The core re-keys the drag itself
        // (`item_options_t::drag_target`), so the two ends only have to find each other - and
        // they meet on the **value cell**, the one element both of them can name. The grid
        // marks the cell it opens; a control declared directly inside a marked cell answers
        // with the id of the element a scrub lands on; the row reads that answer on the next
        // frame and points its label's drag at it.
        //
        // One frame late, like every other item option the core reads from the frame before
        // the input it applies to, and stable because the id is: until the answer is in, the
        // label is not a drag source at all, so a press on a row nobody has drawn twice is an
        // ordinary press rather than a swallowed drag.
        void _mark_property_cell(builder_t builder, uint64_t cell_id, uint64_t row_id); // from the grid, on the cell it opens
        uint64_t _property_cell_scrub(builder_t builder, uint64_t cell_id);             // the answer, or 0 while there is none
        uint64_t _property_cell(builder_t builder);                                     // the marked cell this control is being declared in, 0 when it is not in one. Asked before the control opens any box of its own
        void _offer_scrub(builder_t builder, uint64_t cell_id, uint64_t value_id);      // the answer; 0 for a value that cannot be scrubbed after all
    } // namespace ui
} // namespace pyco
