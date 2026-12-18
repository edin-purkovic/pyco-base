// pyco_base/src/ui/components/tiles.cpp - the tile view: a virtualised, wrapping
// grid of tiles - a picture and a name each - which is what an asset browser is made of.
//
// **One virtual item that is the item and the scroll container at once** - the canvas's and the
// code view's construction. The columns come from this frame's width, which only the solve has, so
// the tiles are declared inside it (`_tile_declare`): on the first frame and on the frame of a
// resize the layout is already right. What that costs is where a tile's results are read: a tile
// is an item declared in the solve, and the event has gone back to the caller by then, so they are
// read at the top of the **next** call through `interaction`, which answers from that frame's
// resolve for an id whose element is not declared yet. Nothing is late by it - the resolve ran
// against the tree the last solve built, and the tiles asked about are exactly the ones that solve
// declared, which it wrote down for this (`_tile_state_t::declared`, the frame's own memory).
//
// **The geometry is arithmetic** (`_tile_geometry`): a cell is the picture's square over its
// label's lines, the same for every tile, so the place of a tile that is not on screen is a
// division - which the arrows, a reveal and the marquee all need of tiles that were never pulled.
// The ids are the caller's array, copied into the frame at the call; a label and a picture are
// asked only for what is drawn.
//
// Everything a list here shares is the lists' own (lists.cpp): the sorted id set, the selection
// rule a press resolves to, the type-ahead, and what a drag from a list carries.

#include "pyco_base.h"
#include "internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h> // qsort
#include <string.h>

namespace pyco
{
    namespace ui
    {
        constexpr const char *TILE_STATE_KIND = "ui.tile_view";
        constexpr const char *TILE_FRAME_KIND = "ui.tile_view.frame";
        constexpr float32_t TILE_PADDING = 6.0f;        // points inside a cell, round the picture and the label
        constexpr float32_t TILE_LABEL_GAP = 4.0f;      // between the picture and the label
        constexpr uint32_t TILE_LABEL_LINES = 2;        // the name's lines; the second is cut with an ellipsis where it runs on
        constexpr float32_t TILE_ICON_SHARE = 0.75f;    // of the square, for an icon: a line glyph drawn edge to edge reads as larger than the thumbnails beside it
        constexpr float32_t TILE_DIMMED_OPACITY = 0.5f; // tile_t::dimmed
        constexpr float32_t TILE_MARQUEE_WASH = 0.12f;  // of the marquee's own paint, inside its hairline

        // ---- the geometry ----------------------------------------------------------------------

        _tile_geometry_t _tile_geometry(float32_t width, uint32_t count, float32_t tile_size, float32_t line_height, float32_t label_width, bool details, float32_t inset)
        {
            _tile_geometry_t geometry = {};
            geometry.square = tile_size > 0.0f ? tile_size : TILE_SIZE;
            float32_t inner = maximum(geometry.square, label_width);
            float32_t label_height = line_height * (float32_t)(TILE_LABEL_LINES + (details ? 1u : 0u));
            geometry.cell_width = inner + 2.0f * TILE_PADDING;
            geometry.cell_height = TILE_PADDING + geometry.square + TILE_LABEL_GAP + label_height + TILE_PADDING;
            geometry.picture = {(geometry.cell_width - geometry.square) * 0.5f, TILE_PADDING, geometry.square, geometry.square};
            geometry.label = {TILE_PADDING, TILE_PADDING + geometry.square + TILE_LABEL_GAP, inner, label_height};
            geometry.line_height = line_height;
            geometry.details = details;
            // As many cells as the width holds with TILE_GAP between them, and the slack shared
            // out across the gaps: the first cell at the leading inset, the last one ending at the
            // trailing one, so a row is flush on both sides.
            float32_t room = maximum(width - 2.0f * inset, 0.0f);
            float32_t fits = floorf((room + TILE_GAP) / (geometry.cell_width + TILE_GAP));
            geometry.columns = fits >= 1.0f ? (uint32_t)fits : 1;
            geometry.left = inset;
            geometry.top = TILE_GAP;
            geometry.pitch_x = geometry.columns > 1 ? (room - geometry.cell_width) / (float32_t)(geometry.columns - 1) : geometry.cell_width + TILE_GAP;
            geometry.pitch_y = geometry.cell_height + TILE_GAP;
            geometry.rows = count ? (count + geometry.columns - 1) / geometry.columns : 0;
            geometry.content_height = geometry.rows ? (float64_t)TILE_GAP * 2.0 + (float64_t)geometry.rows * (float64_t)geometry.cell_height + (float64_t)(geometry.rows - 1) * (float64_t)TILE_GAP : 0.0;
            return geometry;
        }

        float64_t _tile_row_top(const _tile_geometry_t &geometry, uint32_t row)
        {
            return (float64_t)geometry.top + (float64_t)row * (float64_t)geometry.pitch_y; // float64: a hundred thousand tiles down, a float32 has lost the pixel
        }

        float32_t _tile_column_left(const _tile_geometry_t &geometry, uint32_t column)
        {
            return geometry.left + (float32_t)column * geometry.pitch_x;
        }

        // The rows and the columns a rectangle of the content can cross, each first and last
        // inclusive; false when it can cross none. A division, whatever the rectangle's size.
        bool _tile_span(const _tile_geometry_t &geometry, float64_t x0, float64_t y0, float64_t x1, float64_t y1, uint32_t *row_first, uint32_t *row_last, uint32_t *column_first, uint32_t *column_last)
        {
            if (!geometry.rows || !geometry.columns || !(geometry.pitch_x > 0.0f) || !(geometry.pitch_y > 0.0f))
            {
                return false;
            }
            float64_t row_low = floor((y0 - (float64_t)geometry.top) / (float64_t)geometry.pitch_y);
            float64_t row_high = floor((y1 - (float64_t)geometry.top) / (float64_t)geometry.pitch_y);
            float64_t column_low = floor((x0 - (float64_t)geometry.left) / (float64_t)geometry.pitch_x);
            float64_t column_high = floor((x1 - (float64_t)geometry.left) / (float64_t)geometry.pitch_x);
            if (row_high < 0.0 || column_high < 0.0 || row_low > (float64_t)(geometry.rows - 1) || column_low > (float64_t)(geometry.columns - 1))
            {
                return false;
            }
            *row_first = row_low > 0.0 ? (uint32_t)row_low : 0;
            *row_last = row_high < (float64_t)(geometry.rows - 1) ? (uint32_t)row_high : geometry.rows - 1;
            *column_first = column_low > 0.0 ? (uint32_t)column_low : 0;
            *column_last = column_high < (float64_t)(geometry.columns - 1) ? (uint32_t)column_high : geometry.columns - 1;
            return true;
        }

        // Whether a rectangle of the content crosses the cell at that row and column: its
        // picture's square, or its label's area - the cell's own two boxes, never a measured
        // string - and the gap between two tiles is neither.
        bool _tile_crossed(const _tile_geometry_t &geometry, uint32_t row, uint32_t column, float64_t x0, float64_t y0, float64_t x1, float64_t y1)
        {
            float64_t left = (float64_t)_tile_column_left(geometry, column);
            float64_t top = _tile_row_top(geometry, row);
            const rectangle_t boxes[2] = {geometry.picture, geometry.label};
            for (uint32_t box = 0; box < 2; box++)
            {
                float64_t box_left = left + (float64_t)boxes[box].x;
                float64_t box_top = top + (float64_t)boxes[box].y;
                if (x0 <= box_left + (float64_t)boxes[box].width && x1 >= box_left && y0 <= box_top + (float64_t)boxes[box].height && y1 >= box_top)
                {
                    return true;
                }
            }
            return false;
        }

        // ---- the caller's state ----------------------------------------------------------------

        static void _tile_ensure(tile_view_t *view)
        {
            if (!view->allocator)
            {
                view->allocator = allocator_default();
            }
            if (!view->selected.allocator)
            {
                view->selected.allocator = view->allocator;
            }
        }

        void clear_tile_view(tile_view_t *view)
        {
            if (!view)
            {
                return;
            }
            list_free(&view->selected);
            *view = {};
        }

        bool tile_view_selected(const tile_view_t &view, uint64_t id)
        {
            return _id_listed(view.selected.data, view.selected.length, id);
        }

        void tile_view_select(tile_view_t *view, uint64_t id, bool add)
        {
            if (!view || id == 0)
            {
                return;
            }
            _tile_ensure(view);
            if (!add)
            {
                view->selected.length = 0;
            }
            _id_set_listed(&view->selected, id, true);
            view->active = id;
            view->anchor = id;
        }

        void tile_view_deselect_all(tile_view_t *view)
        {
            if (view)
            {
                view->selected.length = 0;
            }
        }

        void tile_view_reveal(tile_view_t *view, uint64_t id)
        {
            if (view && id != 0)
            {
                view->_reveal = id;
                view->_reveal_requested = true;
            }
        }

        void tile_view_rename(tile_view_t *view, uint64_t id, const char *text)
        {
            if (!view || id == 0)
            {
                return;
            }
            view->rename_id = id;
            snprintf(view->rename_text, sizeof(view->rename_text), "%s", text ? text : "");
            view->_rename_focus = true;
        }

        // A tile's element is a box named "tile" and keyed by its id, one level under the view's:
        // this is the id that box gets, for the view reading a tile back and for an app asking
        // where one is.
        static uint64_t _tile_element(uint64_t view_id, uint64_t tile) { return child_id(view_id, "tile", tile); }

        uint64_t tile_view_id(builder_t builder, const tile_view_t &view, uint64_t tile)
        {
            // The struct is the identity, as a tree's and a table's is: one tile_view_t is one view.
            uint64_t view_id = id(builder, "tiles", (uint64_t)(uintptr_t)&view);
            return tile ? _tile_element(view_id, tile) : view_id;
        }

        // ---- what the view keeps that is not the caller's --------------------------------------

        struct _tile_declared_t // a tile the solve declared: who it is, and where in the ids it was found
        {
            uint64_t id;
            uint32_t index;
        };

        struct _tile_state_t
        {
            _list_typed_t typed; // the type-ahead word being built
            // A press on a tile that was already selected: left alone until its release, where it
            // does what the press would have done if it never became a drag.
            uint64_t pending;
            // The marquee: a point of the content it is anchored at, and whether Escape has ended
            // it with the button still down - the gesture goes on, held, and does nothing more.
            bool marquee;
            bool marquee_over;
            bool additive; // it adds to what was selected when it began (Shift, Command)
            float64_t anchor_x, anchor_y;
            // The selection a gesture on the background began with, taken at its press - before
            // a plain press clears - so Escape puts back what was selected before the gesture
            // and not the empty set its own press left. Owned: freed by the entry's release hook.
            uint64_t *before;
            uint32_t before_count;
            uint64_t before_active, before_anchor;
            bool before_taken; // said outright: a snapshot of nothing is one
            allocator_t *before_allocator;
            // What the rename field said inside the solve, after the event had gone back: told
            // by the next call.
            uint64_t renamed;
            bool rename_ended;
            // F2 with no door onto a label alone: the field's text is the tile's own, taken out
            // of this frame's pull of it in the solve.
            bool rename_unnamed;
        };

        static void _tile_before_drop(_tile_state_t *state)
        {
            if (state->before)
            {
                free(state->before_allocator, state->before, sizeof(uint64_t) * (size_t)state->before_count);
            }
            state->before = nullptr;
            state->before_count = 0;
            state->before_taken = false;
        }

        // **The room refused**: nothing is taken - `before_taken` stays false, so no marquee begins from this
        // press, which is the one reader of the snapshot - and it is said.
        static void _tile_before_take(_tile_state_t *state, const tile_view_t &view)
        {
            _tile_before_drop(state); // an entry written over gives back what it held
            state->before_allocator = view.allocator;
            if (view.selected.length)
            {
                state->before = allocate_array<uint64_t>(state->before_allocator, view.selected.length);
                if (!state->before)
                {
                    set_error("ui: tiles: the room to keep a selection of %u for a marquee was refused: no marquee begins", view.selected.length);
                    return;
                }
                state->before_count = view.selected.length;
                memcpy(state->before, view.selected.data, sizeof(uint64_t) * (size_t)state->before_count);
            }
            state->before_active = view.active;
            state->before_anchor = view.anchor;
            state->before_taken = true;
        }

        static void _tile_state_release(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data); // (value, user_data), in that order
            _tile_before_drop((_tile_state_t *)value);
        }

        static state_kind_t _tile_kind(context_t owner)
        {
            return register_state(owner, TILE_STATE_KIND, sizeof(_tile_state_t), alignof(_tile_state_t), state_lifetime_t::while_declared, _tile_state_release, nullptr);
        }

        // **What a frame of the view says to the frame after, and no state**:
        // pointers into the frame's own memory, a `frame` kind's. Every solve writes what it
        // declared, whatever the view's options, so kept in the view's own entry they were other
        // bytes every frame and a tile view never let its context rest - with no drag at all.
        struct _tile_frame_t
        {
            // The tiles the last solve declared, for this call to ask about: every call takes them
            // and puts null back, and only a solve that ran writes them.
            const _tile_declared_t *declared;
            uint32_t declared_count;
            // ... and that frame's record of what a drag from a tile carries (the lists'), which
            // is what the provider is asked out of: read once, the frame after.
            const _list_drag_t *carried;
        };

        static state_kind_t _tile_frame_kind(context_t owner)
        {
            return register_state(owner, TILE_FRAME_KIND, sizeof(_tile_frame_t), alignof(_tile_frame_t), state_lifetime_t::frame);
        }

        // ---- the selection ---------------------------------------------------------------------

        static int32_t _tile_place(const uint64_t *ids, uint32_t count, uint64_t id) // where an id stands in display order; -1 when it is not there
        {
            for (uint32_t index = 0; id != 0 && index < count; index++)
            {
                if (ids[index] == id)
                {
                    return (int32_t)index;
                }
            }
            return -1;
        }

        // Click semantics, shared by the pointer and the keyboard so a shift-arrow builds the
        // selection a shift-press does. The rule is the lists' (`_selection_press`); what is left
        // is its positions turned back into ids. The place of the anchor is looked for only when
        // a range asks for it.
        static void _tile_press(tile_view_t *view, const uint64_t *ids, uint32_t count, uint32_t index, bool additive, bool range, bool multiple_selection, tile_view_event_t *event)
        {
            int32_t anchor = range && multiple_selection ? _tile_place(ids, count, view->anchor ? view->anchor : view->active) : -1;
            _selection_press_t press = _selection_press(anchor, index, additive, range, multiple_selection);
            if (press.replace)
            {
                if (!_id_set_assign(&view->selected, ids + press.low, press.high - press.low + 1))
                {
                    return; // refused, and said: the press changes nothing - the selection, the cursor and the anchor as they were
                }
            }
            else if (press.toggle)
            {
                _id_set_listed(&view->selected, ids[press.low], !_id_listed(view->selected.data, view->selected.length, ids[press.low]));
            }
            view->active = ids[index]; // the cursor always follows the press
            if (press.set_anchor)
            {
                view->anchor = view->active;
            }
            event->selection_changed = true;
        }

        // ---- one frame's hand-over to the solve ------------------------------------------------

        struct _tile_pass_t
        {
            tile_view_t *view;
            const uint64_t *ids; // the frame's copy
            uint32_t count;
            tile_view_options_t options; // by value; its target and its formats are the frame's copies
            drop_target_t takes;
            _tile_state_t *state; // the store's copy for this frame: what the solve writes is applied at `end`
            _tile_frame_t *word;  // ... and the frame's word to the frame after, the same way
            uint64_t view_id;
            float32_t line_height;
            float32_t label_width;
            float32_t inset;
            _list_drag_t *carries; // a drag from a tile carries the app's formats: the frame's block every tile's record points at
            uint64_t dragged;      // the tile the drag in flight began on, out of the drag's own bytes; 0 = none of this view's
            const void *carried;   // ... and those bytes, which name every tile it carries: what "among those dragged" is asked of
            size_t carried_size;
            const char *const *announces; // what a tile's source announces: the lists' own format, then the app's
            bool flying;                  // ... and the drag is still in flight: the dragged tiles are drawn dimmed
            bool show_active;             // the keyboard is what is driving: the active tile is outlined
            uint64_t told;                // the tile this call told a drop on: declared in this frame wherever the window is; 0 = none
            bool marquee;                 // a rectangle to draw, in the content's space
            float64_t marquee_x0, marquee_y0, marquee_x1, marquee_y1;
            source_t source;
        };

        static void _tile_one(builder_t builder, _tile_pass_t *pass, const _tile_geometry_t &geometry, const viewport_t &viewport, uint32_t index)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            tile_view_t *view = pass->view;
            const tile_view_options_t &options = pass->options;
            source_t source = pass->source;
            uint64_t tile = pass->ids[index];
            tile_t shown = {};
            options.tile(options.user_data, index, tile, &shown);
            bool selected = _id_listed(view->selected.data, view->selected.length, tile);
            // The row and the column are this frame's, and the place in the viewport is taken in
            // float64 before it is narrowed: a row's top is a large number long before it is on screen.
            uint32_t row = index / geometry.columns;
            uint32_t column = index % geometry.columns;
            float32_t x = _tile_column_left(geometry, column);
            float32_t y = (float32_t)(_tile_row_top(geometry, row) - viewport.offset_y);

            uint64_t tile_id = _tile_element(pass->view_id, tile);
            item_t probe = interaction(builder, tile_id);
            box_t cell = {};
            cell.id = "tile";
            cell.key = tile;
            cell.position = position_t::absolute;
            cell.offset = {x, y};
            cell.width = fixed(geometry.cell_width);
            cell.height = fixed(geometry.cell_height);
            cell.source = source;
            cell.style.corner_radius = corners(metrics.corner_radius);
            {
                color_t rest = selected ? tokens.surface_active : color_t{};
                color_t fill = _state_fill(builder, probe.id, probe.state, rest, tokens.surface_hovered, tokens.surface_active, rest);
                if (fill.a > 0.0f)
                {
                    cell.style.fill = solid(fill);
                }
            }
            // The active tile wears the ring while the keyboard is driving: it is the tile the
            // arrows move from, which is another thing than the tiles selected.
            if (pass->show_active && view->active == tile)
            {
                cell.style.border = solid(tokens.focus_ring);
                cell.style.border_width = pixels(1.0f);
            }
            // **Among those dragged**: the tile the drag began on and, when that is selected,
            // every selected tile. Drawn dimmed while the drag runs, and offered as no place to
            // drop - what lies behind it is the background's.
            bool among_dragged = pass->dragged != 0 && _list_drag_carries(pass->carried, pass->carried_size, pass->view_id, tile);
            float32_t opacity = (shown.dimmed ? TILE_DIMMED_OPACITY : 1.0f) * (among_dragged && pass->flying ? DRAG_SOURCE_OPACITY : 1.0f);
            if (opacity < 1.0f)
            {
                cell.style.opacity = {opacity, true};
            }

            item_options_t taken = {};
            taken.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
            taken.no_blur = true; // the keyboard belongs to the view, and a press on a tile must not take it from wherever it is before the view asks
            taken.no_focus_ring = true;
            taken.role = role_t::list_item;
            taken.label = shown.label;
            taken.cursor = options.tile_cursor;
            // What a drag from this tile carries: the lists' own format - this view, this tile
            // and every tile carried, which is how the view knows the drag in flight as its own
            // and which tiles are among those dragged - and the app's formats, all of them built
            // at the threshold by the lists' provider, which is handed this tile (internal.h, "a
            // drag from a list").
            drag_source_t tile_source = {};
            if (pass->carries)
            {
                tile_source.formats = pass->announces;
                tile_source.format_count = options.drag_format_count + 1;
                tile_source.provide = _list_drag_provide;
                tile_source.user_data = _list_drag_item(frame_allocator(builder), pass->carries, tile); // the frame's: read in the next frame's input, whatever became of the view
                tile_source.operations = options.drag_operations ? options.drag_operations : application::DROP_COPY;
                // how many are carried: the selection when this tile is in it, this tile alone when not
                tile_source.image = {.picture = shown.picture, .figures = shown.figures, .icon = shown.icon, .label = shown.label, .count = selected ? view->selected.length : 1};
                taken.drag_source = &tile_source;
            }
            if (options.drop_target && !shown.no_drop && !among_dragged)
            {
                taken.drop_target = options.drop_target;
            }
            begin_item(builder, cell, taken, source);

            // the picture, fitted into its square with its aspect kept - or the icon, while there is none
            element_t square = box(builder, {.id = "picture", .width = fixed(geometry.square), .height = fixed(geometry.square), .position = position_t::absolute, .offset = {geometry.picture.x, geometry.picture.y}, .source = source}, source);
            render_buffer_t drawing = element_render(builder, square);
            if (shown.picture.kind != paint_kind_t::unset)
            {
                vector2_t pictured = {};
                image_size(context(builder), shown.picture, &pictured);
                style_t plate = {};
                plate.fill = shown.picture;
                add_rect(drawing, rectangle_fit(pictured, {0.0f, 0.0f, geometry.square, geometry.square}), plate);
            }
            else if (shown.figures && shown.icon < shown.figures->count)
            {
                float32_t glyph = geometry.square * TILE_ICON_SHARE;
                float32_t margin = (geometry.square - glyph) * 0.5f;
                add_icon(drawing, *shown.figures, shown.icon, {margin, margin}, glyph, solid(tokens.text_muted));
            }
            if (shown.badge && shown.badge[0])
            {
                // on the picture's far top corner: a row over the square, packed to its end
                begin_box(builder, {.width = fixed(geometry.square), .height = fixed(geometry.square), .position = position_t::absolute, .offset = {geometry.picture.x, geometry.picture.y}, .direction = direction_t::row, .align_x = alignment_t::end, .source = source}, source);
                text_options_t pill = {};
                pill.padding = edges(metrics.spacing_x * 0.5f, 1.0f);
                pill.style.fill = solid(tokens.accent);
                pill.style.text = solid(tokens.text_on_accent);
                pill.style.corner_radius = corners(metrics.corner_radius);
                pill.style.font_size = points(metrics.font_size * 0.85f);
                pill.source = source;
                text(builder, shown.badge, pill, source);
                end_box(builder);
            }

            // The label's area: the name in two lines, the detail's line under them where the view
            // has one. **What fits on a label line fits in its rename field**: a field's frame
            // has padding of its own inside it, so one as wide as the label has less room for
            // text than the label had, and a name that sat on one line is opened with its first
            // letter scrolled out. The field's frame is the label's line and that padding on
            // either side - standing a little past the cell, as the box round a name being
            // edited does in every file browser - and room for the caret after the last letter.
            bool renamed_here = view->rename_id != 0 && view->rename_id == tile;
            if (renamed_here && pass->state->rename_unnamed)
            {
                // F2 on a view with no `label` door: the name the field opens with is the one
                // this pull just gave, a line above the field that reads it.
                pass->state->rename_unnamed = false;
                snprintf(view->rename_text, sizeof(view->rename_text), "%s", shown.label ? shown.label : "");
            }
            float32_t field_padding = renamed_here ? metrics.padding_x : 0.0f;
            begin_box(builder,
                      {.id = "label",
                       .width = fixed(geometry.label.width + field_padding * 2.0f + (renamed_here ? CARET_WIDTH : 0.0f)),
                       .height = fixed(geometry.label.height),
                       .position = position_t::absolute,
                       .offset = {geometry.label.x - field_padding, geometry.label.y},
                       .source = source},
                      source);
            if (renamed_here)
            {
                // The rename field stands where the name was. It is declared inside the solve, so
                // what it says comes after the event has gone back: written down for the next
                // call. The field goes with the rename and the keyboard would go with the field,
                // so the view asks for it back - unless the field was deactivated, where a press
                // somewhere else has already said where the keyboard went.
                _list_rename_t typed = _list_rename_field(builder, view->rename_text, sizeof(view->rename_text), &view->_rename_focus, source);
                if (typed.renamed)
                {
                    pass->state->renamed = tile; // the name is another than the field was given
                }
                if (typed.ended)
                {
                    view->rename_id = 0;
                    pass->state->rename_ended = pass->state->rename_ended || typed.keyboard;
                }
            }
            else
            {
                text_options_t name = {};
                name.wrap = pyco::text::wrap_t::word_then_character;
                name.truncate = pyco::text::truncate_t::end;
                name.align = pyco::text::align_t::center;
                name.maximum_lines = TILE_LABEL_LINES;
                name.width = grow();
                name.source = source;
                text(builder, shown.label ? shown.label : "", name, source);
                if (geometry.details && shown.detail && shown.detail[0])
                {
                    text_options_t under = {};
                    under.truncate = pyco::text::truncate_t::end;
                    under.align = pyco::text::align_t::center;
                    under.width = grow();
                    under.source = source;
                    text_muted(builder, shown.detail, under, source);
                }
            }
            end_box(builder);
            end_box(builder); // the tile
        }

        // The tiles of the viewport, declared inside the solve: the columns are this frame's
        // width's, the window this frame's offset's, and what is declared is written down for the
        // next call to ask about.
        static void _tile_declare(void *user_data, builder_t builder, const viewport_t &viewport)
        {
            _tile_pass_t *pass = (_tile_pass_t *)user_data;
            tile_view_t *view = pass->view;
            _tile_geometry_t geometry = _tile_geometry(viewport.size.x, pass->count, pass->options.tile_size, pass->line_height, pass->label_width, pass->options.details, pass->inset);
            uint32_t first = 0;
            uint32_t last = 0;
            uint32_t row_first = 0;
            uint32_t row_last = 0;
            uint32_t column_first = 0;
            uint32_t column_last = 0;
            if (_tile_span(geometry, 0.0, viewport.offset_y, (float64_t)viewport.size.x, viewport.offset_y + (float64_t)viewport.size.y, &row_first, &row_last, &column_first, &column_last))
            {
                first = row_first * geometry.columns;
                last = minimum(pass->count, (row_last + 1) * geometry.columns);
            }
            // A rename ends by Enter, by Escape, or because something else took the keyboard -
            // scrolling is none of those, so the tile being renamed goes on being declared when
            // it is outside the window: without it the field is not declared, the store sweeps
            // its editor and `rename_id` stays set on a field that is gone (the tree's lesson).
            int32_t renaming = view->rename_id != 0 ? _tile_place(pass->ids, pass->count, view->rename_id) : -1;
            bool rename_outside = renaming >= 0 && ((uint32_t)renaming < first || (uint32_t)renaming >= last);
            // **The tile a drop was told on is declared in the frame that told it**, wherever
            // the window is. The drop is the resolve's, read at the top of the call out of the
            // tree the frame before declared - and one frame's events may hold more after the
            // release: a press on the view's own scrollbar, a wheel notch, either of which moves
            // the window before this solve. The core keys `drop_target_gone` on what a frame
            // declares, so a view that had told the app of a drop and then did not declare its
            // tile was reported for a drop nobody had missed (found by the fuzz run long).
            int32_t told = pass->told != 0 ? _tile_place(pass->ids, pass->count, pass->told) : -1;
            bool told_outside = told >= 0 && told != renaming && ((uint32_t)told < first || (uint32_t)told >= last);
            uint32_t capacity = (last - first) + (rename_outside ? 1u : 0u) + (told_outside ? 1u : 0u);
            _tile_declared_t *declared = capacity ? allocate_array<_tile_declared_t>(frame_allocator(builder), capacity) : nullptr;
            uint32_t declared_count = 0;
            for (uint32_t index = first; index < last; index++)
            {
                declared[declared_count++] = {pass->ids[index], index};
                _tile_one(builder, pass, geometry, viewport, index);
            }
            if (rename_outside)
            {
                declared[declared_count++] = {pass->ids[renaming], (uint32_t)renaming};
                _tile_one(builder, pass, geometry, viewport, (uint32_t)renaming);
            }
            if (told_outside)
            {
                declared[declared_count++] = {pass->ids[told], (uint32_t)told};
                _tile_one(builder, pass, geometry, viewport, (uint32_t)told);
            }
            pass->word->declared = declared;
            pass->word->declared_count = declared_count;

            // The marquee, over the tiles: a hairline in the accent - the paint a selection's
            // own border is drawn in, the grid's too - and a wash of it inside. Not `selection`,
            // which is a text selection's *fill* and is chosen to read under text: as a line a
            // pixel wide on the page it is all but invisible on the dark presets. It is a
            // rectangle of the content, so it is placed through this frame's offset and grows as
            // the view scrolls under a pointer that is standing still.
            if (pass->marquee)
            {
                const theme_t &tokens = theme(builder);
                box_t drawn = {};
                drawn.id = "marquee";
                drawn.position = position_t::absolute;
                drawn.offset = {(float32_t)pass->marquee_x0, (float32_t)(pass->marquee_y0 - viewport.offset_y)};
                drawn.width = fixed((float32_t)(pass->marquee_x1 - pass->marquee_x0));
                drawn.height = fixed((float32_t)(pass->marquee_y1 - pass->marquee_y0));
                drawn.style.fill = solid(_fade(tokens.accent, TILE_MARQUEE_WASH));
                drawn.style.border = solid(tokens.accent);
                drawn.style.border_width = pixels(1.0f);
                drawn.source = pass->source;
                box(builder, drawn, pass->source);
            }
        }

        // ---- the keyboard ----------------------------------------------------------------------

        // The chords the view owns while it has the keyboard and nothing in it is being renamed:
        // its `focus_keys`, declared every frame, since the frame the keyboard arrives in is
        // routed by the frame before's. Escape is the marquee's, declared in `keys` only while
        // one is in flight: an Escape with none is a dialog's, or nobody's.
        constexpr uint32_t TILE_CHORD_COUNT = 10;
        static const chord_t TILE_CHORDS[TILE_CHORD_COUNT] = {
            {application::key_t::down, MODIFIER_ANY},
            {application::key_t::up, MODIFIER_ANY},
            {application::key_t::right, MODIFIER_ANY},
            {application::key_t::left, MODIFIER_ANY},
            {application::key_t::home, MODIFIER_ANY},
            {application::key_t::end, MODIFIER_ANY},
            {application::key_t::page_down, MODIFIER_ANY},
            {application::key_t::page_up, MODIFIER_ANY},
            {application::key_t::enter, 0},
            {application::key_t::f2, 0},
        };
        static const chord_t TILE_ESCAPE[1] = {{application::key_t::escape, 0}};
        static_assert(sizeof(tile_view_t::rename_text) == LIST_RENAME_CAPACITY, "the lists' rename keeps what its field was given at the size of tile_view_t::rename_text");

        struct _tile_labels_t
        {
            const tile_view_options_t *options;
            const uint64_t *ids;
        };

        static const char *_tile_label(void *user_data, uint32_t index)
        {
            const _tile_labels_t *labels = (const _tile_labels_t *)user_data;
            return labels->options->label(labels->options->user_data, index, labels->ids[index]);
        }

        // Where a key takes the cursor from `active`, in a grid of that many columns; -1 = it
        // does not move. Down on the row above a short last row goes to the last tile - the
        // nearest there is under it - and Up and Down otherwise keep the column.
        int32_t _tile_key_target(application::key_t key, int32_t active, uint32_t count, uint32_t columns, uint32_t page_rows)
        {
            if (!count || !columns)
            {
                return -1;
            }
            int32_t last = (int32_t)count - 1;
            int32_t across = (int32_t)columns;
            int32_t page = (int32_t)(page_rows > 0 ? page_rows : 1) * across;
            if (active < 0)
            {
                // nothing to move from: the first tile, or the last for the keys that go back
                return key == application::key_t::up || key == application::key_t::left || key == application::key_t::end || key == application::key_t::page_up ? last : 0;
            }
            int32_t last_row_first = (last / across) * across;
            switch (key)
            {
            case application::key_t::right:
                return active < last ? active + 1 : active;
            case application::key_t::left:
                return active > 0 ? active - 1 : active;
            case application::key_t::down:
                return active + across <= last ? active + across : (active < last_row_first ? last : active);
            case application::key_t::up:
                return active >= across ? active - across : active;
            case application::key_t::home:
                return 0;
            case application::key_t::end:
                return last;
            case application::key_t::page_down:
            {
                // as Down, a page of rows at a time: its own column where the rows run out before the page does, and the last tile where that column does too
                int32_t same_column = last_row_first + active % across;
                int32_t target = active + page <= last ? active + page : (same_column <= last ? same_column : last);
                return target > active ? target : active;
            }
            case application::key_t::page_up:
                return active - page >= 0 ? active - page : active % across; // ... and the top row, in its column
            default:
                return -1;
            }
        }

        // ---- the component ---------------------------------------------------------------------

        static int _compare_ids(const void *first, const void *second)
        {
            uint64_t left = *(const uint64_t *)first;
            uint64_t right = *(const uint64_t *)second;
            return left < right ? -1 : (left > right ? 1 : 0);
        }

        // What the marquee selects this frame: what the gesture began with, where it adds, and
        // every tile the rectangle crosses - read off the ids for the cells crossed, by
        // arithmetic, whether or not they are on screen. True when the selection changed.
        static bool _tile_marquee_select(tile_view_t *view, const _tile_state_t &state, const _tile_geometry_t &geometry, const uint64_t *ids, uint32_t count, float64_t x0, float64_t y0, float64_t x1, float64_t y1)
        {
            uint32_t row_first = 0;
            uint32_t row_last = 0;
            uint32_t column_first = 0;
            uint32_t column_last = 0;
            bool any = _tile_span(geometry, x0, y0, x1, y1, &row_first, &row_last, &column_first, &column_last);
            uint32_t cells = any ? (row_last - row_first + 1) * (column_last - column_first + 1) : 0;
            uint32_t base = state.additive ? state.before_count : 0;
            uint64_t *chosen = allocate_array<uint64_t>(allocator_temporary(), cells + base + 1);
            if (!chosen)
            {
                set_error("ui: tiles: the room for a marquee over %u cells was refused: the selection is as it was", cells);
                return false;
            }
            uint32_t chosen_count = 0;
            if (base)
            {
                memcpy(chosen, state.before, sizeof(uint64_t) * (size_t)base);
                chosen_count = base;
            }
            for (uint32_t row = row_first; any && row <= row_last; row++)
            {
                for (uint32_t column = column_first; column <= column_last; column++)
                {
                    uint64_t index = (uint64_t)row * geometry.columns + column;
                    if (index < count && _tile_crossed(geometry, row, column, x0, y0, x1, y1))
                    {
                        chosen[chosen_count++] = ids[index];
                    }
                }
            }
            // sorted and each once, as the set is kept - and compared before it is written, so a
            // marquee that is not moving reports nothing
            qsort(chosen, chosen_count, sizeof(uint64_t), _compare_ids);
            uint32_t unique = 0;
            for (uint32_t index = 0; index < chosen_count; index++)
            {
                if (unique == 0 || chosen[unique - 1] != chosen[index])
                {
                    chosen[unique++] = chosen[index];
                }
            }
            if (unique == view->selected.length && (unique == 0 || memcmp(chosen, view->selected.data, sizeof(uint64_t) * (size_t)unique) == 0))
            {
                return false;
            }
            if (!list_resize(&view->selected, unique))
            {
                set_error("ui: tiles: the room for a selection of %u was refused: the selection is as it was", unique);
                return false;
            }
            if (unique)
            {
                memcpy(view->selected.data, chosen, sizeof(uint64_t) * (size_t)unique);
            }
            return true;
        }

        // A press on the background: where it may become a marquee the selection as it stood is
        // kept for the gesture, and then - unless the press adds - it is cleared, which is what a
        // click on nothing does.
        static void _tile_ground_press(tile_view_t *view, _tile_state_t *state, bool marquees, bool adds, tile_view_event_t *event)
        {
            if (marquees)
            {
                _tile_before_take(state, *view);
            }
            state->additive = adds;
            state->marquee = false;
            state->marquee_over = false;
            if (!adds && view->selected.length)
            {
                view->selected.length = 0;
                event->selection_changed = true;
            }
        }

        tile_view_event_t tile_view(builder_t builder, tile_view_t *view, const uint64_t *ids, uint32_t count, const tile_view_options_t &options, source_t source)
        {
            tile_view_event_t event = {};
            if (!view || !options.tile || (count && !ids))
            {
                set_error("ui::tile_view: the view, the ids and `tile` are required");
                return event;
            }
            _tile_ensure(view);
            context_t owner = context(builder);
            allocator_t *frame = frame_allocator(builder);
            uint64_t view_id = tile_view_id(builder, *view);
            item_t before = interaction(builder, view_id);
            _tile_state_t *state = (_tile_state_t *)write_state(builder, view_id, _tile_kind(owner));
            _tile_frame_t *word = (_tile_frame_t *)write_state(builder, view_id, _tile_frame_kind(owner));
            if (!state || !word)
            {
                return event;
            }

            // **The ids are copied into the frame at the call**, always: the solve reads them, in
            // `end`, and an array on the stack of a helper that has returned by then is the
            // natural thing to hand over. Eight bytes a tile.
            uint64_t *held = allocate_array<uint64_t>(frame, count ? count : 1);
            if (count)
            {
                memcpy(held, ids, sizeof(uint64_t) * (size_t)count);
            }

            // what the last solve wrote down, taken - it is addressable this frame and no longer
            const _tile_declared_t *declared = word->declared;
            uint32_t declared_count = word->declared_count;
            const _list_drag_t *carried_before = word->carried;
            *word = {};

            // what the rename field said inside the last solve
            if (state->renamed)
            {
                event.renamed = state->renamed;
                state->renamed = 0;
            }
            if (state->rename_ended)
            {
                focus(builder, view_id, focus_reason_t::keyboard); // the person was typing: this is the keyboard asking
                state->rename_ended = false;
            }
            if (view->rename_id != 0 && _tile_place(held, count, view->rename_id) < 0)
            {
                view->rename_id = 0; // the tile went: there is nothing to rename
            }
            // **Escape ends a rename that changed nothing.** The field takes Escape only while it
            // has something to put back - which is what lets an unedited field in a dialog pass
            // it on - so a name looked at and not touched hands the key out to the view, which
            // declares the lists' chord for exactly that (below): the field goes, and the
            // keyboard comes back.
            if (view->rename_id != 0 && _list_rename_escaped(before))
            {
                view->rename_id = 0;
                focus(builder, view_id, focus_reason_t::keyboard);
            }
            bool renaming = view->rename_id != 0;

            // The geometry the person is looking at: the last solve's width. On a frame the view
            // has not been laid out in there is none - the columns are the solve's - and what
            // needs one (the keys' rows, a reveal, the marquee) waits for the next.
            element_result_t solved = element_result(builder, view_id);
            bool laid = solved.present && solved.rectangle.width > 0.0f;
            float32_t line_height = _editing_line_height(builder);
            float32_t label_width = font_size(builder) * TILE_LABEL_EMS;
            float32_t inset = maximum(TILE_GAP, scrollbar_width(builder)); // both sides alike, and wide enough that the core's thumb covers no tile
            // Last frame's pixels into points by the scale they were solved at, never this frame's
            // - and the pointer's below by the view's item's.
            float32_t viewport_height = laid ? solved.rectangle.height / solved.scale : 0.0f;
            _tile_geometry_t geometry = _tile_geometry(laid ? solved.rectangle.width / solved.scale : 0.0f, count, options.tile_size, line_height, label_width, options.details, inset);
            scroll_offset_t offset = scroll_offset(builder, view_id);

            uint32_t modifiers_held = modifiers(builder);
            bool additive = (modifiers_held & application::MODIFIER_CONTROL) != 0 || (modifiers_held & application::MODIFIER_SUPER) != 0;
            bool range = (modifiers_held & application::MODIFIER_SHIFT) != 0;
            bool carries = options.drag_provide && options.drag_formats && options.drag_format_count;

            // **One frame's events may hold more than one gesture** - a hitch batches a click and
            // the press after it - and an item says what happened to it, not in what order. Two
            // things are known all the same: what is *still held* when the events end was pressed
            // last, and a drag in flight is the last gesture of all. So the background's press
            // is answered before the tiles' where it has been let go again and after them where
            // it is still held, and the drag's own rule - what it carries is what is selected -
            // is answered after both.
            bool marquees = options.marquee && options.multiple_selection;
            bool ground_pressed = before.pressed && before.button == POINTER_BUTTON_LEFT;
            bool ground_adds = options.multiple_selection && (additive || range);
            if (ground_pressed && !before.held)
            {
                _tile_ground_press(view, state, marquees, ground_adds, &event);
            }

            // ---- what the tiles the last solve declared report ------------------------------
            bool pending_seen = false;
            uint64_t drag_began = 0; // the tile a drag of the view's began on in this frame's events
            for (uint32_t slot = 0; slot < declared_count; slot++)
            {
                uint64_t tile = declared[slot].id;
                uint64_t tile_id = _tile_element(view_id, tile);
                item_t reported = interaction(builder, tile_id);
                pending_seen = pending_seen || (state->pending == tile && reported.held);
                if (!reported.hovered && !reported.pressed && !reported.clicked && !reported.right_clicked && !reported.drag_started && !reported.drag_over && !reported.dropped)
                {
                    continue;
                }
                // where it stands now: where the solve found it, unless the ids have changed since
                int32_t place = declared[slot].index < count && held[declared[slot].index] == tile ? (int32_t)declared[slot].index : _tile_place(held, count, tile);
                if (place < 0)
                {
                    continue; // it has gone from the ids: nothing it says is about anything
                }
                bool selected = tile_view_selected(*view, tile);
                if (reported.hovered)
                {
                    event.hovered = tile;
                }
                if (reported.drag_over)
                {
                    event.drag_over = true;
                    event.drag_over_tile = tile;
                }
                if (reported.dropped)
                {
                    event.dropped = true;
                    event.dropped_on = tile;
                    event.drop = reported.drop;
                }
                if (reported.drag_started && carries)
                {
                    // Answered once every tile has said what it has to say (below). Two drags may
                    // have begun in one frame's events, one let go and the next picked up: the
                    // one still in flight is the frame's last gesture, and the one whose rule stands.
                    if (!drag_began || !reported.drag_ended)
                    {
                        drag_began = tile;
                    }
                    state->pending = 0;
                }
                else if (reported.pressed && reported.button == POINTER_BUTTON_LEFT)
                {
                    if (selected)
                    {
                        state->pending = tile; // it may be the start of a drag of all of it: left alone until the release
                        pending_seen = true;
                    }
                    else
                    {
                        _tile_press(view, held, count, (uint32_t)place, additive, range, options.multiple_selection, &event);
                        state->pending = 0;
                    }
                }
                if (reported.drag_started)
                {
                    state->pending = 0; // it became a drag: the selection is what is carried
                }
                if (reported.clicked)
                {
                    if (state->pending == tile)
                    {
                        // ... and it never became one: what the press would have done
                        _tile_press(view, held, count, (uint32_t)place, additive, range, options.multiple_selection, &event);
                        state->pending = 0;
                    }
                    focus(builder, view_id, focus_reason_t::pointer); // at the release, so a drag from a tile leaves the keyboard where it was
                    if (reported.double_clicked)
                    {
                        event.activated = tile;
                    }
                }
                if (reported.right_clicked)
                {
                    // A context click on an unselected tile selects it first: acting on something
                    // that is not visibly selected is how a menu deletes the wrong file.
                    if (!tile_view_selected(*view, tile))
                    {
                        _tile_press(view, held, count, (uint32_t)place, false, false, options.multiple_selection, &event);
                    }
                    event.context_requested = true;
                    event.context_tile = tile;
                    event.context_element = tile_id;
                    focus(builder, view_id, focus_reason_t::pointer);
                }
            }
            if (state->pending && !pending_seen)
            {
                state->pending = 0; // its tile is no longer held - released off it, scrolled away, let go of by the core
            }
            // ---- the background ---------------------------------------------------------------
            if (before.drag_over)
            {
                event.drag_over = true;
                event.drag_over_tile = 0;
            }
            if (before.dropped)
            {
                event.dropped = true;
                event.dropped_on = 0;
                event.drop = before.drop;
            }
            if (before.right_clicked)
            {
                event.context_requested = true;
                event.context_tile = 0;
                event.context_element = view_id;
                focus(builder, view_id, focus_reason_t::pointer);
            }
            if (ground_pressed && before.held)
            {
                _tile_ground_press(view, state, marquees, ground_adds, &event); // still held: the last press of the frame
            }
            if (drag_began)
            {
                // **What the drag carries is what is selected**, made true by asking the very
                // record the view's provider answered out of: the selection as it stood where
                // the pressed tile was in it, that tile alone where it was not. A tile is
                // selected at its press, so in the ordinary timing that record was written after
                // the press - a toggle or a range press has taken the tile in, and nothing
                // changes here. Where the press and the threshold came inside one frame's events
                // no declaration saw the press: the record is the frame before's, the tile went
                // alone, and it is selected alone - the view shows what is carried, never more
                // than was pressed. Answered after every tile's press, so a click on another
                // tile in the same events cannot leave the drag carrying one thing and the view
                // showing another.
                bool was_selected = tile_view_selected(*view, drag_began);
                if (_list_drag_select(carried_before, drag_began, &view->selected))
                {
                    event.selection_changed = true;
                    view->active = drag_began;
                    view->anchor = drag_began;
                }
                else if (!was_selected)
                {
                    view->active = drag_began;
                    view->anchor = drag_began;
                }
            }

            if (before.clicked)
            {
                focus(builder, view_id, focus_reason_t::pointer);
            }
            // **A gesture lives while its item is held, and a frame in which it ended has no
            // pointer to read**: a release has let it go, and so has the core where input was
            // lost or Escape took it - which says neither `released` nor `drag_ended`. A
            // rectangle worked out in such a frame runs from the anchor to wherever a zeroed
            // pointer says, the view's own corner. So what a marquee selects is what its last
            // frame in flight left, and a gesture that began and ended inside one frame's events
            // drew nothing and selects nothing.
            // **And held by the marquee's own button.** The background takes the other button
            // too, for its menu, and an item says what happened to it in a frame, not in what
            // order: a marquee's gesture the core let go of with no release - the focus lost -
            // and the other button down on the background behind it, inside one frame's events,
            // is `held` beside `drag_started`. Two gestures' words; the one that holds the item
            // drags nothing, and `button` is the holder's for as long as it holds. Read as one
            // gesture's, they began a marquee under the other button - a rectangle of nothing at
            // the pointer, for a frame.
            bool gesture_over = !before.held || before.button != POINTER_BUTTON_LEFT || before.drag_ended || before.released;
            if (marquees && before.drag_started && !gesture_over && laid && state->before_taken)
            {
                // anchored at the press, as a point of the content
                state->marquee = true;
                state->marquee_over = false;
                state->anchor_x = (float64_t)((before.pointer.x - before.drag_total.x) / before.scale) + offset.x;
                state->anchor_y = (float64_t)((before.pointer.y - before.drag_total.y) / before.scale) + offset.y;
            }
            bool marquee_drawn = false;
            float64_t marquee_x0 = 0.0;
            float64_t marquee_y0 = 0.0;
            float64_t marquee_x1 = 0.0;
            float64_t marquee_y1 = 0.0;
            if (state->marquee && !state->marquee_over)
            {
                bool escaped = false;
                for (uint32_t index = 0; index < before.key_count; index++)
                {
                    escaped = escaped || before.keys[index].key == application::key_t::escape;
                }
                if (gesture_over || (!before.dragging && !before.drag_started))
                {
                    // the gesture is over - released, or let go of by the core: the selection stands as the last frame of it left it
                    state->marquee = false;
                    _tile_before_drop(state);
                }
                else if (escaped)
                {
                    // Escape ends it and puts back what was selected before the gesture; the
                    // button is still down, and the rest of the gesture does nothing
                    if (list_resize(&view->selected, state->before_count))
                    {
                        if (state->before_count)
                        {
                            memcpy(view->selected.data, state->before, sizeof(uint64_t) * (size_t)state->before_count);
                        }
                        view->active = state->before_active;
                        view->anchor = state->before_anchor;
                        event.selection_changed = true;
                    }
                    else
                    {
                        // refused: the marquee's selection stands whole, its active and anchor with it, said -
                        // and the gesture still ends
                        set_error("ui: tiles: the room to put back a selection of %u was refused: the marquee's stands", state->before_count);
                    }
                    state->marquee_over = true;
                }
                else
                {
                    // Its other corner is the pointer through this frame's offset, so it grows as
                    // the view scrolls under a pointer that is not moving.
                    float64_t corner_x = (float64_t)(before.pointer.x / before.scale) + offset.x;
                    float64_t corner_y = (float64_t)(before.pointer.y / before.scale) + offset.y;
                    marquee_x0 = minimum(state->anchor_x, corner_x);
                    marquee_y0 = minimum(state->anchor_y, corner_y);
                    marquee_x1 = maximum(state->anchor_x, corner_x);
                    marquee_y1 = maximum(state->anchor_y, corner_y);
                    marquee_drawn = true;
                    if (_tile_marquee_select(view, *state, geometry, held, count, marquee_x0, marquee_y0, marquee_x1, marquee_y1))
                    {
                        event.selection_changed = true;
                    }
                }
            }
            if (!before.held && !before.pressed && (state->before_taken || state->marquee))
            {
                // the background is no longer held: a press that never became a marquee, or one Escape ended
                state->marquee = false;
                state->marquee_over = false;
                _tile_before_drop(state);
            }

            // ---- the zoom ---------------------------------------------------------------------
            if (options.zoom)
            {
                // The wheel reaches the item only under its gate - Control or Command - and a
                // pinch needs none. The view keeps no size: the answer is the caller's to hold.
                float32_t size = geometry.square;
                if (before.wheel.y != 0.0f)
                {
                    size *= powf(TILE_ZOOM_STEP, before.wheel.y);
                }
                if (before.pinch_scale > 0.0f)
                {
                    size *= before.pinch_scale;
                }
                size = clamp(size, TILE_SIZE_MINIMUM, TILE_SIZE_MAXIMUM);
                if (size != geometry.square)
                {
                    event.tile_size = size;
                }
            }

            // ---- the keyboard -----------------------------------------------------------------
            bool keyboard_drove = false;
            if (before.focused && count > 0 && !renaming && laid && !(state->marquee && !state->marquee_over))
            {
                int32_t target = -1;
                int32_t active = -1;
                bool looked = false;
                uint32_t page_rows = geometry.pitch_y > 0.0f ? (uint32_t)maximum(1.0f, floorf(viewport_height / geometry.pitch_y)) : 1;
                for (uint32_t index = 0; index < before.key_count; index++)
                {
                    const key_event_t &pressed = before.keys[index];
                    if (pressed.key == application::key_t::escape)
                    {
                        continue; // the marquee's, answered above
                    }
                    if (!looked)
                    {
                        active = _tile_place(held, count, view->active); // looked for on the frame a key needs it, and no other
                        looked = true;
                    }
                    if (pressed.key == application::key_t::enter)
                    {
                        if (active >= 0)
                        {
                            event.activated = held[active];
                        }
                    }
                    else if (pressed.key == application::key_t::f2)
                    {
                        if (active >= 0)
                        {
                            // The field begins with the tile's name: through the labels' door
                            // where there is one, and otherwise out of the tile's own pull in
                            // this frame's solve, where the tile being renamed is declared
                            // wherever the window is - `tile` is asked once a frame each, and
                            // never here.
                            const char *label = options.label ? options.label(options.user_data, (uint32_t)active, held[active]) : nullptr;
                            tile_view_rename(view, held[active], label ? label : "");
                            state->rename_unnamed = label == nullptr;
                            renaming = true;
                        }
                    }
                    else
                    {
                        int32_t moved = _tile_key_target(pressed.key, target >= 0 ? target : active, count, geometry.columns, page_rows);
                        target = moved >= 0 ? moved : target;
                    }
                    keyboard_drove = true;
                }
                // Type-ahead, through the lists' own matcher, over the labels' door: a walk past
                // a thousand tiles asks for no picture.
                if (options.label && before.typed && before.typed[0] && _list_typed(&state->typed, time(builder), before.typed))
                {
                    if (!looked)
                    {
                        active = _tile_place(held, count, view->active);
                    }
                    _tile_labels_t labels = {&options, held};
                    int32_t found = _list_type_ahead(count, target >= 0 ? target : active, state->typed.text, _tile_label, &labels);
                    target = found >= 0 ? found : target;
                    keyboard_drove = true;
                }
                if (target >= 0 && target < (int32_t)count && held[target] != view->active)
                {
                    _tile_press(view, held, count, (uint32_t)target, false, range, options.multiple_selection, &event);
                    tile_view_reveal(view, held[target]);
                }
                else if (target >= 0 && target < (int32_t)count)
                {
                    tile_view_reveal(view, held[target]); // already there: still brought into view
                }
            }
            if (keyboard_drove)
            {
                focus(builder, view_id, focus_reason_t::keyboard); // the keyboard is driving: the ring shows from the next frame, and a click turns it off again
            }

            // ---- a reveal -----------------------------------------------------------------------
            if (view->_reveal_requested && laid)
            {
                int32_t place = _tile_place(held, count, view->_reveal);
                if (place >= 0 && viewport_height > 0.0f)
                {
                    // only as far as it must move: a tile already in view is left where it is
                    float64_t top = _tile_row_top(geometry, (uint32_t)place / geometry.columns) - (float64_t)TILE_GAP;
                    float64_t bottom = top + (float64_t)geometry.cell_height + (float64_t)TILE_GAP * 2.0;
                    if (top < offset.y)
                    {
                        offset.y = top;
                        set_scroll_offset(builder, view_id, offset);
                    }
                    else if (bottom > offset.y + (float64_t)viewport_height)
                    {
                        offset.y = bottom - (float64_t)viewport_height;
                        set_scroll_offset(builder, view_id, offset);
                    }
                }
                view->_reveal_requested = false;
                view->_reveal = 0;
            }

            // ---- this frame's hand-over to the solve ------------------------------------------
            _tile_pass_t *pass = allocate_struct<_tile_pass_t>(frame);
            *pass = {};
            pass->view = view;
            pass->ids = held;
            pass->count = count;
            pass->options = options;
            pass->state = state;
            pass->word = word;
            pass->view_id = view_id;
            pass->told = event.dropped ? event.dropped_on : 0;
            pass->line_height = line_height;
            pass->label_width = label_width;
            pass->inset = inset;
            pass->source = source;
            // What an app builds on its stack is copied here: the target and both lists of
            // formats. The strings are the app's, as every format name in the library is.
            if (options.drop_target)
            {
                pass->takes = *options.drop_target;
                if (pass->takes.formats && pass->takes.format_count)
                {
                    const char **patterns = allocate_array<const char *>(frame, pass->takes.format_count);
                    memcpy(patterns, options.drop_target->formats, sizeof(const char *) * (size_t)pass->takes.format_count);
                    pass->takes.formats = patterns;
                }
                pass->options.drop_target = &pass->takes;
            }
            if (carries)
            {
                // What a tile's source announces - the lists' own format and then the app's - in
                // the frame's memory, where the solve reads it; the options' own copy of the
                // app's names is the tail of the same block.
                pass->announces = _list_drag_formats(frame, options.drag_formats, options.drag_format_count);
                pass->options.drag_formats = pass->announces + 1;
                // The provider as the options say it now and the ids in display order, which are
                // the frame's already; the selection as this frame leaves it beside them, copied
                // where a drag could carry more than the tile it began on.
                pass->carries = _list_drag_begin(frame, view_id, options.drag_provide, options.user_data);
                _list_drag_borrow(frame, pass->carries, view->selected.data, view->selected.length, held, count);
                word->carried = pass->carries;
            }
            const void *carried_bytes = nullptr;
            size_t carried_size = 0;
            if (drag_data(builder, LIST_ITEM_FORMAT.text, &carried_bytes, &carried_size))
            {
                const drag_payload_t *flying = drag_payload(builder);
                pass->dragged = _list_drag_from(carried_bytes, carried_size, view_id);
                pass->carried = carried_bytes;
                pass->carried_size = carried_size;
                pass->flying = flying && !flying->ended;
            }
            // The active tile wears its outline while the keyboard is driving - the core's own
            // answer, plus this frame's key, since the request it makes lands at the end of the
            // frame - and under a scope that forces `focused`, which is how a gallery and a
            // golden image picture it.
            pass->show_active = before.show_focus || keyboard_drove || before.state == control_state_t::focused;
            pass->marquee = marquee_drawn;
            pass->marquee_x0 = marquee_x0;
            pass->marquee_y0 = marquee_y0;
            pass->marquee_x1 = marquee_x1;
            pass->marquee_y1 = marquee_y1;

            // The view itself is one item: it carries the keyboard for every tile, the background's
            // presses and the marquee, and takes what a tile does not.
            item_options_t taking = {};
            taking.focusable = true;
            taking.tab_stop = true;
            taking.text_input = options.label && !renaming;
            taking.type_ahead = true;         // what is typed here finds a tile and is no value: under a carried payload the view gives Enter, Space and the typing to the drag
            taking.no_activation_keys = true; // Enter activates a tile here, it does not press the view
            taking.no_focus_ring = true;      // the active tile wears it
            taking.role = role_t::list;
            taking.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
            if (renaming)
            {
                taking.keys = LIST_RENAME_CHORDS; // the field's while it has something to revert, being the inner one; the view's when it has not
                taking.key_count = PYCO_COUNT_OF(LIST_RENAME_CHORDS);
            }
            else
            {
                taking.focus_keys = TILE_CHORDS;
                taking.focus_key_count = TILE_CHORD_COUNT;
                if (state->marquee && !state->marquee_over)
                {
                    taking.keys = TILE_ESCAPE;
                    taking.key_count = 1;
                }
            }
            taking.drag = marquees;
            taking.edge_scroll = taking.drag && !state->marquee_over; // the core's edge scroll, opened to this gesture: past the view's edge is at it
            taking.drop_target = pass->options.drop_target;
            taking.wheel = options.zoom;
            taking.wheel_modifiers = options.zoom ? (application::MODIFIER_CONTROL | application::MODIFIER_SUPER) : 0;
            taking.pinch = options.zoom;

            box_t shell = {};
            shell.id = "tiles";
            shell.key = (uint64_t)(uintptr_t)view;
            shell.width = grow();
            shell.height = options.height > 0.0f ? fixed(options.height) : grow();
            shell.overflow = overflow_t::scroll_y;
            shell.scrollbars = true;
            shell.source = source;

            // The content's height is said at declaration, and the columns it follows from are
            // the solve's: so it is the last layout's, a frame behind this one's on a resize -
            // for the scroll's extent alone, the tiles being placed by the solve. On a frame with
            // no layout behind it, it is the most the content can be - one column - so an offset
            // kept from before the view was last hidden is not clamped away by a guess.
            virtual_t content = {};
            content.content_width = 0.0;
            content.content_height = geometry.content_height;
            content.declare = _tile_declare;
            content.user_data = pass;
            virtual_item(builder, shell, taking, content, source);
            return event;
        }
    } // namespace ui
} // namespace pyco
