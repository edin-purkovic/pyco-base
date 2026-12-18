// pyco_base/src/ui/components/tree.cpp - the tree view on the core.
//
// The maths comes first and has no drawing in it at all - flattening a depth-first node array
// into the visible rows, the filter, the type-ahead, the sorted id set behind the selection and
// the expansion, and the click semantics the mouse and the keyboard share. It is written here
// rather than beside the drawing because it is what `tests/core` checks without a window, and
// because it is the half that survived the port unchanged. They sit in `namespace ui` - one level out
// from the component - because `tree_t` and every function that drives a tree from outside are
// public API there, and the state a caller owns is not the component's to re-home.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        // The maths first - flattening, filtering, type-ahead, the sorted id set - with no
        // imgui in any of it, which is what lets tests/core check a flatten or a filter
        // without a window. Declared in internal.h for exactly that reason.

        // The guide data over the visible rows, in two linear passes with a 32-bit mask in
        // place of a per-depth stack (guides deeper than 32 levels are simply not drawn).
        // Backwards for last_child - bit d of the running mask says a row at depth d follows
        // below with nothing shallower in between, which is exactly "has a later sibling" -
        // then forwards for each row's guide_mask, maintaining which chain levels still have
        // a sibling coming.
        static void _tree_guides(const tree_node_t *nodes, _tree_row_t *rows, uint32_t row_count)
        {
            uint32_t below_mask = 0;
            for (uint32_t scan = row_count; scan > 0; scan--)
            {
                _tree_row_t *row = &rows[scan - 1];
                uint32_t depth = nodes[row->node_index].depth;
                uint32_t bit = depth < 32 ? depth : 31;
                row->last_child = (below_mask & (1u << bit)) == 0;
                if (bit < 31)
                {
                    below_mask &= (1u << (bit + 1)) - 1; // a shallower row cuts off the deeper runs
                }
                below_mask |= 1u << bit;
            }
            uint32_t continues_mask = 0; // bit L: the chain's row at depth L + 1 has a later sibling
            for (uint32_t scan = 0; scan < row_count; scan++)
            {
                _tree_row_t *row = &rows[scan];
                uint32_t depth = nodes[row->node_index].depth;
                if (depth >= 2)
                {
                    row->guide_mask = depth - 1 < 32 ? continues_mask & ((1u << (depth - 1)) - 1) : continues_mask;
                }
                else
                {
                    row->guide_mask = 0;
                }
                if (depth >= 1 && depth - 1 < 32)
                {
                    if (row->last_child)
                    {
                        continues_mask &= ~(1u << (depth - 1));
                    }
                    else
                    {
                        continues_mask |= 1u << (depth - 1);
                    }
                }
            }
        }

        uint32_t _tree_flatten(const tree_node_t *nodes, uint32_t count, const uint64_t *expanded, uint32_t expanded_count, bool default_expanded, const char *filter, _tree_row_t *rows)
        {
            if (filter && filter[0] != 0)
            {
                // While searching, a match must be reachable whether or not its parents were
                // open, so expansion is ignored and the ancestors of matches are kept. One
                // backward pass does it: a node is visible when it matches, or when it is the
                // first node going up with a smaller depth than one still awaiting its
                // ancestors - and since parents precede their children, that node is exactly
                // the parent. Rows are written from the back (the pass runs backwards) and
                // moved to the front at the end.
                uint32_t write = count;
                uint32_t ancestor_below = 0; // ancestors at depths below this are still awaited
                for (uint32_t scan = count; scan > 0; scan--)
                {
                    const tree_node_t &node = nodes[scan - 1];
                    bool visible = false;
                    if (node.depth < ancestor_below)
                    {
                        visible = true;
                        ancestor_below = node.depth;
                    }
                    if (_label_matches(node.label, filter))
                    {
                        visible = true;
                        if (node.depth > ancestor_below)
                        {
                            ancestor_below = node.depth;
                        }
                    }
                    if (visible)
                    {
                        write--;
                        rows[write] = {};
                        rows[write].node_index = scan - 1;
                    }
                }
                uint32_t row_count = count - write;
                if (write > 0 && row_count > 0)
                {
                    memmove(rows, rows + write, row_count * sizeof(_tree_row_t));
                }
                _tree_guides(nodes, rows, row_count);
                return row_count;
            }

            uint32_t row_count = 0;
            uint32_t skip_below = UINT32_MAX; // nodes deeper than this are inside a collapsed subtree
            for (uint32_t index = 0; index < count; index++)
            {
                const tree_node_t &node = nodes[index];
                if (node.depth > skip_below)
                {
                    continue;
                }
                skip_below = UINT32_MAX;
                rows[row_count] = {};
                rows[row_count].node_index = index;
                row_count++;
                if (node.has_children)
                {
                    bool listed = _id_listed(expanded, expanded_count, node.id);
                    bool open = default_expanded ? !listed : listed;
                    if (!open)
                    {
                        skip_below = node.depth;
                    }
                }
            }
            _tree_guides(nodes, rows, row_count);
            return row_count;
        }

        struct _tree_labels_t
        {
            const tree_node_t *nodes;
            const _tree_row_t *rows;
        };

        static const char *_tree_row_label(void *user_data, uint32_t row)
        {
            const _tree_labels_t *labels = (const _tree_labels_t *)user_data;
            return labels->nodes[labels->rows[row].node_index].label;
        }

        int32_t _tree_type_ahead(const tree_node_t *nodes, const _tree_row_t *rows, uint32_t row_count, int32_t current, const char *typed)
        {
            _tree_labels_t labels = {nodes, rows};
            return _list_type_ahead(row_count, current, typed, _tree_row_label, &labels);
        }

        // ---- the component on top of the maths ----

        void _tree_ensure_lists(tree_t *tree)
        {
            if (!tree->allocator)
            {
                tree->allocator = allocator_default();
            }
            if (!tree->expanded.allocator)
            {
                tree->expanded.allocator = tree->allocator;
            }
            if (!tree->selection.allocator)
            {
                tree->selection.allocator = tree->allocator;
            }
        }

        // Expansion honouring the tree's default. With default_expanded the list holds what
        // was COLLAPSED, so membership means the opposite - these two are the only places
        // that read or write it, and nothing else has to care.
        bool _tree_row_expanded(const tree_t &tree, uint64_t id)
        {
            bool listed = _id_listed(tree.expanded.data, tree.expanded.length, id);
            return tree.default_expanded ? !listed : listed;
        }

        void _tree_write_expanded(tree_t *tree, uint64_t id, bool expanded)
        {
            _id_set_listed(&tree->expanded, id, tree->default_expanded ? !expanded : expanded);
        }

        int32_t _tree_active_row(const tree_node_t *nodes, const _tree_row_t *rows, uint32_t row_count, uint64_t active)
        {
            if (active == 0)
            {
                return -1;
            }
            for (uint32_t row = 0; row < row_count; row++)
            {
                if (nodes[rows[row].node_index].id == active)
                {
                    return (int32_t)row;
                }
            }
            return -1;
        }

        // Click semantics, shared by the mouse and the keyboard so a shift-arrow builds the
        // same selection a shift-click does.
        void _tree_apply_selection(tree_t *tree, const tree_node_t *nodes, const _tree_row_t *rows, uint32_t row_count, uint32_t row, bool additive, bool range, bool multiple_selection, tree_event_t *event)
        {
            // The rule itself is `_selection_press`, shared with every other list-shaped component
            // here; what is left is mapping its positions back to this tree's ids. The anchor
            // stands in as the cursor while there is no range in progress, which is what makes a
            // shift-press after `tree_reveal` - or after the caller set `active` itself - range
            // from where the person can see the ring.
            uint64_t anchor_id = tree->anchor ? tree->anchor : tree->active;
            int32_t anchor = _tree_active_row(nodes, rows, row_count, anchor_id);
            _selection_press_t press = _selection_press(anchor, row, additive, range, multiple_selection);
            if (press.replace && _id_set_range_room(&tree->selection, press.low, press.high)) // refused: the selection as it was, said
            {
                tree->selection.length = 0;
                for (uint32_t scan = press.low; scan <= press.high; scan++)
                {
                    _id_set_listed(&tree->selection, nodes[rows[scan].node_index].id, true); // into the room had
                }
            }
            else if (press.toggle)
            {
                uint64_t id = nodes[rows[press.low].node_index].id;
                _id_set_listed(&tree->selection, id, !_id_listed(tree->selection.data, tree->selection.length, id));
            }
            tree->active = nodes[rows[row].node_index].id; // the cursor always follows the press
            if (press.set_anchor)
            {
                tree->anchor = tree->active;
            }
            event->selection_changed = true;
        }

        void clear_tree(tree_t *tree)
        {
            if (!tree)
            {
                return;
            }
            list_free(&tree->expanded);
            list_free(&tree->selection);
            *tree = {};
        }

        bool tree_selected(const tree_t &tree, uint64_t id)
        {
            return _id_listed(tree.selection.data, tree.selection.length, id);
        }

        void tree_select(tree_t *tree, uint64_t id)
        {
            if (!tree || id == 0)
            {
                return;
            }
            _tree_ensure_lists(tree);
            _id_set_listed(&tree->selection, id, true);
        }

        void tree_deselect(tree_t *tree, uint64_t id)
        {
            if (!tree)
            {
                return;
            }
            _id_set_listed(&tree->selection, id, false);
        }

        void tree_deselect_all(tree_t *tree)
        {
            if (tree)
            {
                tree->selection.length = 0;
            }
        }

        bool tree_expanded(const tree_t &tree, uint64_t id)
        {
            return _tree_row_expanded(tree, id);
        }

        void tree_expand(tree_t *tree, uint64_t id, bool expanded)
        {
            if (!tree || id == 0)
            {
                return;
            }
            _tree_ensure_lists(tree);
            _tree_write_expanded(tree, id, expanded);
        }

        void tree_reveal(tree_t *tree, uint64_t id)
        {
            if (!tree || id == 0)
            {
                return;
            }
            _tree_ensure_lists(tree);
            tree->selection.length = 0;
            _id_set_listed(&tree->selection, id, true);
            tree->active = id;
            tree->anchor = id;    // a reveal starts a fresh range, as a plain press does
            tree->_reveal = true; // the next tree_view expands the ancestors and scrolls - it is what has the nodes
        }

        void tree_rename(tree_t *tree, uint64_t id, const char *text)
        {
            if (!tree || id == 0)
            {
                return;
            }
            tree->rename_id = id;
            tree->rename_text[0] = 0;
            if (text)
            {
                size_t length = strlen(text);
                if (length >= sizeof(tree->rename_text))
                {
                    length = sizeof(tree->rename_text) - 1;
                }
                memcpy(tree->rename_text, text, length);
                tree->rename_text[length] = 0;
            }
            tree->_rename_focus = true;
        }

        // ---- the component ---------------------------------------------------------------

        // Only the rows the viewport shows are declared, with a spacer standing in for the
        // rest above and below - the pattern the inspector's lists already use. A virtual
        // container is for content whose *extent* cannot be known before it is declared; a
        // tree's is row_count * row_height, known before anything is laid out, and doing it
        // here keeps every row's interaction readable during declaration, which is what lets
        // this call return what happened on the frame it happened. Two rows of slack cover
        // the frame after a resize, where the viewport read back is still the old one.
        constexpr uint32_t TREE_SLACK_ROWS = 2;
        constexpr float32_t TREE_GUIDE_CLEARANCE = 0.25f;
        constexpr const char *TREE_STATE_KIND = "ui.tree";
        constexpr const char *TREE_FRAME_KIND = "ui.tree.frame";

        // What the tree keeps that is not the caller's: the type-ahead word being built. It does
        // not belong in tree_t: a caller persisting its tree through a settings record has no
        // business storing half a typed word. Whether the keyboard is driving - which decides if
        // the active row wears its outline - is the core's `item_t::show_focus`, not a flag here.
        struct _tree_state_t
        {
            _list_typed_t typed;
        };

        static state_kind_t _tree_kind(context_t owner)
        {
            return register_state(owner, TREE_STATE_KIND, sizeof(_tree_state_t), alignof(_tree_state_t), state_lifetime_t::while_declared);
        }

        // **What a frame of the tree says to the frame after, and no state**:
        // two pointers into the frame's own memory, a `frame` kind's, written by every frame that
        // has them and gone when one does not. Kept in the tree's own entry they were other bytes
        // every frame - the frame arenas take turns - and a tree whose rows carry a drag never
        // let its context rest; and nothing a frame with no input reads is in them.
        struct _tree_frame_t
        {
            // The frame's record of what a drag from a row carries (the lists'), which the
            // provider is asked out of in the next frame's input: read once, the frame after.
            const _list_drag_t *carried;
            // The rows this frame declared, where they take drops, for the frame after to ask
            // which of them a drop was told on (the lists' own).
            const _list_rows_t *declared;
        };

        static state_kind_t _tree_frame_kind(context_t owner)
        {
            return register_state(owner, TREE_FRAME_KIND, sizeof(_tree_frame_t), alignof(_tree_frame_t), state_lifetime_t::frame);
        }

        // The chords the tree owns while it has the keyboard and is not being renamed in.
        // Declared conditionally for the same reason a field declares Escape conditionally:
        // a chord this tree does not need must route on to whatever else wants it.
        constexpr uint32_t TREE_CHORD_COUNT = 10;
        static const chord_t TREE_CHORDS[TREE_CHORD_COUNT] = {
            {application::key_t::down, MODIFIER_ANY},
            {application::key_t::up, MODIFIER_ANY},
            {application::key_t::home, MODIFIER_ANY},
            {application::key_t::end, MODIFIER_ANY},
            {application::key_t::page_down, MODIFIER_ANY},
            {application::key_t::page_up, MODIFIER_ANY},
            {application::key_t::right, 0},
            {application::key_t::left, 0},
            {application::key_t::enter, 0},
            {application::key_t::f2, 0},
        };
        static_assert(sizeof(tree_t::rename_text) == LIST_RENAME_CAPACITY, "the lists' rename keeps what its field was given at the size of tree_t::rename_text");

        // The row's geometry, all of it derived from the theme so a denser theme gives a
        // denser tree. The gutter is one em: the expander column, and an icon's width.
        struct _tree_geometry_t
        {
            float32_t row_height;
            float32_t padding; // the row's own inset at either end
            float32_t gap;
            float32_t gutter;
            float32_t indent;   // one depth level
            float32_t trailing; // the inset at the far end: the padding, plus what a thumb covers when there is one
        };

        static _tree_geometry_t _tree_geometry(builder_t builder)
        {
            _metrics_t metrics = _metrics(builder);
            _tree_geometry_t geometry = {};
            geometry.row_height = metrics.control_height;
            geometry.padding = metrics.padding_x;
            geometry.gap = metrics.spacing_x * 0.5f;
            geometry.gutter = metrics.font_size;
            geometry.indent = geometry.gutter + geometry.gap;
            geometry.trailing = geometry.padding;
            return geometry;
        }

        // The expander mark, pointing down when the subtree is open and right when it is not.
        // Drawn rather than taken from an icon set: it is two strokes, and a tree that needed
        // an icon set registered before it could show an expander would be a poor tree.
        static void _tree_twisty(render_buffer_t buffer, vector2_t center, float32_t size, color_t color, bool open)
        {
            float32_t half = size * 0.5f;
            vector2_t arms[3] = {};
            if (open)
            {
                arms[0] = {center.x - half, center.y - half * 0.5f};
                arms[1] = {center.x, center.y + half * 0.5f};
                arms[2] = {center.x + half, center.y - half * 0.5f};
            }
            else
            {
                arms[0] = {center.x - half * 0.5f, center.y - half};
                arms[1] = {center.x + half * 0.5f, center.y};
                arms[2] = {center.x - half * 0.5f, center.y + half};
            }
            stroke_t stroke = {};
            stroke.paint = solid(color);
            stroke.width = points(1.5f);
            stroke.join = shapes::join_t::round;
            stroke.cap = shapes::cap_t::round;
            add_stroke(buffer, arms, 3, stroke);
        }

        // The branch guides, the classic file-tree shape, drawn into the row's own buffer:
        // through-lines for the shallower levels whose subtree continues below (guide_mask),
        // and at the parent's column a branch into this row - full height while siblings
        // follow, stopping at the elbow on the last child. The column sits under the parent's
        // *icon*, which puts it exactly on this row's own expander centre, so branches and
        // expanders read as one drawing; where a row's own chevron sits on that line the line
        // breaks around it rather than running through the mark.
        static void _tree_guide_lines(render_buffer_t buffer, const _tree_geometry_t &geometry, const _tree_row_t &row, uint32_t depth, bool has_children, color_t color, float32_t width)
        {
            PYCO_UNUSED(width);
            float32_t middle = geometry.row_height * 0.5f;
            float32_t column = geometry.gutter + geometry.gap; // expander column -> icon column
            for (uint32_t level = 0; level + 1 < depth && level < 32; level++)
            {
                if ((row.guide_mask >> level) & 1u)
                {
                    float32_t x = geometry.padding + geometry.indent * (float32_t)level + column + geometry.gutter * 0.5f;
                    vector2_t line[2] = {{x, 0.0f}, {x, geometry.row_height}};
                    stroke_t stroke = {};
                    stroke.paint = solid(color);
                    stroke.width = pixels(1.0f);
                    add_stroke(buffer, line, 2, stroke);
                }
            }
            if (depth == 0 || depth - 1 >= 32)
            {
                return;
            }
            float32_t branch = geometry.padding + geometry.indent * (float32_t)(depth - 1) + column + geometry.gutter * 0.5f;
            stroke_t stroke = {};
            stroke.paint = solid(color);
            stroke.width = pixels(1.0f);
            if (has_children)
            {
                float32_t clearance = geometry.gutter * TREE_GUIDE_CLEARANCE + geometry.gap;
                vector2_t above[2] = {{branch, 0.0f}, {branch, middle - clearance}};
                add_stroke(buffer, above, 2, stroke);
                if (!row.last_child)
                {
                    vector2_t below[2] = {{branch, middle + clearance}, {branch, geometry.row_height}};
                    add_stroke(buffer, below, 2, stroke);
                }
                return;
            }
            vector2_t down[2] = {{branch, 0.0f}, {branch, row.last_child ? middle : geometry.row_height}};
            add_stroke(buffer, down, 2, stroke);
            float32_t stub = geometry.padding + geometry.indent * (float32_t)depth + geometry.gutter + geometry.gap * 0.5f;
            vector2_t across[2] = {{branch, middle}, {stub, middle}};
            add_stroke(buffer, across, 2, stroke);
        }

        // Everything one row's declaration needs, so the row function takes one argument and
        // the caller's loop stays a loop.
        struct _tree_pass_t
        {
            tree_t *tree;
            const tree_node_t *nodes;
            const _tree_row_t *rows;
            uint32_t row_count;
            const tree_options_t *options;
            tree_event_t *event;
            _tree_geometry_t geometry;
            uint64_t tree_id;
            bool filtering;
            bool show_active;    // the keyboard is what is driving the tree: the active row is outlined
            bool drag_from_here; // the drag in flight is one of this tree's rows: the rows take a drop only then
            uint64_t dragged;    // ... and the node it began on, out of the drag's own bytes; 0 = none of this tree's
            const void *carried; // ... and those bytes, which name every row it carries: what "among those dragged" is asked of
            size_t carried_size;
            const char *const *announces; // what a row's source announces: the lists' own format, then the app's
            _list_drag_t *carries;        // the frame's record of a drag from a row - what is selected, and the rows in tree order - for **every** drag a row sources, the reorder's too: what the frame after makes the selection from. null = no row sources one
            bool provides;                // ... and such a drag carries the app's formats (drag_provide), which every row's own record then points at
            bool springs;                 // the drag in flight is one the tree's rows take: a shut folder it is held over opens
            bool rename_ended;            // a rename finished in a row this frame, and the keyboard has to come back
            uint64_t drag_began;          // the row a drag of the tree's began on in this frame's events
            _list_rows_t *declares;       // the rows this frame declares, written down for the next one; null = the rows take no drop
            // `drop_block`: each shown row's parent row, row_count where it has none - one pass by depth over this
            // frame's rows; null without the option. Then the row a drag is over (row_count = none), what it aims at, how
            // far that aim's block of shown rows runs, whether a drop there would do nothing, and the block's element.
            const uint32_t *parents;
            uint32_t hovered;
            uint32_t aim;
            uint32_t block_end;
            bool no_op;
            uint64_t block_id;
        };

        // **A row's name and id**: named by what it says and keyed by where it is - one helper for the row's box and every
        // lookup of it, so the two cannot part.
        static const char *_tree_row_name(const tree_node_t &node) { return node.label ? node.label : ""; }
        static uint64_t _tree_row_id(builder_t builder, const tree_node_t &node) { return id(builder, _tree_row_name(node), node.id); }

        // Whether a node is among the rows the drag in flight carries, out of the drag's own bytes: never the selection.
        static bool _tree_among_dragged(const _tree_pass_t *pass, uint64_t node)
        {
            return pass->dragged != 0 && _list_drag_carries(pass->carried, pass->carried_size, pass->tree_id, node);
        }

        // **Each shown row's parent**, by depth, in one pass: the row last seen one level up. A row deeper than
        // the one before by more than a level - a caller's array that skips one - has no parent to ask, and neither do
        // the rows under it; so a depth indexes the open chain only where it stands, and the chain never outgrows the rows.
        static const uint32_t *_tree_parents(const tree_node_t *nodes, const _tree_row_t *rows, uint32_t row_count, allocator_t *allocator)
        {
            uint32_t *parents = allocate_array<uint32_t>(allocator, row_count ? row_count : 1);
            uint32_t *open = allocate_array<uint32_t>(allocator, row_count ? row_count : 1); // the row standing at each depth so far
            if (!parents || !open)
            {
                return nullptr;
            }
            uint32_t open_count = 0;
            for (uint32_t row = 0; row < row_count; row++)
            {
                uint32_t depth = nodes[rows[row].node_index].depth;
                if (depth > open_count)
                {
                    parents[row] = row_count; // a level skipped: nothing to hand a drop to
                    continue;
                }
                parents[row] = depth > 0 ? open[depth - 1] : row_count;
                open[depth] = row;
                open_count = depth + 1;
            }
            return parents;
        }

        // **The row a drop on `row` aims at**; row_count = none. Itself where it takes `drop_target` and is not among
        // those dragged - the rule without the option; under `drop_block`, a row that takes none hands it to its parent's
        // row where that one takes it, and never further.
        static uint32_t _tree_aim(const _tree_pass_t *pass, uint32_t row)
        {
            const tree_node_t &node = pass->nodes[pass->rows[row].node_index];
            if (!pass->options->drop_target)
            {
                return pass->row_count;
            }
            if (!node.no_drop)
            {
                return _tree_among_dragged(pass, node.id) ? pass->row_count : row;
            }
            if (!pass->options->drop_block || !pass->parents)
            {
                return pass->row_count;
            }
            uint32_t parent = pass->parents[row];
            if (parent >= pass->row_count)
            {
                return pass->row_count; // depth 0, or no parent to ask
            }
            const tree_node_t &above = pass->nodes[pass->rows[parent].node_index];
            return above.no_drop || _tree_among_dragged(pass, above.id) ? pass->row_count : parent;
        }

        // **A drop that would do nothing**, for a drag that is this tree's own, by what its bytes name: the aim
        // among those dragged or under one, or every row it carries already a child of the aim - counted from the aim's
        // side, its shown children that are carried against how many are; a carried row not shown is no child of it.
        static bool _tree_drop_no_op(const _tree_pass_t *pass)
        {
            for (uint32_t scan = pass->aim; scan < pass->row_count; scan = pass->parents[scan])
            {
                if (_tree_among_dragged(pass, pass->nodes[pass->rows[scan].node_index].id))
                {
                    return true;
                }
            }
            uint32_t carried = _list_drag_count(pass->carried, pass->carried_size, pass->tree_id);
            uint32_t depth = pass->nodes[pass->rows[pass->aim].node_index].depth;
            uint32_t children = 0;
            for (uint32_t row = pass->aim + 1; row <= pass->block_end; row++)
            {
                const tree_node_t &node = pass->nodes[pass->rows[row].node_index];
                children += node.depth == depth + 1 && _tree_among_dragged(pass, node.id) ? 1u : 0u;
            }
            return carried > 0 && children == carried;
        }

        // The node a row of **this** tree being dragged over a row - or dropped on it - carries; 0
        // when no such drag is. The bytes say whose they are, and a node id is an id only in its
        // own tree: one carried out of another tree is not handed to this one's caller, whatever
        // let that drag reach the row. Nothing does today - a row takes a drop only while the drag
        // in flight is its own tree's, and the core honours a declaration for the one drag it was
        // made in view of - so this is the rule said where the node is read rather than left to
        // those two.
        static uint64_t _tree_dragged_node(const item_t &row, uint64_t tree_id)
        {
            if (!(row.drag_over || row.dropped) || !format_matches(LIST_ITEM_FORMAT.text, row.drop.format))
            {
                return 0;
            }
            return _list_drag_from(row.drop.data, row.drop.size, tree_id);
        }

        // A row's icon's paint, the one rule for the row and its rename: its own color where it has one - kept at
        // SECONDARY_GLYPH_ALPHA where dimmed - else the text's, muted where dimmed. The label never takes the color.
        static paint_t _tree_icon_paint(const theme_t &tokens, const tree_node_t &node)
        {
            if (node.icon_color.a > 0.0f)
            {
                return solid(node.dimmed ? _fade(node.icon_color, SECONDARY_GLYPH_ALPHA) : node.icon_color);
            }
            return solid(node.dimmed ? tokens.text_muted : tokens.text);
        }

        // A row's label's and badge's paint, by the icon's rule: the node's own color where it has one - kept at
        // SECONDARY_GLYPH_ALPHA where dimmed - else `fallback` (the text's for a label, muted for a badge), muted where
        // dimmed.
        static paint_t _tree_text_paint(const theme_t &tokens, const tree_node_t &node, color_t own, color_t fallback)
        {
            if (own.a > 0.0f)
            {
                return solid(node.dimmed ? _fade(own, SECONDARY_GLYPH_ALPHA) : own);
            }
            return solid(node.dimmed ? tokens.text_muted : fallback);
        }

        // One row: its fill, its guides, its expander, its icon, its label and its badge, and
        // the presses all three of those can take. The row's own state is read before its box
        // is handed over, as every control here does, so a click shows its selection on the
        // frame it happens rather than the frame after.
        static void _tree_row_declare(builder_t builder, _tree_pass_t *pass, uint32_t row, source_t source)
        {
            const theme_t &tokens = theme(builder);
            const _tree_geometry_t &geometry = pass->geometry;
            tree_t *tree = pass->tree;
            const _tree_row_t &data = pass->rows[row];
            const tree_node_t &node = pass->nodes[data.node_index];
            bool expanded = node.has_children && (pass->filtering || _tree_row_expanded(*tree, node.id));
            bool selected = _id_listed(tree->selection.data, tree->selection.length, node.id);

            // The rename field takes the row's label over, its expander's column and its icon kept
            // where they stand - the icon in the row's own paint, as every tree keeps it while a name
            // is edited - so the name being edited does not move. It is a tab stop like any
            // text-taking element, and the tree's chords are not declared while it is up, so the
            // arrows are the caret's.
            if (tree->rename_id != 0 && tree->rename_id == node.id)
            {
                begin_box(builder, {.id = "rename", .key = node.id, .width = grow(), .height = fixed(geometry.row_height), .direction = direction_t::row, .align_y = alignment_t::center}, source);
                spacer(builder, geometry.padding + geometry.indent * (float32_t)node.depth + geometry.gutter + geometry.gap);
                if (node.figures && node.icon < node.figures->count)
                {
                    icon(builder, *node.figures, node.icon, {.size = geometry.gutter, .paint = _tree_icon_paint(tokens, node), .source = source}, source);
                    spacer(builder, geometry.gap);
                }
                _list_rename_t typed = _list_rename_field(builder, tree->rename_text, sizeof(tree->rename_text), &tree->_rename_focus, source);
                spacer(builder, geometry.padding);
                end_box(builder);
                if (typed.renamed)
                {
                    pass->event->renamed = node.id; // the name is another than the field was given
                }
                if (typed.ended)
                {
                    tree->rename_id = 0;
                    // The field goes with the rename, and the keyboard would go with the field:
                    // the tree would be dead to its own arrows until it was clicked again,
                    // which is not what Enter or Escape on a rename does anywhere. Not where
                    // the field lost the keyboard because something else was pressed - that
                    // press is what says where it went.
                    pass->rename_ended = pass->rename_ended || typed.keyboard;
                }
                return;
            }

            // Named by what it says and keyed by where it is, the rule every cell a test or
            // the inspector has to find follows: two files called "readme.md" in one tree are
            // one name and two ids, and the key is what tells them apart.
            const char *label = _tree_row_name(node);
            uint64_t row_id = _tree_row_id(builder, node);
            _list_rows_add(pass->declares, node.id, row_id);
            item_t before = interaction(builder, row_id);
            box_t box = {};
            box.id = label;
            box.key = node.id;
            box.width = grow();
            box.height = fixed(geometry.row_height);
            box.direction = direction_t::row;
            box.align_y = alignment_t::center;
            // **Square**, because a row spans the whole width of the tree. A rounded fill needs
            // room either side of it to read as a shape - the corners of a full-width one land on
            // the container's own edges and leave four unpainted notches, which reads as a
            // drawing mistake rather than as a selection. Every other full-width row in the
            // library (the table's, the property grid's) is square for the same reason; this one
            // was the exception.
            box.source = source;
            {
                color_t rest = selected ? tokens.surface_active : color_t{};
                color_t fill = _state_fill(builder, before.id, before.state, rest, tokens.surface_hovered, tokens.surface_active, rest);
                if (fill.a > 0.0f)
                {
                    box.style.fill = solid(fill);
                }
            }
            // The active row carries the focus ring while the *keyboard* is driving: it is the
            // row the arrows move from, which is a different thing from the rows selected, and
            // a mouse user has no use for it.
            if (pass->show_active && tree->active == node.id)
            {
                box.style.border = solid(tokens.focus_ring);
                box.style.border_width = pixels(1.0f);
            }
            // no_blur: the keyboard belongs to the tree, and a press on a row must not take it
            // away before the tree asks for it back below.
            item_options_t taken = {};
            taken.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
            // `drag_rows`: the row carries its node in the tree's own format, moved and pictured by
            // its icon and label, and takes a row of this tree - only while the drag in flight is
            // one, which is the tree deciding by what a drag carries. Copied at declaration, so the
            // stack is where they belong.
            drag_source_t row_source = {};
            drop_target_t row_target = {};
            // **Every drag a row sources names its tree, its row and every row it carries**
            // (`LIST_ITEM_FORMAT`): it is the reorder's payload under `drag_rows` - the node
            // comes back out of the bytes on the row it is dropped on, and the tree's id is what
            // keeps one tree's rows from lighting under a row dragged out of another - and for
            // every drag it is how the tree knows the drag in flight as its own, and which of
            // its rows are among those dragged. Announced now and built at the threshold by the
            // lists' provider, which is handed this row - and the app's formats with it, from
            // the same record. **One drag, one set of operations**: the app's, and a move as well
            // where the reorder is carried.
            if (pass->carries)
            {
                row_source.formats = pass->announces;
                row_source.format_count = 1 + (pass->provides ? pass->options->drag_format_count : 0);
                row_source.provide = _list_drag_provide;
                row_source.user_data = _list_drag_item(frame_allocator(builder), pass->carries, node.id); // the frame's: read in the next frame's input, whatever became of the tree
            }
            if (pass->options->drag_rows)
            {
                row_source.operations = application::DROP_MOVE;
            }
            if (pass->provides)
            {
                row_source.operations |= pass->options->drag_operations ? pass->options->drag_operations : application::DROP_COPY;
            }
            if (pass->carries)
            {
                // how many are carried: the selection when this row is in it, this row alone when not
                row_source.image = {.figures = node.figures, .icon = node.icon, .label = node.label, .count = pass->provides && selected ? tree->selection.length : 1};
                taken.drag_source = &row_source;
            }
            // **One target, by what the drag in flight is.** This tree's own row under
            // `drag_rows` is the reorder and nothing else; any other drag is offered what the
            // app says its rows take, unless this row takes none of it - or is **among those
            // dragged**: the rows the drag's own bytes name - the row it began on and, where that
            // was in the selection as the drag began, every row selected then. Asked of the bytes
            // and of nothing else: the selection may have moved since, by a key or by the app,
            // and what a drag carries does not. Nothing is offered as a place to drop into
            // itself, so a selected folder does not light under its own selection, and what lies
            // behind it is whatever lies behind a row that takes nothing. A courtesy and not a
            // guarantee: a folder moved into its own *descendant* is the app's to refuse, the row
            // there not being dragged.
            uint32_t aim = _tree_aim(pass, row); // itself, its parent under `drop_block`, or none
            bool app_target = false;
            if (pass->options->drag_rows && pass->drag_from_here)
            {
                static const char *const ITEM_FORMATS[1] = {LIST_ITEM_FORMAT.text};
                row_target.formats = ITEM_FORMATS;
                row_target.format_count = 1;
                row_target.operations = application::DROP_MOVE;
                taken.drop_target = &row_target;
                taken.no_drop_highlight = true; // what a drop on a row means - before, into, after - is a line the caller draws, not a wash over the row
            }
            else if (pass->options->drop_target && aim < pass->row_count)
            {
                taken.drop_target = pass->options->drop_target;
                app_target = true;
                if (row == pass->hovered)
                {
                    // **The block lights, not the row**: the element over the aim and its shown rows, or the row
                    // itself (0) where the aim has nothing shown under it; nothing where the drop would do nothing.
                    taken.drop_highlight = pass->block_id;
                    taken.no_drop_highlight = pass->no_op;
                }
            }
            // A shut folder under a drag the tree's rows take is told how long the drag is held
            // over it, and opens for it (below).
            taken.drag_hover = pass->springs && node.has_children && !expanded;
            taken.no_blur = true;
            taken.no_focus_ring = true;
            taken.role = role_t::tree_item;
            taken.label = node.label;
            taken.cursor = pass->options->row_cursor; // arrow unless the caller says its rows act
            item_t row_item = begin_item(builder, box, taken, source);
            if (row_item.hovered)
            {
                pass->event->hovered = node.id;
            }
            if (!pass->options->hide_guides && node.depth > 0)
            {
                _tree_guide_lines(element_render(builder, row_item.element), geometry, data, node.depth, node.has_children, tokens.text_muted, 1.0f);
            }

            spacer(builder, geometry.padding + geometry.indent * (float32_t)node.depth);
            if (node.has_children && !pass->filtering)
            {
                // Its own item inside the row's: the innermost one is what a press activates,
                // so a press here toggles and never selects, and the row needs no geometry test
                // to tell the two apart.
                item_t twisty = item(builder, {.id = "twisty", .width = fixed(geometry.gutter), .height = grow(), .source = source},
                                     {.no_blur = true, .no_focus_ring = true, .cursor = pass->options->row_cursor, .role = role_t::button, .label = expanded ? "collapse" : "expand"},
                                     source);
                _tree_twisty(element_render(builder, twisty.element), {geometry.gutter * 0.5f, geometry.row_height * 0.5f}, geometry.gutter * 0.5f, tokens.text_muted, expanded);
                if (twisty.clicked)
                {
                    _tree_write_expanded(tree, node.id, !expanded);
                    pass->event->toggled = node.id;
                    // A part of the tree, as its row is: the click gives the tree the keyboard
                    // - the row's own click did, and the chevron beside it did not.
                    focus(builder, pass->tree_id, focus_reason_t::pointer);
                }
            }
            else
            {
                spacer(builder, geometry.gutter);
            }
            spacer(builder, geometry.gap);
            if (node.figures && node.icon < node.figures->count)
            {
                icon(builder, *node.figures, node.icon, {.size = geometry.gutter, .paint = _tree_icon_paint(tokens, node), .source = source}, source);
                spacer(builder, geometry.gap);
            }
            text(builder, label,
                 {.truncate = pyco::text::truncate_t::end,
                  .width = grow(),
                  .style = {.text = _tree_text_paint(tokens, node, node.label_color, tokens.text)},
                  .highlights = node.highlights, // the caller's lit runs: a match's letters in the label
                  .highlight_count = node.highlights ? node.highlight_count : 0u,
                  .source = source},
                 source);
            if (node.badge && node.badge[0] != 0)
            {
                spacer(builder, geometry.gap);
                text(builder, node.badge, {.style = {.text = _tree_text_paint(tokens, node, node.badge_color, tokens.text_muted)}, .source = source}, source);
            }
            // Inside the row and before its trailing inset, so what the caller declares lands
            // at the trailing edge and is a nested item like the expander: a press on it takes
            // the press and the row is not selected by it.
            if (pass->options->row_callback)
            {
                tree_row_t info = {};
                info.id = node.id;
                info.node_index = data.node_index;
                info.depth = node.depth;
                info.item = row_item;
                info.drop_source = _tree_dragged_node(row_item, pass->tree_id);
                info.drop_into = app_target && aim < pass->row_count && (row_item.drag_over || row_item.dropped) ? pass->nodes[pass->rows[aim].node_index].id : 0;
                info.content_x = geometry.padding + geometry.indent * (float32_t)node.depth;
                info.indent = geometry.indent;
                info.selected = selected;
                info.expanded = expanded;
                spacer(builder, geometry.gap);
                pass->options->row_callback(pass->options->user_data, builder, info);
            }
            spacer(builder, geometry.trailing);
            end_box(builder);

            // **A shut folder springs open** under a drag held over it for DRAG_SPRING_DELAY, and
            // stays open: how a drag reaches a row that was inside it. It says so as the expander's
            // press does - an app that loads a folder's children when it opens has to hear it.
            // **Shut is asked here as well as where the row asks for the dwell** (`drag_hover`,
            // above), and it is no second copy: in the frame after a folder springs open its row
            // is still told the dwell by the frame before's record - an item's options are read a
            // frame late - and asked again there it would be opened, and said, a second time.
            if (node.has_children && !expanded && drag_sprung(builder, row_item)) // asked only of a folder that is shut: the question asks for the frame it is answered in
            {
                _tree_write_expanded(tree, node.id, true);
                pass->event->toggled = node.id;
            }
            // A drag that begins on a row: what it carries becomes the selection, once every row
            // has said what it has to say (`tree_view`, after the rows).
            if (row_item.drag_started && (pass->options->drag_rows || pass->carries))
            {
                pass->drag_began = node.id;
            }
            // A press anywhere else on the row selects; the modifiers are the frame's, never
            // the OS's live state. A double click activates - or toggles a parent, which is
            // what a double click on a folder does everywhere.
            if (row_item.clicked)
            {
                uint32_t held = modifiers(builder);
                _tree_apply_selection(tree, pass->nodes, pass->rows, pass->row_count, row, (held & application::MODIFIER_CONTROL) != 0 || (held & application::MODIFIER_SUPER) != 0,
                                      (held & application::MODIFIER_SHIFT) != 0, pass->options->multiple_selection, pass->event);
                focus(builder, pass->tree_id, focus_reason_t::pointer);
            }
            if (row_item.double_clicked)
            {
                if (node.has_children && !pass->filtering)
                {
                    _tree_write_expanded(tree, node.id, !expanded);
                    pass->event->toggled = node.id;
                }
                else
                {
                    pass->event->activated = node.id;
                }
            }
            if (row_item.right_clicked)
            {
                // A context click on an unselected row selects it first: acting on something
                // that is not visibly selected is how a menu deletes the wrong node.
                if (!selected)
                {
                    _tree_apply_selection(tree, pass->nodes, pass->rows, pass->row_count, row, false, false, pass->options->multiple_selection, pass->event);
                }
                pass->event->context_menu = node.id;
                focus(builder, pass->tree_id, focus_reason_t::pointer);
            }
        }

        tree_event_t tree_view(builder_t builder, tree_t *tree, const tree_node_t *nodes, uint32_t count, const tree_options_t &options, source_t source)
        {
            tree_event_t event = {};
            if (!tree)
            {
                set_error("ui::tree_view: a tree_t is required");
                return event;
            }
            _tree_ensure_lists(tree);
            if (!nodes)
            {
                count = 0;
            }

            context_t owner = context(builder);
            state_kind_t kind = _tree_kind(owner);
            // The state struct is the identity, exactly as it was: one tree_t is one tree,
            // wherever in the tree of elements it is declared.
            uint64_t tree_id = id(builder, "tree", (uint64_t)(uintptr_t)tree);
            uint64_t rows_id = child_id(tree_id, "rows");
            const _tree_state_t *stored = (const _tree_state_t *)state(builder, tree_id, kind);
            _tree_state_t live = stored ? *stored : _tree_state_t{};
            state_kind_t frame_kind = _tree_frame_kind(owner);
            const _tree_frame_t *previous = (const _tree_frame_t *)state(builder, tree_id, frame_kind); // the frame before's word, or none

            _tree_geometry_t geometry = _tree_geometry(builder);
            bool filtering = options.filter && options.filter[0] != 0;

            if (tree->_reveal && tree->active != 0)
            {
                // Reveal expands the ancestors first, or the row to scroll to is not there.
                // Depth-first order makes the walk linear: going up from the node, the first
                // row with a smaller depth is its parent.
                for (uint32_t index = 0; index < count; index++)
                {
                    if (nodes[index].id != tree->active)
                    {
                        continue;
                    }
                    uint32_t want_depth = nodes[index].depth;
                    for (uint32_t scan = index; scan > 0 && want_depth > 0; scan--)
                    {
                        const tree_node_t &above = nodes[scan - 1];
                        if (above.depth < want_depth)
                        {
                            want_depth = above.depth;
                            _tree_write_expanded(tree, above.id, true);
                        }
                    }
                    break;
                }
            }

            allocator_t *temporary = allocator_temporary();
            _tree_row_t *rows = count > 0 ? allocate_array<_tree_row_t>(temporary, count) : nullptr;
            uint32_t row_count = 0;
            if (count > 0 && !rows)
            {
                // **Its rows' room refused** (by the convention for a frame that met a refusal): said
                // where it happens, the frame marked refused - so nothing it did not declare is released, and the selection
                // and the expanded set are left as they are - and no row declared this frame; the next frame with room
                // draws them whole.
                set_error("ui: tree_view: the room for %u rows was refused: none is declared this frame", count);
                mark_refused(builder);
            }
            else
            {
                row_count = _tree_flatten(nodes, count, tree->expanded.data, tree->expanded.length, tree->default_expanded, options.filter, rows);
            }

            // The tree itself is one item: it carries the keyboard for every row, which is why
            // no row is focusable and why the arrows are the tree's chords rather than the
            // core's focus order. text_input, and no editor behind it, is what makes the
            // type-ahead read what was typed under any keyboard layout. The chords are declared
            // only while it has the keyboard and nothing in it is being renamed - a rename
            // field's arrows are the caret's - and under a rename it declares the lists' one
            // chord for it, Escape: the field's while it has something to put back, being the
            // inner one, and the tree's where it has not. The tree declared nothing at all
            // there once, and F2 then Escape left the field up with the keyboard in it.
            item_t before = interaction(builder, tree_id);
            if (tree->rename_id != 0 && _list_rename_escaped(before))
            {
                tree->rename_id = 0;
                focus(builder, tree_id, focus_reason_t::keyboard); // the person was at the keyboard: this is it asking
            }
            bool renaming = tree->rename_id != 0;
            item_options_t keys = {};
            keys.focusable = true;
            keys.tab_stop = true;
            keys.text_input = !renaming;
            keys.type_ahead = true;         // what is typed here finds a row and is no value: under a carried payload the tree gives Enter, Space and the typing to the drag
            keys.no_activation_keys = true; // Enter activates a row here, it does not press the tree
            keys.no_focus_ring = true;      // the active row wears it, which is the row the arrows move from
            keys.role = role_t::list;       // the tree is the control; its rows are its items
            if (renaming)
            {
                keys.keys = LIST_RENAME_CHORDS;
                keys.key_count = PYCO_COUNT_OF(LIST_RENAME_CHORDS);
            }
            else
            {
                keys.focus_keys = TREE_CHORDS; // every frame: the frame the keyboard arrives in is routed by this one's
                keys.focus_key_count = TREE_CHORD_COUNT;
            }
            box_t frame = {};
            frame.id = "tree";
            frame.key = (uint64_t)(uintptr_t)tree;
            frame.width = grow();
            frame.height = options.height > 0.0f ? fixed(options.height) : grow();
            frame.source = source;
            item_t tree_item = begin_item(builder, frame, keys, source);

            int32_t active_row = _tree_active_row(nodes, rows, row_count, tree->active);
            bool keyboard_drove = false;
            if (tree_item.focused && row_count > 0 && !renaming)
            {
                int32_t target = -1;
                uint32_t held = modifiers(builder);
                bool range = (held & application::MODIFIER_SHIFT) != 0;
                element_result_t rows_was = element_result(builder, rows_id);
                float32_t viewport = rows_was.rectangle.height / rows_was.scale; // last frame's pixels, by the scale they were solved at
                uint32_t page = (uint32_t)maximum(1.0f, viewport / geometry.row_height - 1.0f);
                for (uint32_t index = 0; index < tree_item.key_count; index++)
                {
                    const key_event_t &pressed = tree_item.keys[index];
                    switch (pressed.key)
                    {
                    case application::key_t::down:
                        target = active_row < 0 ? 0 : (active_row + 1 < (int32_t)row_count ? active_row + 1 : active_row);
                        break;
                    case application::key_t::up:
                        target = active_row < 0 ? (int32_t)row_count - 1 : (active_row > 0 ? active_row - 1 : 0);
                        break;
                    case application::key_t::home:
                        target = 0;
                        break;
                    case application::key_t::end:
                        target = (int32_t)row_count - 1;
                        break;
                    case application::key_t::page_down:
                        target = active_row < 0 ? 0 : minimum((uint32_t)active_row + page, row_count - 1);
                        break;
                    case application::key_t::page_up:
                        target = active_row < 0 ? 0 : (active_row > (int32_t)page ? active_row - (int32_t)page : 0);
                        break;
                    case application::key_t::right:
                        if (active_row >= 0 && !filtering)
                        {
                            const tree_node_t &node = nodes[rows[active_row].node_index];
                            if (node.has_children && !_tree_row_expanded(*tree, node.id))
                            {
                                _tree_write_expanded(tree, node.id, true);
                                event.toggled = node.id;
                            }
                            else if (node.has_children && active_row + 1 < (int32_t)row_count)
                            {
                                target = active_row + 1; // already open: step into the first child
                            }
                        }
                        break;
                    case application::key_t::left:
                        if (active_row >= 0 && !filtering)
                        {
                            const tree_node_t &node = nodes[rows[active_row].node_index];
                            if (node.has_children && _tree_row_expanded(*tree, node.id))
                            {
                                _tree_write_expanded(tree, node.id, false);
                                event.toggled = node.id;
                            }
                            else if (node.depth > 0)
                            {
                                // Collapsed already: Left walks OUT to the parent, the only
                                // way to leave a subtree without the mouse.
                                for (int32_t scan = active_row - 1; scan >= 0; scan--)
                                {
                                    if (nodes[rows[scan].node_index].depth < node.depth)
                                    {
                                        target = scan;
                                        break;
                                    }
                                }
                            }
                        }
                        break;
                    case application::key_t::enter:
                        if (active_row >= 0)
                        {
                            event.activated = nodes[rows[active_row].node_index].id;
                        }
                        break;
                    case application::key_t::f2:
                        if (active_row >= 0)
                        {
                            tree_rename(tree, nodes[rows[active_row].node_index].id, nodes[rows[active_row].node_index].label);
                        }
                        break;
                    default:
                        break;
                    }
                    keyboard_drove = true;
                }

                // Type-ahead: letters jump to the next row starting with what was typed, and a
                // pause begins a new word - otherwise the second search of a session would
                // still be carrying the first one's letters.
                if (tree_item.typed && tree_item.typed[0] && _list_typed(&live.typed, time(builder), tree_item.typed))
                {
                    target = _tree_type_ahead(nodes, rows, row_count, active_row, live.typed.text);
                    keyboard_drove = true;
                }

                if (target >= 0 && target < (int32_t)row_count)
                {
                    _tree_apply_selection(tree, nodes, rows, row_count, (uint32_t)target, false, range, options.multiple_selection, &event);
                    active_row = target;
                    tree->_reveal = true;
                }
            }

            if (event.toggled != 0)
            {
                // A keyboard toggle happened before anything was declared: re-flatten so this
                // frame already shows it. A mouse toggle lands during the rows below and shows
                // on the next frame, which is the usual immediate-mode beat.
                row_count = _tree_flatten(nodes, count, tree->expanded.data, tree->expanded.length, tree->default_expanded, options.filter, rows);
                active_row = _tree_active_row(nodes, rows, row_count, tree->active);
            }
            if (keyboard_drove)
            {
                // The keyboard is driving: the tree asks for the keyboard again, this time saying
                // the ring shows - which is what turns `show_focus` on from the next frame, and a
                // click turns it off again, so nothing here has to remember either.
                focus(builder, tree_id, focus_reason_t::keyboard);
            }

            element_result_t rows_was = element_result(builder, rows_id);
            float32_t viewport = rows_was.rectangle.height / rows_was.scale; // last frame's pixels, by the scale they were solved at
            scroll_offset_t offset = scroll_offset(builder, rows_id);
            if (tree->_reveal && !rows_was.refused) // a refused frame's viewport is no ground for a lasting scroll: revealed the next
            {
                if (active_row >= 0)
                {
                    // Only as far as it must move: a row already in view is left where it is,
                    // which is what keeps an arrow key from re-centring the whole list.
                    float64_t top = (float64_t)active_row * (float64_t)geometry.row_height;
                    float64_t bottom = top + (float64_t)geometry.row_height;
                    if (top < offset.y)
                    {
                        offset.y = top;
                    }
                    else if (viewport > 0.0f && bottom > offset.y + (float64_t)viewport)
                    {
                        offset.y = bottom - (float64_t)viewport;
                    }
                    set_scroll_offset(builder, rows_id, offset);
                }
                tree->_reveal = false;
            }

            // Only the rows the viewport shows, with a spacer standing in for the rest above
            // and below: the scroll extent is the whole tree, the declaration is a screenful.
            // The core's tracks are drawn *over* the far edge of the content, not beside it, so
            // the row keeps clear of what a thumb covers itself - otherwise a badge at the
            // trailing edge is drawn under the thumb instead of beside it.
            if ((float32_t)row_count * geometry.row_height > viewport && viewport > 0.0f)
            {
                geometry.trailing = geometry.padding + scrollbar_width(builder);
            }
            uint32_t first = 0;
            uint32_t last = row_count;
            _visible_window(offset.y, viewport, geometry.row_height, row_count, TREE_SLACK_ROWS, &first, &last);

            begin_box(builder, {.id = "rows", .width = grow(), .height = grow(), .overflow = overflow_t::scroll_y, .scrollbars = true, .source = source}, source);
            _tree_pass_t pass = {};
            pass.tree = tree;
            pass.nodes = nodes;
            pass.rows = rows;
            pass.row_count = row_count;
            pass.options = &options;
            pass.event = &event;
            pass.geometry = geometry;
            pass.tree_id = tree_id;
            pass.filtering = filtering;
            // The active row wears its outline while the keyboard is driving, which is the core's
            // own answer - `show_focus` is set by Tab and by a focus request that says `keyboard`,
            // and cleared by a click - plus this frame's own key, since the request it makes lands
            // at the end of the frame. A scope forcing `focused` counts as well, exactly as it
            // does for a field's border: a gallery and a golden image have no keyboard to focus
            // with, and a tree drawn as focused without the row its arrows move from is not drawn
            // as focused.
            bool forced = tree_item.state == control_state_t::focused;
            pass.show_active = tree_item.show_focus || keyboard_drove || forced;
            const void *carried_bytes = nullptr;
            size_t carried_size = 0;
            if (drag_data(builder, LIST_ITEM_FORMAT.text, &carried_bytes, &carried_size))
            {
                pass.dragged = _list_drag_from(carried_bytes, carried_size, tree_id);
                pass.drag_from_here = pass.dragged != 0;
                pass.carried = carried_bytes;
                pass.carried_size = carried_size;
            }
            // Whether the drag in flight is one this tree's rows take - its own reorder, or one
            // that offers a format of `drop_target` - which is what a shut folder springs open
            // for. Decided by what the drag carries, a frame behind like every such decision:
            // a tree that takes nothing from a drag opens nothing under it, or a file tree in a
            // sidebar would open its folders under a text selection carried across it.
            const drag_payload_t *flying = drag_payload(builder);
            if (flying && !flying->ended)
            {
                pass.springs = options.drag_rows && pass.drag_from_here;
                for (uint32_t pattern = 0; options.drop_target && !pass.springs && pattern < options.drop_target->format_count; pattern++)
                {
                    pass.springs = drag_offers(builder, options.drop_target->formats[pattern]) != nullptr;
                }
            }
            // What a drag from a row carries: the frame's record of it - the selection as this
            // frame leaves it and the rows in tree order - in a block of the frame's, and nothing
            // of the caller's, the tree_t included (internal.h, "a drag from a list"). **Kept for
            // every drag a row sources, the reorder's too**: the frame after makes the selection
            // from it, and a tree that only reorders keeps a selection it is dragged by exactly
            // as one with the app's formats does - one rule, and no mode without a record. With
            // the app's formats it also holds the provider as the options say it now, which each
            // row's own record points at.
            pass.hovered = row_count;
            pass.aim = row_count;
            pass.block_end = row_count;
            if (options.drop_target && !(options.drag_rows && pass.drag_from_here)) // a reorder is the reorder and nothing else: no aim, no block
            {
                if (options.drop_block)
                {
                    pass.parents = _tree_parents(nodes, rows, row_count, temporary);
                }
                // The row the drag is over, as this frame's resolve found it - among the rows in the window, the only ones
                // a pointer is over; the row it names to light is read this frame.
                for (uint32_t row = first; row < last && pass.hovered == row_count; row++)
                {
                    const tree_node_t &node = nodes[rows[row].node_index];
                    if (interaction(builder, _tree_row_id(builder, node)).drag_over)
                    {
                        pass.hovered = row;
                    }
                }
                pass.aim = pass.hovered < row_count ? _tree_aim(&pass, pass.hovered) : row_count;
                if (options.drop_block && pass.aim < row_count && pass.parents) // their room refused: as the option off
                {
                    uint32_t depth = nodes[rows[pass.aim].node_index].depth;
                    pass.block_end = pass.aim;
                    while (pass.block_end + 1 < row_count && nodes[rows[pass.block_end + 1].node_index].depth > depth)
                    {
                        pass.block_end++;
                    }
                    pass.no_op = pass.dragged != 0 && _tree_drop_no_op(&pass);
                    pass.block_id = !pass.no_op && pass.block_end > pass.aim ? id(builder, "drop block") : 0;
                }
            }
            pass.provides = options.drag_provide && options.drag_formats && options.drag_format_count;
            if (options.drag_rows || pass.provides)
            {
                pass.carries = _list_drag_begin(frame_allocator(builder), tree_id, pass.provides ? options.drag_provide : nullptr, options.user_data);
                pass.announces = _list_drag_formats(frame_allocator(builder), options.drag_formats, pass.provides ? options.drag_format_count : 0);
            }
            // A rename ends by Enter, by Escape, or because something else took the keyboard -
            // scrolling is none of those, so a row being renamed goes on being declared even
            // when it is outside the window. Without this its field is not declared, the store
            // sweeps the editor, focus heals somewhere else and `rename_id` stays set: scrolling
            // back showed a dead field with no way out of it but a click. The row is declared
            // where it actually belongs, by splitting the run the spacers stand in for, so it is
            // simply clipped while it is out of view - one extra row, never a run of them.
            uint32_t rename_row = row_count; // row_count = nothing to place: no rename, or it is already in the run
            if (tree->rename_id != 0)
            {
                for (uint32_t row = 0; row < row_count; row++)
                {
                    if (nodes[rows[row].node_index].id == tree->rename_id)
                    {
                        rename_row = row >= first && row < last ? row_count : row;
                        break;
                    }
                }
            }
            // **The row a drop was told on is declared in the frame that tells it**, wherever
            // the window is, and for the same kind of reason: a drop is the resolve's, made
            // against the rows the frame before declared, and the same frame's events may have
            // scrolled the tree since the release. Asked only in a frame whose drag ended taken
            // (`_list_dropped_row`); a node that has gone from the caller's array, or under a
            // folder that has shut, is no row of this frame and is told nothing.
            if (options.drag_rows || options.drop_target)
            {
                pass.declares = _list_rows_begin(frame_allocator(builder), (last - first) + 2);
            }
            uint32_t told_row = row_count; // row_count = nothing to place, as for the rename
            uint64_t told = _list_dropped_row(builder, previous ? previous->declared : nullptr);
            for (uint32_t row = 0; told != 0 && row < row_count; row++)
            {
                if (nodes[rows[row].node_index].id == told)
                {
                    told_row = (row >= first && row < last) || row == rename_row ? row_count : row;
                    break;
                }
            }
            // At most two rows stand outside the window, each where it belongs: the spacers'
            // runs are split round them, lowest first.
            uint32_t outside[2] = {minimum(rename_row, told_row), maximum(rename_row, told_row)};
            uint32_t placed = 0; // rows accounted for so far, by a spacer or a declaration
            for (uint32_t slot = 0; slot < 2; slot++)
            {
                if (outside[slot] < first)
                {
                    spacer(builder, (float32_t)(outside[slot] - placed) * geometry.row_height);
                    _tree_row_declare(builder, &pass, outside[slot], source);
                    placed = outside[slot] + 1;
                }
            }
            spacer(builder, (float32_t)(first - placed) * geometry.row_height);
            for (uint32_t row = first; row < last; row++)
            {
                _tree_row_declare(builder, &pass, row, source);
            }
            placed = last;
            for (uint32_t slot = 0; slot < 2; slot++)
            {
                if (outside[slot] >= last && outside[slot] < row_count)
                {
                    spacer(builder, (float32_t)(outside[slot] - placed) * geometry.row_height);
                    _tree_row_declare(builder, &pass, outside[slot], source);
                    placed = outside[slot] + 1;
                }
            }
            spacer(builder, (float32_t)(row_count - placed) * geometry.row_height);
            if (pass.block_id)
            {
                // **The open folder lit whole**: one box over the aim and every shown row under it, by row index
                // and clamped to the rows - so it stands where its rows would be whether or not they are declared, and adds
                // nothing to the extent. No item: it takes no pointer. The hovered row names it to the core.
                uint32_t block_rows = minimum(pass.block_end, row_count - 1) - pass.aim + 1;
                box_t block = {};
                block.id = "drop block";
                block.width = grow();
                block.height = fixed((float32_t)block_rows * geometry.row_height);
                block.position = position_t::absolute;
                block.offset = {0.0f, (float32_t)pass.aim * geometry.row_height};
                block.no_hit = true; // over the rows, and never what the pointer or a drag is over: the rows stay reachable
                block.source = source;
                box(builder, block, source);
            }
            end_box(builder); // the rows
            end_box(builder); // the tree

            // **A drag that began on a row**: what it carries becomes the selection - the
            // selection as it stood where the pressed row was in it, that row alone where it was
            // not, the cursor and the anchor on it then - whatever modifiers are held, which
            // during a drag say the operation. Asked of the frame before's record, which is what
            // a provider answered out of and what a reorder is dragged by alike
            // (`_list_drag_select`), and after every row's own click.
            if (pass.drag_began)
            {
                bool was_selected = tree_selected(*tree, pass.drag_began);
                bool changed = _list_drag_select(previous ? previous->carried : nullptr, pass.drag_began, &tree->selection);
                if (changed || !was_selected)
                {
                    tree->active = pass.drag_began;
                    tree->anchor = pass.drag_began;
                }
                event.selection_changed = event.selection_changed || changed;
            }
            // The selection as this frame leaves it - after the rows, whose presses are what
            // change it - and, while a drag could carry more than one row, the nodes in tree
            // order beside it: tree order is the caller's array, which has gone by the time the
            // provider is asked.
            if (pass.carries)
            {
                uint64_t *order = _list_drag_selection(frame_allocator(builder), pass.carries, tree->selection.data, tree->selection.length, count);
                for (uint32_t index = 0; order && index < count; index++)
                {
                    order[index] = nodes[index].id;
                }
            }

            if (pass.rename_ended)
            {
                // The person was typing, so the ring belongs on the active row: this is the
                // keyboard asking, not a press.
                focus(builder, tree_id, focus_reason_t::keyboard);
            }

            if (!stored || memcmp(&live, stored, sizeof(live)) != 0)
            {
                _tree_state_t *write = (_tree_state_t *)write_state(builder, tree_id, kind);
                if (write)
                {
                    *write = live;
                }
            }
            if (pass.carries || pass.declares)
            {
                _tree_frame_t *word = (_tree_frame_t *)write_state(builder, tree_id, frame_kind);
                if (word)
                {
                    *word = {pass.carries, pass.declares};
                }
            }
            return event;
        }
    } // namespace ui
} // namespace pyco
