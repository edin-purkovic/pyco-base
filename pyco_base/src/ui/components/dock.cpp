// pyco_base/src/ui/components/dock.cpp - docking on the ui core.
//
// This file begins with the part that is not a component at all: the dock tree itself. Attach,
// detach, split, collapse, the rectangle solve and the layout round trip are plain arithmetic
// over the caller's `dock_t`, none of it touches a context or a builder, and `tests/core` drives
// a whole session of drops through it headlessly - a dock layout is the app's data, saved and
// restored like any other, and these are the rules that operate on it.
//
// Then the dockspace itself. Three things have the shape they do for a reason:
//
//  - **a tab bar is the solver's collapsing row.** What does not fit is hidden, read back next
//    frame through `element_result(...).hidden`, and offered in an overflow menu - the same
//    machinery `toolbar_items` uses. The imgui version measured every tab itself and decided.
//  - **a panel is a scroll container child of its leaf's box**, not a `SetNextWindowPos +
//    BeginChild` pair, so there is no host cursor to put back and no window ordering to manage.
//  - **a tab's drag is a payload**. The tab is a `drag_source` of the dock's
//    own flavour and the dockspace's shell the one `drop_target` of it, so the drag outlives the
//    tab's element, Escape cancels it, and its image is the core's - the tab's icon and label in
//    the tab's paint. Where the tab would land is still geometry over the node rectangles the last
//    solve wrote, asked of the shell's own pointer: by `end_dockspace` for the preview, drawn in
//    a declared overlay under the core's image, and by the next `dockspace` at the drop's own
//    pointer, to apply it before anything is declared. The imgui version hit-tested by hand.
//  - **an app's drag lands on the same zones, and a place is said by a panel**. The
//    shell takes an app's formats too - one target by what is in flight - and reports the drop with
//    the place the preview stood at; `place_panel` docks a panel there, through the one move a tab
//    let go there makes (`_dock_move`), remembered for a panel not docked yet as
//    `move_panel_beside`'s request always was.

#include "pyco_base.h"
#include "internal.h"
#include <stdio.h>
#include <string.h>
#include <math.h>

namespace pyco
{
    namespace ui
    {
        // The tree maths first - attach, detach, split, collapse, the rectangle solve, the
        // layout round trip - with no imgui in any of it, which is what lets tests/core drive
        // a whole session of drops headlessly. Declared in internal.h for exactly that reason.

        void _dock_prepare(dock_t *dock)
        {
            allocator_t *allocator = dock->allocator ? dock->allocator : allocator_default();
            if (!dock->nodes.allocator)
            {
                dock->nodes.allocator = allocator;
            }
            if (!dock->panels.allocator)
            {
                dock->panels.allocator = allocator;
            }
            if (!dock->spaces.allocator)
            {
                dock->spaces.allocator = allocator;
            }
            if (dock->nodes.length == 0)
            {
                list_push_zeroed(&dock->nodes); // the root leaf; zeroed means parent 0 - itself
            }
            if (dock->spaces.length == 0)
            {
                list_push_zeroed(&dock->spaces); // the main space: id 0, root 0
            }
        }

        // **The root a node stands under**: up its parents to the one that is
        // its own. Every walk of a space starts at its root and stops at a root.
        uint32_t _dock_root_of(const dock_t &dock, uint32_t node)
        {
            while (node < dock.nodes.length && dock.nodes.data[node].parent != node)
            {
                node = dock.nodes.data[node].parent;
            }
            return node;
        }

        // A space by its id: its index in `spaces`, -1 where none stands.
        int32_t _dock_space_index(const dock_t &dock, uint64_t id)
        {
            for (uint32_t index = 0; index < dock.spaces.length; index++)
            {
                if (dock.spaces.data[index].id == id)
                {
                    return (int32_t)index;
                }
            }
            return -1;
        }

        // The space a root is: its index in `spaces`, -1 where none (a tree being built).
        // A window's place or size as the platform takes it, a whole desktop point, through the pixel boundary:
        // every value the dock hands it - the platform's own points, a layout `set_dock_layout` held finite - is what the cast gave, truncated toward zero; one past int32 is held at its end, a NaN is 0.
        static int32_t _dock_whole(float32_t value)
        {
            int64_t whole = 0;
            float_to_integer((float64_t)value, INT32_MIN, INT32_MAX, &whole);
            return (int32_t)whole;
        }

        static int32_t _dock_space_of_root(const dock_t &dock, uint32_t root)
        {
            for (uint32_t index = 0; index < dock.spaces.length; index++)
            {
                if (dock.spaces.data[index].root == root)
                {
                    return (int32_t)index;
                }
            }
            return -1;
        }
        int32_t _dock_panel_index(const dock_t &dock, uint64_t id)
        {
            for (uint32_t index = 0; index < dock.panels.length; index++)
            {
                if (dock.panels.data[index].id == id)
                {
                    return (int32_t)index;
                }
            }
            return -1;
        }

        uint32_t _dock_panel_ensure(dock_t *dock, uint64_t id)
        {
            _dock_prepare(dock);
            int32_t found = _dock_panel_index(*dock, id);
            if (found >= 0)
            {
                return (uint32_t)found;
            }
            dock_panel_t *record = list_push_zeroed(&dock->panels);
            record->id = id;
            return dock->panels.length - 1;
        }

        // **The one copy of a panel's texts** - its label, its second text, its tooltip and
        // the name its window is titled by: bounded by the room, and a text past it cut at a codepoint
        // and ended with an ellipsis, so it never reads as whole and never ends mid-character. Null is
        // empty. True where it cut.
        bool _dock_copy_text(char *buffer, size_t capacity, const char *text)
        {
            constexpr char ELLIPSIS[] = "\xe2\x80\xa6";
            if (capacity == 0)
            {
                return false;
            }
            size_t length = text ? strnlen(text, capacity) : 0; // read no further than the room: a text past it is cut
            if (length < capacity)
            {
                memcpy(buffer, text ? text : "", length + 1);
                return false;
            }
            size_t room = capacity > sizeof(ELLIPSIS) ? capacity - sizeof(ELLIPSIS) : capacity - 1; // the ellipsis and the terminator, where there is room for both
            size_t cut = room;
            while (cut > 0 && ((uint8_t)text[cut] & 0xC0) == 0x80)
            {
                cut--; // back to the start of the codepoint the room ends inside
            }
            memcpy(buffer, text, cut);
            if (capacity > sizeof(ELLIPSIS))
            {
                memcpy(buffer + cut, ELLIPSIS, sizeof(ELLIPSIS)); // its terminator with it
            }
            else
            {
                buffer[cut] = 0;
            }
            return true;
        }

        // **The name a panel is known by**: "label — detail", or the label alone - one name
        // for its window's title, its tab's and its panel's accessible name and its tab's drag image.
        // DOCK_PANEL_NAME_CAPACITY holds the two texts whole with the separator.
        void _dock_panel_name(const dock_panel_t &record, char *buffer, size_t capacity)
        {
            if (record.detail[0] == 0)
            {
                _dock_copy_text(buffer, capacity, record.label);
                return;
            }
            char composed[DOCK_PANEL_NAME_CAPACITY];
            static_assert(sizeof(composed) >= sizeof(record.label) - 1 + sizeof(DOCK_PANEL_NAME_SEPARATOR) - 1 + sizeof(record.detail), "the composed name holds both texts whole");
            size_t label = strlen(record.label);
            size_t separator = sizeof(DOCK_PANEL_NAME_SEPARATOR) - 1;
            memcpy(composed, record.label, label);
            memcpy(composed + label, DOCK_PANEL_NAME_SEPARATOR, separator);
            memcpy(composed + label + separator, record.detail, strlen(record.detail) + 1);
            _dock_copy_text(buffer, capacity, composed);
        }

        uint32_t _dock_first_leaf(const dock_t &dock, uint32_t node)
        {
            while (dock.nodes.data[node].axis != split_axis_t::none)
            {
                node = dock.nodes.data[node].first;
            }
            return node;
        }

        uint32_t _dock_leaf_tabs(const dock_t &dock, uint32_t node)
        {
            uint32_t count = 0;
            for (uint32_t index = 0; index < dock.panels.length; index++)
            {
                if (dock.panels.data[index].docked && dock.panels.data[index].node == node)
                {
                    count++;
                }
            }
            return count;
        }

        // Begun in this frame or the one before: the one late rule the dock keeps, the bar being
        // declared before any panel of its frame is - the held place among them, stamped every frame.
        static bool _dock_panel_begun(const dock_t &dock, const dock_panel_t &record)
        {
            return record._frame + 1 >= dock._frame_index;
        }

        // **A panel the app hides**: hidden by its last begin_panel, and begun still - one
        // hidden and then not begun at all falls to the rule for a panel no longer begun.
        static bool _dock_panel_hidden(const dock_t &dock, const dock_panel_t &record)
        {
            return record.hidden && _dock_panel_begun(dock, record);
        }

        // **A tab the bar draws**: a docked panel of the leaf, begun and not hidden. Asked by the bar,
        // and of a tab over its own pane, which counts the tabs the person sees.
        static bool _dock_tab_drawn(const dock_t &dock, const dock_panel_t &record, uint32_t node)
        {
            return record.docked && record.node == node && _dock_panel_begun(dock, record) && !record.hidden;
        }

        // **The panel a leaf shows**: its selection, but where the app hides the selected
        // panel its first drawn tab, meanwhile - the selection itself never written, so the panel
        // shown again is selected again with nothing to put back. The one answer every reader of
        // "the open tab" asks: the bar, the tab's look, the "More tabs" menu, the bar's info,
        // begin_panel, the window's first tab and its title.
        static uint64_t _dock_leaf_showing(const dock_t &dock, uint32_t leaf)
        {
            const dock_node_t &node = dock.nodes.data[leaf];
            int32_t selected = node.selected ? _dock_panel_index(dock, node.selected) : -1;
            if (selected < 0 || !_dock_panel_hidden(dock, dock.panels.data[selected]))
            {
                return node.selected;
            }
            for (uint32_t index = 0; index < dock.panels.length; index++)
            {
                if (_dock_tab_drawn(dock, dock.panels.data[index], leaf))
                {
                    return dock.panels.data[index].id;
                }
            }
            return node.selected; // none drawn: the leaf collapsed, and the hidden selection begins nothing
        }

        // **A node the app hid**: a leaf with a docked panel hidden and none drawn, a split
        // with both halves hidden. A leaf whose panels all stopped being begun, none of them hidden,
        // stands blank as it always has: only hiding collapses.
        static bool _dock_node_hidden(const dock_t &dock, uint32_t index)
        {
            const dock_node_t &node = dock.nodes.data[index];
            if (node.axis != split_axis_t::none)
            {
                return _dock_node_hidden(dock, node.first) && _dock_node_hidden(dock, node.second);
            }
            bool hidden = false;
            for (uint32_t panel_index = 0; panel_index < dock.panels.length; panel_index++)
            {
                const dock_panel_t &record = dock.panels.data[panel_index];
                if (_dock_tab_drawn(dock, record, index))
                {
                    return false;
                }
                hidden = hidden || (record.docked && record.node == index && _dock_panel_hidden(dock, record));
            }
            return hidden;
        }

        // The first leaf the person sees under a node: its first half's, unless the app hid
        // that half - what a window's first tab and its title are read from.
        static uint32_t _dock_first_shown_leaf(const dock_t &dock, uint32_t node)
        {
            while (dock.nodes.data[node].axis != split_axis_t::none)
            {
                const dock_node_t &split = dock.nodes.data[node];
                node = _dock_node_hidden(dock, split.first) ? split.second : split.first;
            }
            return node;
        }

        // Swap-remove one node slot, rerouting every index that pointed at the moved (last)
        // slot: its parent's child link, its children's parent links, its panels' node
        // references, and the caller's tracked index. The removed slot itself must already be
        // unreferenced - only _dock_collapse removes nodes, and it reroutes first.
        static void _dock_remove_slot(dock_t *dock, uint32_t index, uint32_t *tracked)
        {
            uint32_t last = dock->nodes.length - 1;
            if (index != last)
            {
                dock->nodes.data[index] = dock->nodes.data[last];
                dock_node_t &moved = dock->nodes.data[index];
                if (moved.parent == last)
                {
                    // **A root moved**: its own parent, and the space it is the root of
                    moved.parent = index;
                    for (uint32_t space_index = 0; space_index < dock->spaces.length; space_index++)
                    {
                        if (dock->spaces.data[space_index].root == last)
                        {
                            dock->spaces.data[space_index].root = index;
                        }
                    }
                }
                else
                {
                    dock_node_t &moved_parent = dock->nodes.data[moved.parent];
                    if (moved_parent.first == last)
                    {
                        moved_parent.first = index;
                    }
                    if (moved_parent.second == last)
                    {
                        moved_parent.second = index;
                    }
                }
                if (moved.axis != split_axis_t::none)
                {
                    dock->nodes.data[moved.first].parent = index;
                    dock->nodes.data[moved.second].parent = index;
                }
                else
                {
                    for (uint32_t panel_index = 0; panel_index < dock->panels.length; panel_index++)
                    {
                        if (dock->panels.data[panel_index].docked && dock->panels.data[panel_index].node == last)
                        {
                            dock->panels.data[panel_index].node = index;
                        }
                    }
                }
                if (tracked && *tracked == last)
                {
                    *tracked = index;
                }
            }
            dock->nodes.length--;
        }

        // The emptied leaf's parent split collapses: the sibling's content takes the split's
        // place (keeping the split's own parent link), and the two freed slots are swapped out.
        static void _dock_collapse(dock_t *dock, uint32_t leaf, uint32_t *tracked)
        {
            PYCO_ASSERT(leaf < dock->nodes.length && dock->nodes.data[leaf].parent != leaf); // a root does not collapse
            uint32_t parent_index = dock->nodes.data[leaf].parent;
            dock_node_t *parent = &dock->nodes.data[parent_index];
            PYCO_ASSERT(parent->axis != split_axis_t::none);
            uint32_t sibling = parent->first == leaf ? parent->second : parent->first;
            dock_node_t sibling_node = dock->nodes.data[sibling];
            parent->axis = sibling_node.axis;
            parent->ratio = sibling_node.ratio;
            parent->first = sibling_node.first;
            parent->second = sibling_node.second;
            parent->selected = sibling_node.selected;
            // **And its rectangles**, as a split copies its moved half's: a
            // collapse after the solve - a panel closed or moved on an event of the frame - draws
            // every panel that is left where it was until the next solve, and the parent's own are
            // whatever it had when it was last a leaf, frames and resizes ago.
            parent->minimum = sibling_node.minimum;
            parent->maximum = sibling_node.maximum;
            parent->content_minimum = sibling_node.content_minimum;
            parent->content_maximum = sibling_node.content_maximum;
            if (sibling_node.axis != split_axis_t::none)
            {
                dock->nodes.data[sibling_node.first].parent = parent_index;
                dock->nodes.data[sibling_node.second].parent = parent_index;
            }
            else
            {
                for (uint32_t panel_index = 0; panel_index < dock->panels.length; panel_index++)
                {
                    if (dock->panels.data[panel_index].docked && dock->panels.data[panel_index].node == sibling)
                    {
                        dock->panels.data[panel_index].node = parent_index;
                    }
                }
            }
            if (tracked && *tracked == sibling)
            {
                *tracked = parent_index;
            }
            uint32_t high = leaf > sibling ? leaf : sibling;
            uint32_t low = leaf < sibling ? leaf : sibling;
            _dock_remove_slot(dock, high, tracked);
            _dock_remove_slot(dock, low, tracked);
        }

        // **A leaf with no tab goes** - its last panel moved or closed at run time, or a layout read with a panel the
        // caller could not place again (`set_dock_layout`): one rule for both. Its parent split collapses to the sibling;
        // a floating space's root takes the space with it, its window no longer wanted; the main
        // space's root leaf stays, an empty dockspace as it always was. -> whether a node went.
        static bool _dock_leaf_emptied(dock_t *dock, uint32_t leaf, uint32_t *tracked)
        {
            if (dock->nodes.data[leaf].parent != leaf)
            {
                _dock_collapse(dock, leaf, tracked);
                return true;
            }
            if (leaf != 0)
            {
                int32_t space = _dock_space_of_root(*dock, leaf);
                if (space > 0)
                {
                    list_remove_ordered(&dock->spaces, (uint32_t)space);
                }
                _dock_remove_slot(dock, leaf, tracked);
                dock->_spaces_changed = true;
                return true;
            }
            return false;
        }

        void _dock_attach(dock_t *dock, uint64_t id, uint32_t node, int32_t before_panel)
        {
            _dock_prepare(dock);
            PYCO_ASSERT(node < dock->nodes.length && dock->nodes.data[node].axis == split_axis_t::none);
            uint32_t panel_index = _dock_panel_ensure(dock, id);
            dock_panel_t record = dock->panels.data[panel_index];
            record.docked = true;
            record.node = node;
            // A leaf's tab order is its panels' order in the list, so docking (and reordering -
            // an attach onto the leaf it is already in) is one remove and one insert.
            list_remove_ordered(&dock->panels, panel_index);
            uint32_t insert_at = dock->panels.length;
            if (before_panel >= 0)
            {
                insert_at = (uint32_t)before_panel;
                if (insert_at > panel_index)
                {
                    insert_at--; // the removal above shifted everything after the record down one
                }
                insert_at = minimum(insert_at, dock->panels.length);
            }
            list_push_zeroed(&dock->panels);
            memmove((void *)&dock->panels.data[insert_at + 1], (void *)&dock->panels.data[insert_at],
                    (size_t)(dock->panels.length - 1 - insert_at) * sizeof(dock_panel_t));
            dock->panels.data[insert_at] = record;
            dock_node_t *leaf = &dock->nodes.data[node];
            int32_t selected_index = leaf->selected ? _dock_panel_index(*dock, leaf->selected) : -1;
            bool selected_valid = selected_index >= 0 && dock->panels.data[selected_index].docked &&
                                  dock->panels.data[selected_index].node == node;
            if (!selected_valid)
            {
                leaf->selected = id;
            }
            dock->_changed = true;
        }

        bool _dock_detach(dock_t *dock, uint64_t id, uint32_t *tracked)
        {
            int32_t found = _dock_panel_index(*dock, id);
            if (found < 0 || !dock->panels.data[found].docked)
            {
                return false;
            }
            uint32_t panel_index = (uint32_t)found;
            dock_panel_t *record = &dock->panels.data[panel_index];
            uint32_t leaf = record->node;
            PYCO_ASSERT(leaf < dock->nodes.length);
            record->docked = false;
            dock_node_t *node = &dock->nodes.data[leaf];
            if (node->selected == id)
            {
                // The neighbour tab takes over: the next one in tab order, else the previous.
                uint64_t neighbour = 0;
                for (uint32_t scan = panel_index + 1; scan < dock->panels.length; scan++)
                {
                    if (dock->panels.data[scan].docked && dock->panels.data[scan].node == leaf)
                    {
                        neighbour = dock->panels.data[scan].id;
                        break;
                    }
                }
                if (neighbour == 0)
                {
                    for (uint32_t scan = panel_index; scan > 0;)
                    {
                        scan--;
                        if (dock->panels.data[scan].docked && dock->panels.data[scan].node == leaf)
                        {
                            neighbour = dock->panels.data[scan].id;
                            break;
                        }
                    }
                }
                node->selected = neighbour;
            }
            if (_dock_leaf_tabs(*dock, leaf) == 0)
            {
                _dock_leaf_emptied(dock, leaf, tracked);
            }
            dock->_changed = true;
            return true;
        }

        uint32_t _dock_split(dock_t *dock, uint32_t node, split_axis_t axis, bool new_first, float32_t ratio)
        {
            _dock_prepare(dock);
            PYCO_ASSERT(node < dock->nodes.length);
            PYCO_ASSERT(axis != split_axis_t::none);
            // The node's content moves into one child; a copy first, because pushing can move
            // the storage out from under a reference into it.
            dock_node_t content = dock->nodes.data[node];
            uint32_t moved = dock->nodes.length;
            list_push(&dock->nodes, content);
            uint32_t fresh = dock->nodes.length;
            list_push_zeroed(&dock->nodes);
            dock_node_t *split = &dock->nodes.data[node];
            split->axis = axis;
            split->ratio = clamp(ratio, 0.0f, 1.0f);
            split->first = new_first ? fresh : moved;
            split->second = new_first ? moved : fresh;
            split->selected = 0;
            dock->nodes.data[moved].parent = node;
            dock->nodes.data[fresh].parent = node;
            if (content.axis != split_axis_t::none)
            {
                dock->nodes.data[content.first].parent = moved;
                dock->nodes.data[content.second].parent = moved;
            }
            else
            {
                for (uint32_t panel_index = 0; panel_index < dock->panels.length; panel_index++)
                {
                    if (dock->panels.data[panel_index].docked && dock->panels.data[panel_index].node == node)
                    {
                        dock->panels.data[panel_index].node = moved;
                    }
                }
            }
            dock->_changed = true;
            return fresh;
        }

        bool _dock_along_top(const dock_t &dock, uint32_t node)
        {
            // Up to its root, which is its own parent: a node that is the second half of a split
            // into rows stands below its first half, and so does everything inside it.
            uint32_t index = node;
            while (dock.nodes.data[index].parent != index)
            {
                uint32_t parent = dock.nodes.data[index].parent;
                const dock_node_t &split = dock.nodes.data[parent];
                if (split.axis == split_axis_t::rows && split.second == index && !_dock_node_hidden(dock, split.first))
                {
                    return false; // and with its first half hidden it stands at the top itself
                }
                index = parent;
            }
            return true;
        }

        float32_t _dock_bar_height(const dock_t &dock, uint32_t node, float32_t top_bar, float32_t lower_bar)
        {
            return _dock_along_top(dock, node) ? top_bar : lower_bar;
        }

        _dock_tabs_t _dock_tabs(float32_t bar_height, float32_t tab_height, bool angled, float32_t corner_radius)
        {
            _dock_tabs_t tabs = {};
            tabs.height = tab_height > 0.0f && tab_height < bar_height ? tab_height : bar_height;
            tabs.slant = angled ? tabs.height * 0.4f : 0.0f;
            tabs.radius = corner_radius < tabs.height * 0.5f ? corner_radius : tabs.height * 0.5f;
            return tabs;
        }

        _dock_bar_room_t _dock_bar_room(rectangle_t bar, vector2_t window, const application::titlebar_metrics_t &metrics, bool titlebar, float32_t tabs_offset,
                                        float32_t tabs_offset_trailing, bool leading, bool trailing)
        {
            // What is left of the buttons' room at each end of a bar on the window's top edge: the whole inset at a corner
            // (within half a point), the part of it past the bar's left - or short of its right - for a bar beginning
            // inside the room, and nothing for one at or past it. The bar is in the window's points, as the insets are.
            bool top = titlebar && bar.y <= 0.5f;
            float32_t right_end = bar.x + bar.width;
            float32_t left = !top ? 0.0f : (bar.x <= 0.5f ? metrics.left_inset : maximum(metrics.left_inset - bar.x, 0.0f));
            float32_t right = !top ? 0.0f : (right_end >= window.x - 0.5f ? metrics.right_inset : maximum(right_end - (window.x - metrics.right_inset), 0.0f));
            _dock_bar_room_t room = {};
            room.leading_edge = leading ? left : maximum(tabs_offset, left);
            room.leading_gap = leading ? tabs_offset : 0.0f;
            room.trailing_gap = trailing ? tabs_offset_trailing : 0.0f;
            room.trailing_edge = trailing ? right : maximum(tabs_offset_trailing, right);
            return room;
        }

        // A node the app hid, and everything under it, solved to no room at one point: no
        // place for a drop (a leaf with no room is none), no panel laid out, no divider between.
        static void _dock_solve_hidden(dock_t *dock, uint32_t index, vector2_t point)
        {
            dock_node_t *node = &dock->nodes.data[index];
            node->minimum = point;
            node->maximum = point;
            node->content_minimum = point;
            node->content_maximum = point;
            if (node->axis != split_axis_t::none)
            {
                uint32_t second_child = node->second;
                _dock_solve_hidden(dock, node->first, point);
                _dock_solve_hidden(dock, second_child, point);
            }
        }

        static void _dock_solve_node(dock_t *dock, uint32_t index, vector2_t node_minimum, vector2_t node_maximum,
                                     float32_t divider, float32_t top_bar, float32_t lower_bar, float32_t minimum_size)
        {
            dock_node_t *node = &dock->nodes.data[index];
            node->minimum = node_minimum;
            node->maximum = node_maximum;
            if (node->axis == split_axis_t::none)
            {
                float32_t tab_bar = _dock_bar_height(*dock, index, top_bar, lower_bar);
                node->content_minimum = {node_minimum.x, minimum(node_minimum.y + tab_bar, node_maximum.y)};
                node->content_maximum = node_maximum;
                return;
            }
            uint32_t first_child = node->first; // the recursion must not read through `node`: rects are written into the same list
            uint32_t second_child = node->second;
            // **A half the app hid gives the other the whole split**, the ratio untouched -
            // so the leaf comes back where it was when a panel of it shows again
            bool first_hidden = _dock_node_hidden(*dock, first_child);
            if (first_hidden != _dock_node_hidden(*dock, second_child))
            {
                _dock_solve_node(dock, first_hidden ? second_child : first_child, node_minimum, node_maximum, divider, top_bar, lower_bar, minimum_size);
                _dock_solve_hidden(dock, first_hidden ? first_child : second_child, first_hidden ? node_minimum : node_maximum);
                return;
            }
            bool columns = node->axis == split_axis_t::columns;
            float32_t extent = maximum((columns ? node_maximum.x - node_minimum.x : node_maximum.y - node_minimum.y) - divider, 0.0f);
            float32_t first = floorf(extent * clamp(node->ratio, 0.0f, 1.0f) + 0.5f);
            // Clamped for display only, exactly as a pane divider is: the region shrinking
            // never rewrites the ratio - what was asked for comes back when the room does.
            if (extent >= 2.0f * minimum_size)
            {
                first = clamp(first, minimum_size, extent - minimum_size);
            }
            else
            {
                first = floorf(extent * 0.5f);
            }
            if (columns)
            {
                _dock_solve_node(dock, first_child, node_minimum, {node_minimum.x + first, node_maximum.y}, divider, top_bar, lower_bar, minimum_size);
                _dock_solve_node(dock, second_child, {node_minimum.x + first + divider, node_minimum.y}, node_maximum, divider, top_bar, lower_bar, minimum_size);
            }
            else
            {
                _dock_solve_node(dock, first_child, node_minimum, {node_maximum.x, node_minimum.y + first}, divider, top_bar, lower_bar, minimum_size);
                _dock_solve_node(dock, second_child, {node_minimum.x, node_minimum.y + first + divider}, node_maximum, divider, top_bar, lower_bar, minimum_size);
            }
        }

        void _dock_solve(dock_t *dock, vector2_t region_minimum, vector2_t region_maximum, float32_t divider, float32_t top_bar, float32_t lower_bar, float32_t minimum_size, uint32_t root)
        {
            if (root >= dock->nodes.length)
            {
                return;
            }
            if (_dock_node_hidden(*dock, root))
            {
                _dock_solve_hidden(dock, root, region_minimum); // a space the app hid whole: an empty dockspace
                return;
            }
            _dock_solve_node(dock, root, region_minimum, region_maximum, divider, top_bar, lower_bar, minimum_size);
        }

        // ---- the caller-facing dock state, no imgui in these either ----

        void close_panel(dock_t *dock, uint64_t id)
        {
            int32_t found = _dock_panel_index(*dock, id);
            if (found < 0)
            {
                return; // never seen: nothing to close
            }
            if (_dock_detach(dock, id, nullptr))
            {
                dock->_spaces_changed = true; // it left a space: the window that shows it draws one tab fewer
            }
            dock_panel_t *record = &dock->panels.data[_dock_panel_index(*dock, id)];
            record->closed = true;
            record->close_asked = false; // answered, if it was asked
            record->_place = {};         // a close spends a request: nothing comes back to it
            record->_place_after = 0;
            dock->_select = dock->_select == id ? 0 : dock->_select; // ... a standing select of it too
            dock->_changed = true;
        }

        void keep_panel(dock_t *dock, uint64_t id)
        {
            int32_t found = _dock_panel_index(*dock, id);
            if (found >= 0)
            {
                dock->panels.data[found].close_asked = false;
            }
        }

        // **The answer half of a close**: a panel that `asks_close` marked and left where it
        // is, any other closed. The tab's close and request_close_panel reach it past their refusals;
        // a floating window's close reaches it for every panel of its space, `no_close` or not, since
        // that flag is the tab's button and a window's close takes the window. By the
        // record's index, which both have looked up: a panel's record outlives its close.
        static panel_close_t _dock_close_or_ask(dock_t *dock, int32_t found)
        {
            PYCO_ASSERT(found >= 0);
            dock_panel_t *record = &dock->panels.data[found];
            if (record->asks_close)
            {
                record->close_asked = true; // the app's to answer: nothing moved
                return panel_close_t::asked;
            }
            close_panel(dock, record->id);
            return panel_close_t::closed;
        }

        panel_close_t request_close_panel(dock_t *dock, uint64_t id)
        {
            int32_t found = _dock_panel_index(*dock, id);
            if (found < 0)
            {
                return panel_close_t::unknown;
            }
            const dock_panel_t &record = dock->panels.data[found];
            if (!record.docked)
            {
                return panel_close_t::not_docked; // closed, or its begin_panel to come: a close would keep it from docking
            }
            if (record.no_close)
            {
                return panel_close_t::no_close; // the ghost of a torn-out tab too, which is no_close
            }
            return _dock_close_or_ask(dock, found);
        }

        void show_panel(dock_t *dock, uint64_t id)
        {
            uint32_t panel_index = _dock_panel_ensure(dock, id);
            dock->panels.data[panel_index].closed = false; // begin_panel docks it
        }

        bool panel_shown(const dock_t &dock, uint64_t id)
        {
            int32_t found = _dock_panel_index(dock, id);
            return found >= 0 && dock.panels.data[found].docked && !dock.panels.data[found].closed;
        }

        static bool _dock_pending(const dock_panel_t &record);

        void select_panel(dock_t *dock, uint64_t id)
        {
            if (!dock || !id)
            {
                return;
            }
            int32_t found = _dock_panel_index(*dock, id);
            // **A panel on its way is selected where it lands**: never declared,
            // closed, or docked with a place still to apply - the request stands until it lands
            // (`_dock_landed`), one for the dock, the last said winning
            if (found < 0 || !dock->panels.data[found].docked || _dock_pending(dock->panels.data[found]))
            {
                dock->_select = id;
                return;
            }
            dock->_select = 0;
            dock->nodes.data[dock->panels.data[found].node].selected = id;
            dock->_changed = true; // the selection is part of the saved layout
        }

        // A panel has landed - docked at its first `begin_panel`, moved, or its place applied where
        // it stood: a standing select of it is applied, and spent.
        static void _dock_landed(dock_t *dock, uint64_t id)
        {
            int32_t found = dock->_select == id ? _dock_panel_index(*dock, id) : -1;
            if (found < 0 || !dock->panels.data[found].docked)
            {
                return;
            }
            dock->_select = 0;
            dock->nodes.data[dock->panels.data[found].node].selected = id;
            dock->_changed = true;
        }

        // Where a panel goes, as the tree's own indices: what a place (`dock_place_t`, said by a
        // panel) resolves to when it is applied, and what the pointer names while a drag is over
        // the dockspace - window geometry against rectangles the dock keeps itself, recomputed and
        // never remembered, asked of the shell's own pointer while the drag is over it and of the
        // drop's own pointer, where it was let go.
        struct _dock_target_t
        {
            dock_zone_t zone;
            uint32_t node;         // the leaf, or the root for an edge of the whole dockspace
            bool root;             // the dockspace's own: its root band, or an empty dockspace - a place with no `leaf_of`
            int32_t before_panel;  // zone == tab: the dock->panels index to insert before, -1 = last
            rectangle_t preview;   // window points: the region the drop would occupy, or - for an insertion - the line between two tabs
            rectangle_t rectangle; // zone == floating: where the new space's window stands, desktop points
            bool stays;            // the dragged tab's own pane, where it stays: zone == centre, node that pane - a torn tab put back exactly
        };

        // What a place names: the panel whose leaf it is in, else the panel whose space's own it is.
        static uint64_t _dock_place_names(const dock_place_t &place)
        {
            return place.leaf_of ? place.leaf_of : place.space_of;
        }

        // A docked panel of the space whose root that is: the one a place says the space by. 0 none.
        static uint64_t _dock_panel_in_space(const dock_t &dock, uint32_t root)
        {
            for (uint32_t index = 0; index < dock.panels.length; index++)
            {
                const dock_panel_t &record = dock.panels.data[index];
                if (record.docked && !record._held && _dock_root_of(dock, record.node) == root)
                {
                    return record.id; // never the ghost, whose id no app keeps
                }
            }
            return 0;
        }

        // **A floating space made**: a root leaf of its own - its own parent - and
        // a space record with a fresh id, its window wanted at that rectangle. Its root's index.
        static uint32_t _dock_space_make(dock_t *dock, rectangle_t rectangle)
        {
            _dock_prepare(dock);
            uint32_t root = dock->nodes.length;
            list_push_zeroed(&dock->nodes)->parent = root;
            dock_space_t *space = list_push_zeroed(&dock->spaces);
            space->id = ++dock->_next_space;
            space->root = root;
            space->rectangle = rectangle;
            application::window_place_t place = application::place_of(rectangle); // the display it stands on: application's rule
            snprintf(space->display, sizeof(space->display), "%s", place.display);
            space->display_bounds = place.display_bounds;
            dock->_spaces_changed = true;
            dock->_changed = true;
            return root;
        }

        static bool _dock_edge(dock_zone_t zone)
        {
            return zone == dock_zone_t::left || zone == dock_zone_t::right || zone == dock_zone_t::top || zone == dock_zone_t::bottom;
        }

        // **A request**: what `place_panel` or `move_panel_beside` said of a panel
        // and has not been applied - kept for a panel not docked yet, until its first `begin_panel`,
        // and for a docked one whose place names a panel that is itself still on its way. Either way
        // the panel is **on its way** to whatever names it; a closed one never is.
        static bool _dock_pending(const dock_panel_t &record)
        {
            return !record.closed && (record._place.zone != dock_zone_t::none || record._place_after != 0);
        }

        static void _dock_spend(dock_panel_t *record)
        {
            record->_place = {};
            record->_place_after = 0;
        }

        static void _dock_place_dependents(dock_t *dock, uint64_t anchor);

        // **The one move**: a panel docked or not taken to a target, for a tab let go there, for
        // `place_panel` and `move_panel_beside`, and for a remembered request at a panel's first
        // dock. A move that could change nothing is no move - into the leaf a panel is already in,
        // and a split of a leaf away from itself while it holds nothing else - and says so with
        // false, so a tab let go there selects nothing either. It selects nothing itself: what is in
        // front is `select_panel`'s, and a fresh leaf's only panel is its selection because an
        // attach makes it so.
        static bool _dock_move_to(dock_t *dock, uint64_t id, const _dock_target_t &target)
        {
            if (target.zone == dock_zone_t::none || target.node >= dock->nodes.length)
            {
                return false;
            }
            uint32_t index = _dock_panel_ensure(dock, id);
            bool docked = dock->panels.data[index].docked;
            uint32_t leaf = dock->panels.data[index].node;
            if (target.zone == dock_zone_t::floating)
            {
                // **A space of its own**: out of where it was - a floating space it
                // leaves empty goes - and the only panel of a new one, its window wanted at the place
                _dock_spend(&dock->panels.data[index]);
                if (docked)
                {
                    _dock_detach(dock, id, nullptr);
                }
                _dock_attach(dock, id, _dock_space_make(dock, target.rectangle), -1);
                _dock_place_dependents(dock, id);
                return true;
            }
            uint32_t was_in = docked ? _dock_root_of(*dock, leaf) : UINT32_MAX;
            uint32_t tracked = target.node;
            bool edge = _dock_edge(target.zone);
            if ((!edge && docked && leaf == tracked && target.zone == dock_zone_t::centre) || (edge && docked && leaf == tracked && _dock_leaf_tabs(*dock, leaf) == 1))
            {
                return false; // into the leaf it is in, or a split of a leaf away from itself while it holds nothing else
            }
            // **A move spends the panel's request** - whatever moved it - and once it is placed, what
            // waits for it is applied: the panels whose own request names it, each in turn.
            _dock_spend(&dock->panels.data[index]);
            if (!edge)
            {
                if (docked && leaf == tracked)
                {
                    _dock_attach(dock, id, tracked, target.before_panel); // a reorder within the bar is one attach
                    _dock_place_dependents(dock, id);
                    return true;
                }
                // Into another leaf: the detach first, so an emptied leaf collapses, with the
                // target's index tracked through the slot moves that causes. A detach removes no
                // panel record, so `before_panel` stays the index it was.
                if (docked)
                {
                    _dock_detach(dock, id, &tracked);
                }
                _dock_attach(dock, id, tracked, target.zone == dock_zone_t::tab ? target.before_panel : -1);
                dock->_spaces_changed = dock->_spaces_changed || was_in != _dock_root_of(*dock, tracked); // joined another space: the windows of both draw it differently
                _dock_place_dependents(dock, id);
                return true;
            }
            if (docked)
            {
                _dock_detach(dock, id, &tracked);
            }
            if (dock->nodes.data[tracked].axis == split_axis_t::none && _dock_leaf_tabs(*dock, tracked) == 0)
            {
                _dock_attach(dock, id, tracked, -1); // the tree emptied down to a bare leaf: nothing left to split around
            }
            else
            {
                bool new_first = target.zone == dock_zone_t::left || target.zone == dock_zone_t::top;
                split_axis_t axis = target.zone == dock_zone_t::left || target.zone == dock_zone_t::right ? split_axis_t::columns : split_axis_t::rows;
                uint32_t fresh = _dock_split(dock, tracked, axis, new_first, 0.5f);
                _dock_attach(dock, id, fresh, -1);
                tracked = fresh;
            }
            dock->_spaces_changed = dock->_spaces_changed || was_in != _dock_root_of(*dock, tracked);
            _dock_place_dependents(dock, id);
            return true;
        }

        static bool _dock_move(dock_t *dock, uint64_t id, const _dock_target_t &target)
        {
            if (!_dock_move_to(dock, id, target))
            {
                return false;
            }
            _dock_landed(dock, id); // where it landed, with what waited for it placed: in front where a select stands
            return true;
        }

        // A place, said by a panel, as the tree's indices **now** - false where its `leaf_of` is
        // not docked, which changes nothing. `leaf_of` 0 is the dockspace's own: an edge splits the
        // root and `centre` (or `tab`) is the first leaf's bar, where a panel with nothing said goes.
        // A `before` that is not a panel of that leaf is the end.
        static bool _dock_target_of(const dock_t &dock, const dock_place_t &place, _dock_target_t *target)
        {
            *target = {};
            target->zone = place.zone;
            target->before_panel = -1;
            if (place.zone == dock_zone_t::none || dock.nodes.length == 0)
            {
                return false;
            }
            if (place.zone == dock_zone_t::floating)
            {
                target->rectangle = place.rectangle;
                return dock.floating; // a dock that does not float asks for no window: the place is nothing
            }
            if (place.leaf_of == 0)
            {
                // the dockspace's own - the main space's, or the space `space_of` is in
                uint32_t root = 0;
                if (place.space_of != 0)
                {
                    int32_t named = _dock_panel_index(dock, place.space_of);
                    if (named < 0 || !dock.panels.data[named].docked)
                    {
                        return false;
                    }
                    root = _dock_root_of(dock, dock.panels.data[named].node);
                }
                target->root = true;
                target->node = _dock_edge(place.zone) ? root : _dock_first_leaf(dock, root);
            }
            else
            {
                int32_t named = _dock_panel_index(dock, place.leaf_of);
                if (named < 0 || !dock.panels.data[named].docked)
                {
                    return false;
                }
                target->node = dock.panels.data[named].node;
            }
            int32_t before = place.zone == dock_zone_t::tab && place.before ? _dock_panel_index(dock, place.before) : -1;
            if (before >= 0 && dock.panels.data[before].docked && dock.panels.data[before].node == target->node)
            {
                target->before_panel = before;
            }
            return true;
        }

        // A target said as a place: by the leaf's panel - the one in front, which a leaf with any
        // tab has - and the panel the line stands before.
        static dock_place_t _dock_place_of(const dock_t &dock, const _dock_target_t &target)
        {
            dock_place_t place = {};
            place.zone = target.zone;
            if (target.zone == dock_zone_t::none || target.node >= dock.nodes.length)
            {
                return place;
            }
            uint32_t root = _dock_root_of(dock, target.node);
            place.space_of = root != 0 ? _dock_panel_in_space(dock, root) : 0; // a floating space's, said by a panel in it
            if (target.root)
            {
                return place;
            }
            uint64_t selected = dock.nodes.data[target.node].selected;
            int32_t front = selected ? _dock_panel_index(dock, selected) : -1;
            bool shown = front >= 0 && dock.panels.data[front].docked && dock.panels.data[front].node == target.node;
            for (uint32_t index = 0; !shown && index < dock.panels.length; index++)
            {
                if (dock.panels.data[index].docked && dock.panels.data[index].node == target.node)
                {
                    selected = dock.panels.data[index].id;
                    shown = true;
                }
            }
            place.leaf_of = shown ? selected : 0;
            place.before = target.zone == dock_zone_t::tab && target.before_panel >= 0 ? dock.panels.data[target.before_panel].id : 0;
            return place;
        }

        // **A request is applied**: where `place_panel` or `move_panel_beside` said, for a panel's
        // first dock at its `begin_panel` and for a docked panel waiting on what its place names.
        // Where nothing was said, or what was said names a panel that is neither docked nor on its
        // way, a panel not docked yet goes to the end of the first leaf's bar - what a panel declared
        // with nothing said about it has always got - and a docked one stays where it is. **What it
        // names is placed first where it is on its way**, docked or not, so documents opened at
        // once, each beside the one before, come out in that order whatever order their panels are
        // begun in - one already open among them included. The request is spent before anything
        // else is asked, which applies each at most once and ends a cycle of requests where nothing
        // was said; and once the panel is placed, what waits for it is applied. Docking a panel
        // here, inside another's `begin_panel`, draws no nameless tab: this frame's bars are
        // declared, and the next frame's come after the panel's own `begin_panel` has given it its
        // label.
        void _dock_place(dock_t *dock, uint64_t id)
        {
            uint32_t index = _dock_panel_ensure(dock, id);
            dock_place_t place = dock->panels.data[index]._place;
            uint64_t after = dock->panels.data[index]._place_after;
            _dock_spend(&dock->panels.data[index]);
            uint64_t named = after ? after : _dock_place_names(place);
            int32_t ahead = named ? _dock_panel_index(*dock, named) : -1;
            if (ahead >= 0 && _dock_pending(dock->panels.data[ahead]))
            {
                _dock_place(dock, named);
            }
            _dock_target_t target = {};
            bool resolved = false;
            if (after)
            {
                // "right after it", resolved now: a tab of its leaf in front of whatever follows it
                int32_t beside = _dock_panel_index(*dock, after);
                resolved = beside >= 0 && dock->panels.data[beside].docked;
                target = {dock_zone_t::tab, resolved ? dock->panels.data[beside].node : 0, false, beside + 1, {}};
            }
            else
            {
                resolved = _dock_target_of(*dock, place, &target);
            }
            bool docked = dock->panels.data[_dock_panel_index(*dock, id)].docked;
            if (resolved && _dock_move(dock, id, target))
            {
                return; // the move applied what waits for it, and a select standing for it
            }
            if (!docked)
            {
                _dock_attach(dock, id, _dock_first_leaf(*dock, 0), -1);
                dock->_spaces_changed = true; // it joined the main space
            }
            _dock_place_dependents(dock, id);
            _dock_landed(dock, id); // docked with nothing said, or its place applied where it stood
        }

        // The docked panels waiting for `anchor`, which has just been placed, each applied in turn -
        // and theirs after them, by the move that places each. A panel not docked yet waits for its
        // own `begin_panel`, which finds its anchor placed.
        static void _dock_place_dependents(dock_t *dock, uint64_t anchor)
        {
            for (;;)
            {
                uint64_t waiting = 0;
                for (uint32_t index = 0; index < dock->panels.length && !waiting; index++)
                {
                    const dock_panel_t &record = dock->panels.data[index];
                    bool names = record._place_after ? record._place_after == anchor : _dock_place_names(record._place) == anchor;
                    waiting = record.docked && _dock_pending(record) && names ? record.id : 0;
                }
                if (!waiting)
                {
                    return;
                }
                _dock_place(dock, waiting); // spends its request first: the walk ends
            }
        }

        void place_panel(dock_t *dock, uint64_t id, const dock_place_t &place)
        {
            if (!dock || !id)
            {
                return;
            }
            uint32_t index = _dock_panel_ensure(dock, id);
            _dock_spend(&dock->panels.data[index]); // a new word replaces the last
            int32_t named = _dock_place_names(place) ? _dock_panel_index(*dock, _dock_place_names(place)) : -1;
            bool waits = named >= 0 && _dock_pending(dock->panels.data[named]);
            if (!dock->panels.data[index].docked || waits)
            {
                // **Remembered**: until its first `begin_panel`, for move_panel_beside's reason (the
                // header) - or, docked, until what its place names is placed
                dock->panels.data[index]._place = place;
                return;
            }
            _dock_target_t target = {};
            if (_dock_target_of(*dock, place, &target))
            {
                _dock_move(dock, id, target);
            }
        }

        void move_panel_beside(dock_t *dock, uint64_t id, uint64_t neighbour)
        {
            if (!id || !neighbour || id == neighbour)
            {
                return;
            }
            int32_t beside = _dock_panel_index(*dock, neighbour);
            if (beside < 0 || (!dock->panels.data[beside].docked && !_dock_pending(dock->panels.data[beside])))
            {
                return; // nothing to sit beside: the panel keeps whatever its first begin_panel would have given it
            }
            uint32_t moving = _dock_panel_ensure(dock, id);
            _dock_spend(&dock->panels.data[moving]);      // a new word replaces the last
            beside = _dock_panel_index(*dock, neighbour); // the ensure above may have grown the list
            if (!dock->panels.data[moving].docked || _dock_pending(dock->panels.data[beside]))
            {
                // Not docked yet, so it is **remembered** rather than docked here. Docking a
                // panel before anything has declared it would put a record with no label into
                // the bar - and the bar is declared before every panel, so it would draw a
                // nameless tab, and worse, the selected-panel rule below would see the panel
                // this one is being opened for as not yet submitted and hand the selection to
                // whatever tab happens to be first. Its own `begin_panel` docks it in the right
                // place a moment later, with its label, and none of that can happen. A docked
                // panel waits the same way for a neighbour still on its way, and is moved the
                // moment that one is placed. "After that one" is kept as said and resolved then.
                dock->panels.data[moving]._place_after = neighbour;
                return;
            }
            // Already docked, so it has a tab and a label and this is an ordinary move: a leaf's
            // tab order *is* its panels' order in the list, so "immediately after that one" is an
            // insert at its index plus one - the same move, and the same argument, a tab dropped
            // between two tabs makes. The index is the one before the move, which is what
            // `_dock_attach` compensates for when the panel being moved sits earlier.
            _dock_move(dock, id, {dock_zone_t::tab, dock->panels.data[beside].node, false, beside + 1, {}});
        }

        void clear_dock(dock_t *dock)
        {
            list_free(&dock->nodes);
            list_free(&dock->panels);
            list_free(&dock->spaces); // its ids go on from where they were: a window kept for an old one is never another's
            dock->drag_panel = 0;
            dock->_changed = false;
            dock->_spaces_changed = false;
            dock->_tear = {};
            dock->_focus = 0;
            dock->_select = 0;
        }

        // **A held place is said as the panel it holds**, at every door that hands a
        // panel's id out - a layout, `dock_window` - so the ghost's id never reaches an app, which
        // never declared it: a window of a floating space whose open tab is the held place is
        // titled after the torn-out panel for the whole of the drag.
        static uint64_t _dock_panel_said(const dock_t &dock, uint64_t panel)
        {
            int32_t held = panel == DOCK_GHOST ? _dock_panel_index(dock, DOCK_GHOST) : -1;
            return held >= 0 ? dock.panels.data[held]._held : panel;
        }

        static void _dock_layout_walk(const dock_t &dock, uint32_t index, uint32_t depth, dock_layout_node_t *nodes, uint32_t *node_cursor,
                                      uint64_t *panels, uint32_t *panel_cursor)
        {
            const dock_node_t &node = dock.nodes.data[index];
            dock_layout_node_t *record = &nodes[*node_cursor];
            *node_cursor += 1;
            *record = {};
            record->depth = depth;
            record->axis = node.axis;
            record->ratio = node.ratio;
            // a held place written as the panel it holds: nothing of the tree moved while a tab's
            // drag is in flight, so a layout taken then is the one a cancel leaves
            record->selected = _dock_panel_said(dock, node.selected);
            if (node.axis == split_axis_t::none)
            {
                for (uint32_t panel_index = 0; panel_index < dock.panels.length; panel_index++)
                {
                    if (dock.panels.data[panel_index].docked && dock.panels.data[panel_index].node == index)
                    {
                        panels[*panel_cursor] = _dock_panel_said(dock, dock.panels.data[panel_index].id);
                        *panel_cursor += 1;
                        record->panel_count++;
                    }
                }
            }
            else
            {
                _dock_layout_walk(dock, node.first, depth + 1, nodes, node_cursor, panels, panel_cursor);
                _dock_layout_walk(dock, node.second, depth + 1, nodes, node_cursor, panels, panel_cursor);
            }
        }

        uint32_t dock_layout(const dock_t &dock, dock_layout_node_t *nodes, uint64_t *panels, uint32_t *panel_count)
        {
            if (!nodes || !panels || !panel_count)
            {
                set_error("ui::dock_layout: nodes, panels and panel_count are required");
                return 0;
            }
            *panel_count = 0;
            if (dock.nodes.length == 0)
            {
                return 0;
            }
            // **One tree after another, the main space's first**, a floating space's
            // root carrying where its window stands
            uint32_t node_cursor = 0;
            _dock_layout_walk(dock, 0, 0, nodes, &node_cursor, panels, panel_count);
            for (uint32_t space_index = 1; space_index < dock.spaces.length; space_index++)
            {
                const dock_space_t &space = dock.spaces.data[space_index];
                if (dock._tear.drag && !dock._tear.last && space.id == dock._tear.space)
                {
                    continue; // a tab torn out under a drag in flight: its place is the held one, written above
                }
                uint32_t root_record = node_cursor;
                _dock_layout_walk(dock, space.root, 0, nodes, &node_cursor, panels, panel_count);
                nodes[root_record].rectangle = space.rectangle;
                memcpy(nodes[root_record].display, space.display, sizeof(space.display));
                nodes[root_record].display_bounds = space.display_bounds;
            }
            return node_cursor;
        }

        // **A floating space put back on its display**: application's rule for
        // every window's place, the space's three fields its place.
        static void _dock_display_restore(dock_space_t *space)
        {
            application::window_place_t kept = {};
            kept.rectangle = space->rectangle;
            snprintf(kept.display, sizeof(kept.display), "%s", space->display);
            kept.display_bounds = space->display_bounds;
            application::window_place_t place = application::place_on_display(kept);
            space->rectangle = place.rectangle;
            snprintf(space->display, sizeof(space->display), "%s", place.display);
            space->display_bounds = place.display_bounds;
        }

        bool set_dock_layout(dock_t *dock, const dock_layout_node_t *nodes, uint32_t node_count, const uint64_t *panels, uint32_t panel_count)
        {
            if ((node_count > 0 && !nodes) || (panel_count > 0 && !panels))
            {
                set_error("ui::set_dock_layout: %u nodes and %u panels given without their array", node_count, panel_count);
                return false;
            }
            allocator_t *allocator = dock->allocator ? dock->allocator : allocator_default();

            // Validate and build into fresh lists first: refused input leaves the dock as it was.
            list_t<dock_node_t> new_nodes = {};
            list_init(&new_nodes, allocator);
            list_t<uint32_t> stack = {}; // indices of splits still missing a child, innermost last
            list_init(&stack, allocator);
            const char *problem = nullptr;
            uint32_t panel_cursor = 0;
            uint32_t main_count = UINT32_MAX; // the main space's records: those before the second tree's root
            for (uint32_t record_index = 0; record_index < node_count && !problem; record_index++)
            {
                const dock_layout_node_t &record = nodes[record_index];
                if (record.axis != split_axis_t::none && record.axis != split_axis_t::columns && record.axis != split_axis_t::rows)
                {
                    problem = "an axis is not none / columns / rows";
                    break;
                }
                // **A number a record says is a number**: a ratio, a floating space's rectangle or the
                // bounds it was kept against that is not finite - a file's `nan` or `inf` - is a record that does not
                // hold, and the layout is refused whole, as every other one is: never a made-up share or place.
                if (!isfinite(record.ratio))
                {
                    problem = "a split's ratio is not a finite number";
                    break;
                }
                const rectangle_t &at = record.rectangle;
                const rectangle_t &was = record.display_bounds;
                if (!isfinite(at.x) || !isfinite(at.y) || !isfinite(at.width) || !isfinite(at.height) || !isfinite(was.x) || !isfinite(was.y) || !isfinite(was.width) ||
                    !isfinite(was.height))
                {
                    problem = "a floating space's place is not a finite number";
                    break;
                }
                uint32_t index = new_nodes.length;
                uint32_t parent = 0;
                bool root = record.depth == 0;
                if (record_index == 0)
                {
                    if (record.depth != 0)
                    {
                        problem = "the first node is not at depth 0";
                        break;
                    }
                }
                else if (root)
                {
                    // **The next space's tree**: the one before it whole, and this its
                    // root - its own parent
                    for (uint32_t entry = 0; entry < stack.length && !problem; entry++)
                    {
                        problem = new_nodes.data[stack.data[entry]].second == 0 ? "a split is missing a child" : nullptr;
                    }
                    if (problem)
                    {
                        break;
                    }
                    stack.length = 0;
                    parent = index;
                    if (main_count == UINT32_MAX)
                    {
                        main_count = index;
                    }
                }
                else
                {
                    // Unwind to the split this record is a child of: its depth is one less.
                    while (stack.length > 0)
                    {
                        uint32_t top = stack.data[stack.length - 1];
                        if (new_nodes.data[top].second != 0)
                        {
                            stack.length--; // both children linked: this split is done
                            continue;
                        }
                        break;
                    }
                    if (stack.length == 0)
                    {
                        problem = "a node has no split to belong to";
                        break;
                    }
                    parent = stack.data[stack.length - 1];
                    if (nodes[parent].depth + 1 != record.depth) // the layout indices match new_nodes indices one to one
                    {
                        problem = "a node's depth does not sit one under its split";
                        break;
                    }
                }
                dock_node_t *built = list_push_zeroed(&new_nodes);
                built->axis = record.axis;
                built->ratio = clamp(record.ratio, 0.0f, 1.0f);
                built->parent = parent;
                if (!root)
                {
                    dock_node_t *owner = &new_nodes.data[parent];
                    if (owner->first == 0)
                    {
                        owner->first = index;
                    }
                    else
                    {
                        owner->second = index;
                    }
                }
                if (record.axis != split_axis_t::none)
                {
                    if (record.panel_count != 0)
                    {
                        problem = "a split carries panels";
                        break;
                    }
                    list_push(&stack, index);
                }
                else
                {
                    if (panel_cursor + record.panel_count > panel_count)
                    {
                        problem = "more panels named than given";
                        break;
                    }
                    bool selected_placed = record.selected == 0 && record.panel_count == 0;
                    for (uint32_t tab = 0; tab < record.panel_count && !problem; tab++)
                    {
                        uint64_t id = panels[panel_cursor + tab];
                        if (id == 0)
                        {
                            problem = "a panel id is 0";
                            break;
                        }
                        for (uint32_t seen = 0; seen < panel_cursor + tab; seen++)
                        {
                            if (panels[seen] == id)
                            {
                                problem = "a panel id appears twice";
                                break;
                            }
                        }
                        selected_placed = selected_placed || id == record.selected;
                    }
                    // An unset selection resolves to the first tab; a selection naming a
                    // panel that is not here is the malformed case worth refusing.
                    built->selected = record.selected != 0 ? record.selected
                                                           : (record.panel_count > 0 ? panels[panel_cursor] : 0);
                    if (!problem && record.selected != 0 && !selected_placed)
                    {
                        problem = "a leaf's selected panel is not among its tabs";
                    }
                    panel_cursor += record.panel_count;
                }
            }
            if (!problem && stack.length > 0)
            {
                for (uint32_t entry = 0; entry < stack.length; entry++)
                {
                    if (new_nodes.data[stack.data[entry]].second == 0)
                    {
                        problem = "a split is missing a child";
                        break;
                    }
                }
            }
            if (!problem && panel_cursor != panel_count)
            {
                problem = "more panels given than placed";
            }
            list_free(&stack);
            if (problem)
            {
                list_free(&new_nodes);
                set_error("ui::set_dock_layout: %s", problem);
                return false;
            }

            // **The spaces**: the main space as the dock had it - its window is the
            // app's, whatever the layout - and a floating space for each later tree, its id dealt
            // afresh and its window wanted where the layout says, on its display. Where the dock
            // does not float they are left out: their records dropped and their panels undocked.
            if (main_count == UINT32_MAX)
            {
                main_count = new_nodes.length;
            }
            if (!dock->floating)
            {
                new_nodes.length = main_count;
            }
            _dock_prepare(dock);
            list_t<dock_space_t> new_spaces = {};
            list_init(&new_spaces, allocator);
            dock_space_t main_space = dock->spaces.data[0];
            main_space.root = 0;
            list_push(&new_spaces, main_space);
            for (uint32_t record_index = main_count; record_index < new_nodes.length; record_index++)
            {
                if (nodes[record_index].depth != 0)
                {
                    continue;
                }
                dock_space_t *space = list_push_zeroed(&new_spaces);
                space->id = ++dock->_next_space;
                space->root = record_index;
                space->rectangle = nodes[record_index].rectangle;
                memcpy(space->display, nodes[record_index].display, sizeof(space->display));
                space->display[sizeof(space->display) - 1] = 0;
                space->display_bounds = nodes[record_index].display_bounds;
                _dock_display_restore(space);
            }

            // The trees stand: rebuild the panel list in layout order, keeping what the dock
            // already knows about each id (its label, its icon), and carry the leftovers over
            // undocked - they re-dock on their next begin_panel rather than being forgotten.
            list_t<dock_panel_t> new_panels = {};
            list_init(&new_panels, allocator);
            panel_cursor = 0;
            for (uint32_t record_index = 0; record_index < node_count; record_index++)
            {
                const dock_layout_node_t &record = nodes[record_index];
                if (record.axis != split_axis_t::none)
                {
                    continue;
                }
                if (record_index >= new_nodes.length)
                {
                    panel_cursor += record.panel_count; // a floating space left out: its panels are leftovers, undocked
                    continue;
                }
                for (uint32_t tab = 0; tab < record.panel_count; tab++)
                {
                    uint64_t id = panels[panel_cursor++];
                    int32_t known = _dock_panel_index(*dock, id);
                    dock_panel_t built = {};
                    if (known >= 0)
                    {
                        built = dock->panels.data[known];
                    }
                    built.id = id;
                    built.docked = true;
                    built.closed = false;
                    built.node = record_index;
                    built._place = {}; // a layout said is the panel's place: a request it had is spent
                    built._place_after = 0;
                    list_push(&new_panels, built);
                }
            }
            for (uint32_t old_index = 0; old_index < dock->panels.length; old_index++)
            {
                bool placed = false;
                for (uint32_t new_index = 0; new_index < new_panels.length; new_index++)
                {
                    placed = placed || new_panels.data[new_index].id == dock->panels.data[old_index].id;
                }
                if (!placed)
                {
                    dock_panel_t leftover = dock->panels.data[old_index];
                    leftover.docked = false;
                    list_push(&new_panels, leftover);
                }
            }
            list_free(&dock->nodes);
            list_free(&dock->panels);
            list_free(&dock->spaces);
            dock->nodes = new_nodes;
            dock->panels = new_panels;
            dock->spaces = new_spaces;
            dock->drag_panel = 0;
            dock->_select = 0; // a layout says what is in front in every leaf
            // A leaf the layout leaves with no tab - a document gone since the layout was saved - goes as one emptied at
            // run time does (`_dock_leaf_emptied`), one at a time since a collapse renumbers the slots, until none goes:
            // the main space's root is the one it keeps.
            for (bool emptied = true; emptied;)
            {
                emptied = false;
                for (uint32_t node = 0; node < dock->nodes.length && !emptied; node++)
                {
                    if (dock->nodes.data[node].axis == split_axis_t::none && _dock_leaf_tabs(*dock, node) == 0 && _dock_leaf_emptied(dock, node, nullptr))
                    {
                        emptied = true;
                    }
                }
            }
            dock->_changed = true;
            dock->_spaces_changed = true;
            return true;
        }

        constexpr float32_t DOCK_MINIMUM_SIZE = 64.0f;       // points a split may not make a region smaller than
        constexpr float32_t DOCK_TAB_MAXIMUM_WIDTH = 260.0f; // a long label truncates rather than taking the bar
        constexpr float32_t DOCK_TAB_DETAIL_ALPHA = 0.7f;    // of the label's color: a tab's second text, dimmer beside it
        constexpr float32_t DOCK_TAB_DRAG_THRESHOLD = 4.0f;  // points a tab press travels before it is a drag rather than a click
        constexpr float32_t DOCK_ROOT_BAND = 18.0f;          // points of the dockspace's own edge that split the root
        constexpr float32_t DOCK_EDGE_FRACTION = 0.25f;      // of a region: how far in from an edge still means "split there"
        constexpr float32_t DOCK_PREVIEW_ALPHA = 0.18f;      //
        constexpr float32_t DOCK_DIVIDER_HOVER_ALPHA = 0.4f; //
        constexpr float32_t DOCK_INSERTION_WIDTH = 2.0f;     // points: the line between two tabs a drop would land between
        constexpr float32_t DOCK_HELD_DASH = 4.0f;           // points: a dash of the held place's outline
        constexpr float32_t DOCK_HELD_GAP = 3.0f;            // ... and the gap after it
        constexpr const char *DOCK_BAR_NAME = "bar";
        constexpr const char *DOCK_TABS_NAME = "tabs";
        constexpr const char *DOCK_TAB_NAME = "tab";
        constexpr const char *DOCK_CLOSE_NAME = "close";
        constexpr const char *DOCK_TAIL_NAME = "tail";
        constexpr const char *DOCK_DIVIDER_NAME = "divider";
        constexpr const char *DOCK_PANEL_NAME = "panel";
        constexpr const char *DOCK_OVERFLOW_NAME = "dock overflow";
        constexpr const char *DOCK_PREVIEW_NAME = "dock preview";

        // The ids of what a dock asks about from outside the box it is declared in - a tab before
        // the shell is open, a tab and a panel from `focused_panel` anywhere in a frame - built from
        // the shell's id by the path the declarations take: a bar keyed by its leaf under the shell,
        // the tabs' row under the bar, a tab keyed by its panel; a panel keyed by its id under the
        // shell. One definition each, so the asking and the declaring cannot drift.
        static uint64_t _dock_tab_id(uint64_t shell, uint32_t node, uint64_t panel)
        {
            return child_id(child_id(child_id(shell, DOCK_BAR_NAME, node), DOCK_TABS_NAME), DOCK_TAB_NAME, panel);
        }

        // **A panel's id is the dock's and the panel's, never a window's**: its
        // element is declared under `box_t::id_root` with it, so its subtree has one set of ids - and
        // in a share group one set of state - in whichever window it stands. The dock's identity is
        // its address, as the tab's payload names it. The one definition: the dock declares its
        // panels by it and an app names them by it.
        uint64_t dock_panel_id(const dock_t &dock, uint64_t panel)
        {
            return child_id((uint64_t)(uintptr_t)&dock, DOCK_PANEL_NAME, panel);
        }

        // **The space a window shows**, asked of its window and never of the
        // dockspace declared last: the floating space handed that window, else the main space where
        // it is the one the main space is shown in - kept as the window where that is valid and as
        // the member's `frame_seed` where it is not, two headless members otherwise being one
        // "invalid window". -1: the window shows none.
        static int32_t _dock_space_find(const dock_t &dock, application::window_t window, uint64_t seed)
        {
            bool valid = handle_is_valid(window.handle);
            for (uint32_t index = 1; valid && index < dock.spaces.length; index++)
            {
                if (handle_equals(dock.spaces.data[index].window.handle, window.handle))
                {
                    return (int32_t)index;
                }
            }
            if (dock.spaces.length == 0 || !dock.spaces.data[0]._claimed)
            {
                return -1;
            }
            const dock_space_t &main = dock.spaces.data[0];
            if (handle_is_valid(main.window.handle))
            {
                return valid && handle_equals(main.window.handle, window.handle) ? 0 : -1;
            }
            return !valid && main._seed == seed ? 0 : -1;
        }

        // ... and as a dockspace asks it: a claim by a window that is no longer valid lapses, and the
        // first dockspace of the dock declared where the main space is shown nowhere claims it. A
        // window the dock was handed for a space that has gone claims nothing: it shows an empty
        // shell until the app gives it back.
        static int32_t _dock_space_shown(dock_t *dock, builder_t builder)
        {
            application::window_t window = ui::window(context(builder));
            uint64_t seed = frame_seed(builder);
            dock_space_t *main = &dock->spaces.data[0];
            if (main->_claimed && handle_is_valid(main->window.handle) && !application::is_valid(main->window))
            {
                main->_claimed = false;
                main->window = {};
            }
            int32_t found = _dock_space_find(*dock, window, seed);
            if (found >= 0 || main->_claimed)
            {
                return found;
            }
            bool valid = handle_is_valid(window.handle);
            main->_claimed = true;
            main->window = valid ? window : application::window_t{};
            main->_seed = valid ? 0 : seed;
            return 0;
        }

        // The divider drag's anchor, which is the only thing about a dockspace that has to
        // outlive a frame and is not the caller's: the first child's extent when the press
        // landed. A drag is absolute travel over that, like every other drag here.
        struct _dock_state_t
        {
            uint32_t anchor_node;
            float32_t anchor_extent;
        };

        static state_kind_t _dock_kind(builder_t builder)
        {
            return register_state(context(builder), "ui.dock", sizeof(_dock_state_t), alignof(_dock_state_t), state_lifetime_t::while_declared);
        }

        // What is the same for every bar of a dockspace. What a bar's tabs are - their height,
        // slant and corners - is that bar's own (_dock_bar_tabs), since a bar below another may be
        // another height than the top one.
        struct _dock_metrics_t
        {
            float32_t bar_height;       // a bar along the dockspace's top edge
            float32_t lower_bar_height; // every other bar
            float32_t tab_height;       // as asked: 0 = the tabs fill their bar
            bool tab_angled;
            float32_t tab_corner_radius; // as asked
            float32_t divider;
            float32_t minimum_size;
            float32_t tab_padding;
            float32_t gap;
            float32_t glyph;
        };

        static _dock_metrics_t _dock_metrics(builder_t builder, const dockspace_options_t &options)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            _dock_metrics_t geometry = {};
            geometry.bar_height = options.tab_bar_height > 0.0f ? options.tab_bar_height : toolbar_height(builder);
            geometry.lower_bar_height = options.lower_tab_bar_height > 0.0f ? options.lower_tab_bar_height : geometry.bar_height;
            geometry.tab_height = options.tab_height;
            geometry.tab_angled = options.tab_shape == dock_tab_shape_t::angled;
            geometry.tab_corner_radius = options.tab_corner_radius;
            geometry.divider = tokens.divider_width > 0.0f ? tokens.divider_width : 3.0f;
            geometry.minimum_size = options.minimum_size > 0.0f ? options.minimum_size : DOCK_MINIMUM_SIZE;
            geometry.tab_padding = tokens.tab_padding_x > 0.0f ? tokens.tab_padding_x : metrics.padding_x * 1.6f;
            geometry.gap = metrics.spacing_x * 0.5f;
            geometry.glyph = metrics.font_size;
            return geometry;
        }

        // The tabs of one leaf's bar: from the height *this* bar resolves to, which is the one
        // door every reader of a tab's height, slant or corner goes through - the tab's box and its
        // corners, its silhouette and outline, its label's inset, the rule between two tabs, the
        // overflow control, and the strip a tab drag's insertion line spans over the bar.
        static _dock_tabs_t _dock_bar_tabs(const _dock_metrics_t &geometry, const dock_t &dock, uint32_t node)
        {
            return _dock_tabs(_dock_bar_height(dock, node, geometry.bar_height, geometry.lower_bar_height), geometry.tab_height, geometry.tab_angled,
                              geometry.tab_corner_radius);
        }

        // The tab's silhouette as a path in its own space: the bottom edge, up the leaning
        // left side, across the top with its two corners rounded, and down the right. Only the
        // angled shape needs one - a rectangular tab is its box's own fill and corner radius,
        // which costs no mask at all. The width is **last frame's**, because a path is built at
        // declaration and the solve has not run: a tab that has never been laid out draws its
        // rectangular form for that one frame, which is the same one-late rule the tab bar
        // already runs on for its labels.
        static void _dock_tab_path(shapes::path_t *path, float32_t width, float32_t height, float32_t slant, float32_t radius)
        {
            float32_t half = width * 0.5f - 1.0f;
            slant = slant < half ? slant : (half > 0.0f ? half : 0.0f);
            float32_t corner = radius;
            float32_t run = width - slant * 2.0f;
            if (corner > run * 0.5f)
            {
                corner = run * 0.5f;
            }
            if (corner < 0.0f)
            {
                corner = 0.0f;
            }
            shapes::move_to(path, {0.0f, height});
            shapes::line_to(path, {slant, corner});
            if (corner > 0.5f)
            {
                shapes::arc_to(path, {corner, corner}, 0.0f, false, true, {slant + corner, 0.0f});
                shapes::line_to(path, {width - slant - corner, 0.0f});
                shapes::arc_to(path, {corner, corner}, 0.0f, false, true, {width - slant, corner});
            }
            else
            {
                shapes::line_to(path, {slant, 0.0f});
                shapes::line_to(path, {width - slant, 0.0f});
            }
            shapes::line_to(path, {width, height});
            shapes::close(path);
        }

        // The selected tab's outline, which is what `chrome_border` documents and what only the
        // presets whose chrome draws its edges set - the two light ones and Tiniri Dark, which
        // is exactly where it shows. It runs round the silhouette and **stops at the bar's
        // bottom edge**: stroked open, so the tab stays open into the content below it the way
        // a browser tab is, with the bar's own rule broken under it by the tab's fill.
        //
        // A polyline rather than a border on the box, because a box's border has four sides and
        // the fourth is the one that must not be there. It is inset by half a device pixel: an
        // element that clips its children clips its own drawing too, and a centred hairline on
        // the very edge would lose half of itself to that clip.
        static void _dock_tab_outline(render_buffer_t buffer, float32_t width, float32_t height, float32_t slant, float32_t radius, float32_t inset, color_t color)
        {
            constexpr uint32_t ARC_SEGMENTS = 6;
            vector2_t points[6 + ARC_SEGMENTS * 2] = {};
            uint32_t count = 0;
            float32_t half = width * 0.5f - 1.0f;
            slant = slant < half ? slant : (half > 0.0f ? half : 0.0f);
            float32_t run = width - slant * 2.0f;
            float32_t corner = radius > run * 0.5f ? run * 0.5f : radius;
            corner = corner > 0.0f ? corner : 0.0f;
            float32_t left = slant + inset;
            float32_t right = width - slant - inset;
            float32_t top = inset;
            points[count++] = {inset, height};
            if (corner > 0.5f)
            {
                points[count++] = {left, corner + top};
                for (uint32_t step = 1; step <= ARC_SEGMENTS; step++)
                {
                    float32_t angle = PI + PI * 0.5f * ((float32_t)step / (float32_t)ARC_SEGMENTS);
                    points[count++] = {left + corner + corner * cosf(angle), top + corner + corner * sinf(angle)};
                }
                for (uint32_t step = 0; step <= ARC_SEGMENTS; step++)
                {
                    float32_t angle = PI * 1.5f + PI * 0.5f * ((float32_t)step / (float32_t)ARC_SEGMENTS);
                    points[count++] = {right - corner + corner * cosf(angle), top + corner + corner * sinf(angle)};
                }
            }
            else
            {
                points[count++] = {left, top};
                points[count++] = {right, top};
            }
            points[count++] = {width - inset, height};
            add_stroke(buffer, points, count, {.width = pixels(1.0f), .join = shapes::join_t::round, .paint = solid(color)});
        }

        // The bar's one fold, lowest first: an unselected tab, then the app's controls
        // at either end, then the tab in front.
        constexpr uint32_t DOCK_FOLD_TAB = 0;
        constexpr uint32_t DOCK_FOLD_CONTROLS = 1;
        constexpr uint32_t DOCK_FOLD_SELECTED = 2;

        // One tab. A press selects, a middle click closes, the close mark closes, a right click is
        // the app's menu (`dock_event_t::context_menu`), and a press of the left that travels
        // starts the drag the dockspace finishes - the core's own drag, so nothing here tracks a
        // pointer. The close request is queued rather than applied: closing a
        // panel can collapse nodes out from under the walk that is drawing them.
        static void _dock_tab(builder_t builder, dock_t *dock, uint32_t panel_index, uint32_t node_index, const _dock_metrics_t &geometry,
                              const _dock_tabs_t &tabs, const dockspace_options_t &options, bool leading_rule, bool holds_keyboard, dock_event_t *event,
                              uint64_t *close_request, source_t source)
        {
            const theme_t &tokens = theme(builder);
            dock_panel_t &record = dock->panels.data[panel_index];
            dock_node_t &node = dock->nodes.data[node_index];
            bool selected = _dock_leaf_showing(*dock, node_index) == record.id; // drawn in front: the selection, or what stands for a hidden one
            // **The open tab of a leaf that does not hold the keyboard is drawn faded**: its
            // label, icon and close mark in `text_muted`, its accent line and an app's own color
            // DOCK_TAB_UNFOCUSED_FADE of the way to its fill, the fill and the outline as they are - so
            // it still says which tab is open there, and the leaf that does hold the keyboard says so
            // by being the one at full strength. Per leaf and not per panel: in the frame a click
            // selects another tab of the leaf, the tab drawn open is still the one before.
            bool faded = selected && !holds_keyboard;
            // **The held place**: the ghost of a panel torn out, its tab
            // where the panel's was, faded as a thing being dragged is drawn where it was, with no
            // close mark - a box and no item, answering nothing, so nothing is pressed or dropped on it.
            bool held = record._held != 0;

            uint64_t tab_id = id(builder, DOCK_TAB_NAME, record.id);
            item_t before = interaction(builder, tab_id);
            box_t tab = {};
            tab.id = DOCK_TAB_NAME;
            tab.key = record.id;
            tab.width = fit(0.0f, DOCK_TAB_MAXIMUM_WIDTH); // the solver measures the label; a long one truncates
            tab.height = fixed(tabs.height);
            tab.direction = direction_t::row;
            tab.overflow = overflow_t::clip;
            tab.priority = selected ? DOCK_FOLD_SELECTED : DOCK_FOLD_TAB; // the selected tab is the last to fold into the overflow
            tab.source = source;
            if (held)
            {
                tab.style.opacity = {DRAG_SOURCE_OPACITY, true};
            }
            // The selected tab is filled with the page background so it joins the content under
            // it; the rest sit on the recessed bar and light up under the pointer. An angled
            // tab draws its silhouette instead, so its box carries no fill of its own.
            if (tabs.slant <= 0.0f)
            {
                tab.style.corner_radius = {points(tabs.radius), points(tabs.radius), points(0.0f), points(0.0f)};
                color_t tab_fill = selected ? tokens.background
                                            : _state_fill(builder, before.id, before.state, {}, tokens.surface_hovered, tokens.surface_hovered);
                if (tab_fill.a > 0.0f)
                {
                    tab.style.fill = solid(tab_fill);
                }
            }
            // **The tab is a drag source of the dock's own flavour**: this dock
            // and this panel, a move, pictured by the core's image as the tab is drawn - its icon
            // and label in the app's color and face for the tab, unfaded, {} being the core's
            // own. Copied at declaration, so the stack is where they belong.
            _dock_payload_t carried = {(uint64_t)(uintptr_t)dock, record.id};
            application::clipboard_flavor_t flavor = {DOCK_FORMAT.text, &carried, sizeof(carried)};
            drag_source_t tab_source = {};
            tab_source.flavors = &flavor;
            tab_source.flavor_count = 1;
            tab_source.operations = application::DROP_MOVE;
            tab_source.image.figures = record.figures;
            tab_source.image.icon = record.icon;
            char name[DOCK_PANEL_NAME_CAPACITY];
            _dock_panel_name(record, name, sizeof(name)); // the image's and the item's: copied when they are declared
            tab_source.image.label = name;
            tab_source.image.label_color = record.tab_text_color;
            tab_source.image.face = record.tab_face;
            item_options_t taken = {};
            // the right button for the app's menu: it drags nothing, the drag
            // being the left button's alone (`drag_buttons` left at its default), and its click
            // selects nothing - only the left's does, below
            taken.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_MIDDLE | POINTER_BUTTON_RIGHT;
            taken.drag_source = &tab_source;
            taken.drag_threshold = DOCK_TAB_DRAG_THRESHOLD;
            // told how long a payload drag is held over it: it comes forward for one (below) - but
            // for a tab's own drag, which is the dock's to place and brings no neighbour forward
            taken.drag_hover = !dock->_frame.tab_drag;
            taken.no_blur = true;
            taken.no_focus_ring = true;
            taken.cursor = application::cursor_t::pointer;
            taken.role = role_t::tab;
            taken.label = name;
            item_t item = {};
            if (held)
            {
                item.element = begin_box(builder, tab, source);
                item.rectangle = element_result(builder, tab_id).rectangle;
            }
            else
            {
                item = begin_item(builder, tab, taken, source);
            }

            if (tabs.slant > 0.0f)
            {
                float32_t width = item.rectangle.width / item.scale; // last frame's pixels, by the scale they were solved at
                color_t fill = selected ? tokens.background
                                        : _state_fill(builder, before.id, before.state, {}, tokens.surface_hovered, tokens.surface_hovered);
                if (width > 1.0f && fill.a > 0.0f)
                {
                    shapes::path_t path = {};
                    shapes::path_init(&path, allocator_temporary());
                    _dock_tab_path(&path, width, tabs.height, tabs.slant, tabs.radius);
                    add_path(element_render(builder, item.element), path, solid(fill));
                    shapes::path_free(&path);
                }
            }
            if (selected && tokens.chrome_border.a > 0.0f)
            {
                // Last frame's width, as the angled silhouette's own fill already is: a tab is
                // as wide as its label, which does not change under the pointer.
                // In points by the scale it was solved at; the half pixel it is inset by is this
                // frame's, being drawn now.
                float32_t outline_width = item.rectangle.width / item.scale;
                if (outline_width > 1.0f)
                {
                    _dock_tab_outline(element_render(builder, item.element), outline_width, tabs.height, tabs.slant, tabs.radius, 0.5f / scale(builder),
                                      tokens.chrome_border);
                }
            }
            // Two unselected tabs that touch have nothing between them to see - both are the
            // recessed bar. The hairline goes on the *leading* edge rather than the trailing
            // one because x = 0 is the only coordinate a tab knows at declaration: its width
            // is the solve's.
            if (leading_rule)
            {
                box(builder,
                    {.width = fixed(pixels(1)),
                     .height = percent(0.5f),
                     .position = position_t::absolute,
                     .offset = {0.0f, tabs.height * 0.25f},
                     .style = {.fill = solid(tokens.border)},
                     .source = source},
                    source);
            }
            if (selected && options.tab_accent_line)
            {
                // An absolute child rather than a stroke: the tab's width is not known at
                // declaration, and a `grow` extent on an absolute child resolves against the
                // box it is placed in.
                color_t accent = faded ? color_interpolate(tokens.accent, tokens.background, DOCK_TAB_UNFOCUSED_FADE) : tokens.accent;
                box(builder, {.width = grow(), .height = fixed(2.0f), .position = position_t::absolute, .style = {.fill = solid(accent)}, .source = source}, source);
            }

            // `fit`, not `grow`: the tab is as wide as this row measures, and a grow child
            // measures as its minimum - which is how a tab bar of empty tabs happens.
            begin_box(builder,
                      {.height = grow(),
                       .direction = direction_t::row,
                       .gap = points(geometry.gap),
                       .padding = edges(geometry.tab_padding + tabs.slant * 0.5f, 0.0f),
                       .align_y = alignment_t::center,
                       .source = source},
                      source);
            // The app's color wins outright over the selection's, because what an app says with
            // it - provisional, unsaved, untracked - is about the tab and not about which tab is
            // in front, and the tab's own fill already carries that. Its face is unset in the
            // ordinary case, and an unset face in a style is the inherited one.
            color_t label_color = record.tab_text_color.a > 0.0f ? record.tab_text_color : (selected && !faded ? tokens.text : tokens.text_muted);
            if (faded && record.tab_text_color.a > 0.0f)
            {
                label_color = color_interpolate(record.tab_text_color, tokens.background, DOCK_TAB_UNFOCUSED_FADE);
            }
            if (record.figures && record.icon < record.figures->count)
            {
                icon(builder, *record.figures, record.icon, {.size = geometry.glyph, .paint = solid(label_color), .source = source}, source);
            }
            text(builder, record.label,
                 {.truncate = pyco::text::truncate_t::end, .style = {.text = solid(label_color), .face = record.tab_face}, .id = "label", .source = source}, source);
            if (record.detail[0] != 0)
            {
                // **The second text gives way first**: elided at its end, and gone whole
                // once its room is narrower than its ellipsis, before the label gives anything
                text(builder, record.detail,
                     {.truncate = pyco::text::truncate_t::end,
                      .width = {.kind = extent_kind_t::fit, .shrinks_first = true},
                      .style = {.text = solid(_fade(label_color, DOCK_TAB_DETAIL_ALPHA)), .face = record.tab_face},
                      .id = "detail",
                      .source = source},
                     source);
            }
            // The close mark is declared whenever the tab has one and drawn only while the tab
            // is selected or hovered, so a tab never changes width as the pointer crosses it.
            if (!record.no_close && !held)
            {
                item_t close = begin_item(builder,
                                          {.id = DOCK_CLOSE_NAME,
                                           .width = fixed(geometry.glyph),
                                           .height = fixed(geometry.glyph),
                                           .align_x = alignment_t::center,
                                           .align_y = alignment_t::center,
                                           .style = {.corner_radius = corners(_metrics(builder).corner_radius)},
                                           .source = source},
                                          {.no_blur = true, .no_focus_ring = true, .cursor = application::cursor_t::pointer, .role = role_t::button, .label = "close"},
                                          source);
                if (selected || item.hovered || item.state == control_state_t::hovered)
                {
                    float32_t half = geometry.glyph * 0.25f;
                    vector2_t centre = {geometry.glyph * 0.5f, geometry.glyph * 0.5f};
                    vector2_t fall[2] = {{centre.x - half, centre.y - half}, {centre.x + half, centre.y + half}};
                    vector2_t rise[2] = {{centre.x - half, centre.y + half}, {centre.x + half, centre.y - half}};
                    render_buffer_t buffer = element_render(builder, close.element);
                    color_t mark = close.hovered ? tokens.text : label_color;
                    if (close.hovered)
                    {
                        add_rect(buffer, {0.0f, 0.0f, geometry.glyph, geometry.glyph}, {.fill = solid(tokens.surface_hovered), .corner_radius = corners(_metrics(builder).corner_radius)});
                    }
                    add_stroke(buffer, fall, 2, {.paint = solid(mark), .width = pixels(1.5f), .cap = shapes::cap_t::round});
                    add_stroke(buffer, rise, 2, {.paint = solid(mark), .width = pixels(1.5f), .cap = shapes::cap_t::round});
                }
                end_box(builder); // the close mark
                if (close.clicked)
                {
                    *close_request = record.id;
                }
            }
            end_box(builder); // the content row
            end_box(builder); // the tab
            if (record.tooltip[0] != 0)
            {
                // the tab's own: the core's, with `_tooltip_dwell`'s rule - the one dwell, put
                // away by a press, a hold or any drag until the pointer leaves - and none on the held
                // place, which is no item and so never hovered
                tooltip(builder, record.tooltip, {}, source);
            }

            // **A payload drag held over the tab brings its panel forward**, as a press on it
            // would: that is how a drag reaches a target in a panel that was behind another tab
            // when it began. The tab takes nothing itself - nothing is dropped on a tab. **A tab's
            // own drag springs nothing**: it is a payload now, and a tab dragged
            // along a bar is the dock's to place, a neighbour it passes over staying behind - asked
            // of any dock's tab, here as in the option above, a frame late as that one is. The
            // panel that comes forward may hide the very panel the drag began in, when the two
            // share a bar: the drag goes on, since a payload drag outlives the item it began on.
            bool sprung = !held && !dock->_frame.tab_drag && !selected && drag_sprung(builder, item); // asked only of a tab that is not in front: the question asks for the frame it is answered in
            // The tab in front for a hidden selection is not the selection: a click on it
            // is the person's word, and selects it.
            if ((item.clicked || sprung) && node.selected != record.id)
            {
                node.selected = record.id;
                event->selected = record.id;
                event->sprung = sprung; // a click in the same frame says otherwise, below
                dock->_changed = true;
            }
            // **A click on a tab gives its panel the keyboard** - at the click and never at
            // the press, so a tab drag and a spring move nothing - as a request on the panel's own
            // element, which begin_panel declares later in this same frame. The panel's ground and
            // not something in it: an app that wants its editor to have the keyboard asks on
            // `selected`, after the dockspace, and that later request wins - which is why a click on
            // the tab already open says `selected` too. Nothing is asked where the keyboard is in the
            // panel already: a click on the open tab of the leaf being typed in leaves it where it is.
            if (item.clicked)
            {
                event->selected = record.id;
                event->sprung = false;
                uint64_t panel_element = dock_panel_id(*dock, record.id);
                if (!focus_within(builder, panel_element))
                {
                    focus(builder, panel_element, focus_reason_t::pointer);
                }
            }
            if (item.double_clicked)
            {
                // Reported and nothing else: what a second click on a tab means is the app's.
                // The first click of the pair has already selected it, which is the order an
                // editor that pins a provisional tab on a double click needs.
                event->activated = record.id;
            }
            if (item.middle_clicked)
            {
                *close_request = record.id; // a `no_close` panel's request refused by request_close_panel, the one rule
            }
            if (item.right_clicked)
            {
                event->context_menu = record.id; // reported and nothing else: the menu and what is in it are the app's
            }
        }

        // The chrome/content boundary where a dock's chrome meets its content: one point of
        // `chrome_border` along an element's edge, `y` in its own space. A preset that leaves the
        // token unset draws nothing here by the renderer's own rule - a fill with no alpha is no
        // record - and not by a test of this one's. Asked by a bar for its bottom rule and by a
        // split into rows for its divider's top edge.
        static void _dock_chrome_rule(builder_t builder, element_t element, float32_t y, float32_t width)
        {
            add_rect(element_render(builder, element), {0.0f, y, width, 1.0f}, {.fill = solid(theme(builder).chrome_border)});
        }

        // The room at a bar's end - the corner's system buttons, the tabs' offset - which never folds:
        // a spacer would be a candidate of the bar's fold like any other child.
        static void _dock_bar_edge(builder_t builder, float32_t width, source_t source)
        {
            begin_box(builder, {.width = fixed(width), .never_collapse = true, .source = source}, source);
            end_box(builder);
        }

        // One leaf's tab bar, placed absolutely over the rectangle the solve gave its node.
        // The tabs are a **collapsing row**: what does not fit is hidden, read back next frame
        // and offered in the overflow menu, and the selected tab's higher priority is what
        // keeps it on the bar rather than the bumping the imgui version had to do by hand.
        static void _dock_tab_bar(builder_t builder, dock_t *dock, uint32_t node_index, const _dock_metrics_t &geometry, const dockspace_options_t &options,
                                  const application::titlebar_metrics_t &system, bool holds_keyboard, dock_event_t *event, uint64_t *close_request, source_t source)
        {
            const theme_t &tokens = theme(builder);
            dock_node_t &node = dock->nodes.data[node_index];
            vector2_t origin = dock->_frame.origin;
            float32_t width = node.maximum.x - node.minimum.x;
            float32_t height = node.content_minimum.y - node.minimum.y; // the solve's, held to the region
            if (width < 1.0f || height < 1.0f)
            {
                return;
            }
            _dock_tabs_t tabs = _dock_bar_tabs(geometry, *dock, node_index);

            uint64_t bar_id = id(builder, DOCK_BAR_NAME, node_index);
            uint64_t tabs_id = child_id(bar_id, DOCK_TABS_NAME);
            // What the solve hid last frame, asked before the row is declared: the overflow
            // control appears only once something has been hidden, which is what keeps the two
            // states from oscillating.
            bool overflowed = false;
            for (uint32_t panel_index = 0; panel_index < dock->panels.length && !overflowed; panel_index++)
            {
                const dock_panel_t &record = dock->panels.data[panel_index];
                if (record.docked && record.node == node_index)
                {
                    overflowed = element_result(builder, child_id(tabs_id, DOCK_TAB_NAME, record.id)).hidden;
                }
            }

            box_t bar = {};
            bar.id = DOCK_BAR_NAME;
            bar.key = node_index;
            bar.width = fixed(width);
            bar.height = fixed(height);
            bar.position = position_t::absolute;
            bar.offset = {node.minimum.x - origin.x, node.minimum.y - origin.y};
            bar.direction = direction_t::row;
            bar.align_y = alignment_t::end; // the tabs sit on the bar's bottom edge, so a shorter tab leaves its top clear
            bar.overflow = overflow_t::clip;
            bar.style.fill = solid(tokens.background_recessed);
            // **A bar is a titlebar only where it stands in the titlebar's band**: along
            // the dockspace's top edge, which is what `titlebar` says the dock is run under. A bar
            // below another - a split into rows - stands in the middle of the window, and its empty
            // space moved the window under the very divider a person was reaching for. Which bars
            // those are is one definition, asked by the solve for the bar's height as well
            // (_dock_along_top). What drags is then the core's rule and not a list this keeps.
            bar.window_drag = options.titlebar && _dock_along_top(*dock, node_index);
            // **One fold across the bar**: the tabs' row folds with it, so the app's
            // controls give way after the unselected tabs and before the tab in front (the
            // priorities above DOCK_FOLD_TAB). The room at its ends never folds.
            bar.collapse = true;
            bar.source = source;
            element_t strip = begin_box(builder, bar, source);
            // The bar's bottom rule is the chrome/content boundary. Under the tabs, so the
            // selected tab's own fill breaks it - which is what makes the tab open into its
            // panel the way a browser tab does.
            _dock_chrome_rule(builder, strip, height - 1.0f, width);

            dock_tab_bar_t bar_info = {};
            bar_info.node = node_index;
            bar_info.selected = _dock_leaf_showing(*dock, node_index);
            bar_info.minimum = node.minimum;
            bar_info.maximum = {node.maximum.x, node.content_minimum.y};
            _dock_bar_room_t room = _dock_bar_room({node.minimum.x, node.minimum.y, width, height}, frame_size(builder), system, options.titlebar, options.tabs_offset,
                                                   options.tabs_offset_trailing, options.tab_bar_leading != nullptr, options.tab_bar_trailing != nullptr);
            // (a room of nothing declares nothing, so a bar at no corner is the tree it always was)
            if (!options.tab_bar_leading || room.leading_edge > 0.0f)
            {
                _dock_bar_edge(builder, room.leading_edge, source);
            }
            // An app's controls give way whole, a side at a time - the trailing first, the last
            // declared among equals - and the gap between them and the tabs is their box's own
            // padding, so it goes with them and a bar whose controls gave way gives its tab every
            // point they held. What stays is the edge: inset + offset where a bar declared without
            // controls has the larger of the two, which differs only at a corner with the system's
            // buttons.
            if (options.tab_bar_leading)
            {
                begin_box(builder,
                          {.id = "leading",
                           .height = grow(),
                           .padding = {.right = points(room.leading_gap)},
                           .direction = direction_t::row,
                           .align_y = alignment_t::center,
                           .priority = DOCK_FOLD_CONTROLS,
                           .source = source},
                          source);
                options.tab_bar_leading(options.user_data, builder, bar_info);
                end_box(builder);
            }

            // The tabs. A panel that stopped being submitted keeps its place in the tree and
            // only its tab goes: the record is stamped by begin_panel with the dock's own frame
            // counter, and a tab is drawn a frame after its panel was begun - the one late rule
            // the dock keeps, because the bar is declared before any panel this frame is.
            begin_box(builder,
                      {.id = DOCK_TABS_NAME,
                       .width = grow(),
                       .height = grow(),
                       .direction = direction_t::row,
                       .gap = points(options.tab_gap),
                       .align_y = alignment_t::end,
                       .collapse_with_parent = true,
                       .collapse = true,
                       .source = source},
                      source);
            bool selected_live = false;
            uint32_t live = 0;
            for (uint32_t panel_index = 0; panel_index < dock->panels.length; panel_index++)
            {
                const dock_panel_t &record = dock->panels.data[panel_index];
                if (!_dock_tab_drawn(*dock, record, node_index))
                {
                    continue;
                }
                selected_live = selected_live || record.id == node.selected;
                live++;
            }
            // **A selection the app hides is kept**: the leaf shows its first drawn tab
            // meanwhile (_dock_leaf_showing), with nothing written and the layout unchanged.
            int32_t selected_index = node.selected ? _dock_panel_index(*dock, node.selected) : -1;
            bool selected_hidden = selected_index >= 0 && _dock_panel_hidden(*dock, dock->panels.data[selected_index]);
            if (!selected_live && !selected_hidden && live > 0)
            {
                // The selected panel stopped being submitted: the first live tab takes over
                // rather than the region going blank.
                for (uint32_t panel_index = 0; panel_index < dock->panels.length; panel_index++)
                {
                    const dock_panel_t &record = dock->panels.data[panel_index];
                    if (_dock_tab_drawn(*dock, record, node_index))
                    {
                        node.selected = record.id;
                        dock->_changed = true;
                        break;
                    }
                }
            }
            uint64_t showing = _dock_leaf_showing(*dock, node_index);
            bool previous_unselected = false;
            bool first = true;
            for (uint32_t panel_index = 0; panel_index < dock->panels.length; panel_index++)
            {
                const dock_panel_t &record = dock->panels.data[panel_index];
                if (!_dock_tab_drawn(*dock, record, node_index))
                {
                    continue;
                }
                bool unselected = record.id != showing;
                bool rule = options.tab_gap <= 0.0f && tabs.slant <= 0.0f && !first && unselected && previous_unselected;
                _dock_tab(builder, dock, panel_index, node_index, geometry, tabs, options, rule, holds_keyboard, event, close_request, source);
                previous_unselected = unselected;
                first = false;
            }
            if (dock->drag_panel != 0)
            {
                // "Past the last tab", which is where a drop with no tab under it inserts. It
                // exists only while a drag runs, so the bar's empty space goes on dragging the
                // window every other frame.
                item(builder, {.id = DOCK_TAIL_NAME, .width = grow(), .height = grow(), .never_collapse = true, .source = source},
                     {.no_blur = true, .no_focus_ring = true, .role = role_t::none}, source);
            }
            if (overflowed)
            {
                uint32_t dots = 0;
                icon_index(builtin_icons(), "dots-vertical", &dots);
                begin_box(builder, {.never_collapse = true, .height = grow(), .align_y = alignment_t::center, .source = source}, source);
                item_t more = item(builder,
                                   {.id = "more",
                                    .width = fixed(tabs.height),
                                    .height = fixed(tabs.height),
                                    .align_x = alignment_t::center,
                                    .align_y = alignment_t::center,
                                    .source = source},
                                   {.no_blur = true, .no_focus_ring = true, .cursor = application::cursor_t::pointer, .role = role_t::button, .label = "More tabs"}, source);
                render_buffer_t buffer = element_render(builder, more.element);
                float32_t centre = tabs.height * 0.5f;
                float32_t mark = geometry.glyph * 0.3f;
                vector2_t arms[3] = {{centre - mark, centre - mark * 0.5f}, {centre, centre + mark * 0.5f}, {centre + mark, centre - mark * 0.5f}};
                add_stroke(buffer, arms, 3, {.paint = solid(tokens.text_muted), .width = pixels(1.5f), .join = shapes::join_t::round, .cap = shapes::cap_t::round});
                if (more.activated)
                {
                    open(builder, id(builder, DOCK_OVERFLOW_NAME), {.kind = layer_kind_t::menu, .anchor_id = more.id, .placement = {.gap = POPUP_GAP}});
                }
                if (begin_popup(builder, DOCK_OVERFLOW_NAME, popup_kind_t::menu, source))
                {
                    for (uint32_t panel_index = 0; panel_index < dock->panels.length; panel_index++)
                    {
                        const dock_panel_t &record = dock->panels.data[panel_index];
                        if (!_dock_tab_drawn(*dock, record, node_index))
                        {
                            continue;
                        }
                        if (!element_result(builder, child_id(tabs_id, DOCK_TAB_NAME, record.id)).hidden)
                        {
                            continue; // it is on the bar
                        }
                        if (menu_item(builder, record.label, record.detail[0] != 0 ? record.detail : nullptr, record.id == showing, source)) // the second text in the row's trailing muted slot
                        {
                            node.selected = record.id;
                            event->selected = record.id;
                            event->sprung = false;
                            dock->_changed = true;
                        }
                    }
                    end_popup(builder);
                }
                end_box(builder);
            }
            end_box(builder); // the tabs row
            if (options.tab_bar_trailing)
            {
                // Nothing pushes it: the tabs' row is the growing child, so what follows is
                // packed against the far edge by the solver and the tabs get exactly the room
                // it leaves. No group is measured and nothing is a frame late - which is what
                // the imgui version's stored trailing width was for. (A growing spacer here as
                // well would *share* the free room with the tabs rather than pushing them, and
                // the bar would fold half its tabs away with half the bar empty.)
                begin_box(builder,
                          {.id = "trailing",
                           .height = grow(),
                           .padding = {.left = points(room.trailing_gap)},
                           .direction = direction_t::row,
                           .align_y = alignment_t::center,
                           .priority = DOCK_FOLD_CONTROLS,
                           .source = source},
                          source);
                options.tab_bar_trailing(options.user_data, builder, bar_info);
                end_box(builder);
            }
            if (!options.tab_bar_trailing || room.trailing_edge > 0.0f)
            {
                _dock_bar_edge(builder, room.trailing_edge, source);
            }
            end_box(builder); // the bar
        }

        // One split's divider. Its drag is read here - the resolve ran at begin - and applied
        // to the ratio *before* the solve, so the regions follow the pointer on the frame it
        // moves; the item is then declared where this frame's arithmetic puts it. Absolute
        // travel over the extent the press began at, like every other drag in the library.
        static void _dock_divider_drag(builder_t builder, dock_t *dock, uint32_t node_index, const _dock_metrics_t &geometry, _dock_state_t *live)
        {
            dock_node_t &node = dock->nodes.data[node_index];
            if (node.axis == split_axis_t::none || node.first >= dock->nodes.length || node.second >= dock->nodes.length)
            {
                return;
            }
            if (_dock_node_hidden(*dock, node.first) || _dock_node_hidden(*dock, node.second))
            {
                return; // a half the app hid: no divider, and the ratio kept
            }
            bool columns = node.axis == split_axis_t::columns;
            float32_t total = columns ? node.maximum.x - node.minimum.x : node.maximum.y - node.minimum.y;
            float32_t available = total - geometry.divider;
            if (available < 1.0f)
            {
                return;
            }
            item_t sash = interaction(builder, child_id(dock->_frame.shell, DOCK_DIVIDER_NAME, node_index));
            if (sash.drag_started)
            {
                const dock_node_t &first_child = dock->nodes.data[node.first];
                live->anchor_node = node_index;
                live->anchor_extent = columns ? first_child.maximum.x - node.minimum.x : first_child.maximum.y - node.minimum.y;
            }
            if (sash.dragging && live->anchor_node == node_index)
            {
                float32_t device = maximum(scale(builder), 0.001f);
                float32_t moved = live->anchor_extent + (columns ? sash.drag_total.x : sash.drag_total.y) / device;
                if (available >= 2.0f * geometry.minimum_size)
                {
                    moved = clamp(moved, geometry.minimum_size, available - geometry.minimum_size);
                }
                float32_t ratio = clamp(moved / available, 0.0f, 1.0f);
                if (ratio != node.ratio)
                {
                    node.ratio = ratio;
                    dock->_changed = true;
                }
            }
        }

        static void _dock_divider(builder_t builder, dock_t *dock, uint32_t node_index, const _dock_metrics_t &geometry, source_t source)
        {
            const theme_t &tokens = theme(builder);
            const dock_node_t &node = dock->nodes.data[node_index];
            const dock_node_t &first_child = dock->nodes.data[node.first];
            const dock_node_t &second_child = dock->nodes.data[node.second];
            bool columns = node.axis == split_axis_t::columns;
            vector2_t origin = dock->_frame.origin;
            vector2_t zone_minimum = columns ? vector2_t{first_child.maximum.x, node.minimum.y} : vector2_t{node.minimum.x, first_child.maximum.y};
            vector2_t zone_maximum = columns ? vector2_t{second_child.minimum.x, node.maximum.y} : vector2_t{node.maximum.x, second_child.minimum.y};
            if (zone_maximum.x - zone_minimum.x < 1.0f || zone_maximum.y - zone_minimum.y < 1.0f)
            {
                return;
            }
            // The band is the item's box; it is grabbed over DIVIDER_GRAB_WIDTH across it, over the
            // bars and the panels either side (item_options_t::hit_outset) - three points was too
            // thin to take, and a press beside it landed on what was there.
            float32_t outset = maximum((DIVIDER_GRAB_WIDTH - geometry.divider) * 0.5f, 0.0f);
            item_t sash = item(builder,
                               {.id = DOCK_DIVIDER_NAME,
                                .key = node_index,
                                .width = fixed(zone_maximum.x - zone_minimum.x),
                                .height = fixed(zone_maximum.y - zone_minimum.y),
                                .position = position_t::absolute,
                                .offset = {zone_minimum.x - origin.x, zone_minimum.y - origin.y},
                                .style = {.fill = solid(tokens.divider)},
                                .source = source},
                               {.drag = true,
                                .no_blur = true,
                                .no_focus_ring = true,
                                .cursor = columns ? application::cursor_t::resize_ew : application::cursor_t::resize_ns,
                                .hit_outset = columns ? vector2_t{outset, 0.0f} : vector2_t{0.0f, outset},
                                .role = role_t::separator,
                                .label = "split"},
                               source);
            // **A split into rows is edged where its band meets the pane above**: the
            // divider and a lower bar's strip are one band of `background_recessed`, whose only edge
            // against the content above it is a fill difference - a few values on a light preset -
            // and `chrome_border` is the token for that edge. At the divider's top and not the bar's,
            // which would stand the divider below the pane as a second rule inside the band; with it
            // a lower bar is edged as the top one is, this above and its bottom rule below. Not a
            // split into columns: its divider is a line between two panes and reads as one, and a
            // rule along a side would make it heavy. Under the tint the pointer brings.
            if (!columns)
            {
                _dock_chrome_rule(builder, sash.element, 0.0f, zone_maximum.x - zone_minimum.x);
            }
            if (sash.hovered || sash.dragging)
            {
                color_t tint = tokens.accent;
                tint.a *= sash.dragging ? 1.0f : DOCK_DIVIDER_HOVER_ALPHA;
                add_rect(element_render(builder, sash.element), {0.0f, 0.0f, zone_maximum.x - zone_minimum.x, zone_maximum.y - zone_minimum.y}, {.fill = solid(tint)});
            }
        }

        // A point inside one leaf's rectangle, its bar included: an insertion in the bar, or the
        // leaf's centre or one of its edges.
        static _dock_target_t _dock_leaf_target(const dock_t &dock, uint32_t node_index, vector2_t point, const _dock_metrics_t &geometry)
        {
            _dock_target_t target = {};
            target.before_panel = -1;
            target.node = node_index;
            const dock_node_t &node = dock.nodes.data[node_index];
            if (point.y < node.content_minimum.y)
            {
                target.zone = dock_zone_t::tab;
                // The tabs' own strip, not the whole bar: a shorter tab_height leaves the top
                // of the bar clear, and an indicator drawn down through that would cross
                // whatever the app put there. This bar's tabs, which below another may be
                // another height than the top bar's.
                float32_t tab_height = _dock_bar_tabs(geometry, dock, node_index).height;
                target.preview = {node.minimum.x, node.content_minimum.y - tab_height, node.maximum.x - node.minimum.x, tab_height};
                return target;
            }
            float32_t width = node.content_maximum.x - node.content_minimum.x;
            float32_t height = node.content_maximum.y - node.content_minimum.y;
            float32_t to_left = point.x - node.content_minimum.x;
            float32_t to_right = node.content_maximum.x - point.x;
            float32_t to_top = point.y - node.content_minimum.y;
            float32_t to_bottom = node.content_maximum.y - point.y;
            vector2_t centre = {node.content_minimum.x + width * 0.5f, node.content_minimum.y + height * 0.5f};
            if (to_left < width * DOCK_EDGE_FRACTION && to_left <= to_top && to_left <= to_bottom)
            {
                target.zone = dock_zone_t::left;
                target.preview = {node.content_minimum.x, node.content_minimum.y, width * 0.5f, height};
            }
            else if (to_right < width * DOCK_EDGE_FRACTION && to_right <= to_top && to_right <= to_bottom)
            {
                target.zone = dock_zone_t::right;
                target.preview = {centre.x, node.content_minimum.y, width * 0.5f, height};
            }
            else if (to_top < height * DOCK_EDGE_FRACTION)
            {
                target.zone = dock_zone_t::top;
                target.preview = {node.content_minimum.x, node.content_minimum.y, width, height * 0.5f};
            }
            else if (to_bottom < height * DOCK_EDGE_FRACTION)
            {
                target.zone = dock_zone_t::bottom;
                target.preview = {node.content_minimum.x, centre.y, width, height * 0.5f};
            }
            else
            {
                target.zone = dock_zone_t::centre;
                target.preview = {node.content_minimum.x, node.content_minimum.y, width, height};
            }
            return target;
        }

        // The zone at this point, whatever is dragged: an insertion in a bar, a leaf's centre or one
        // of its edges, or - within a band of the dockspace's own edge - a split of the root.
        // Pure geometry over the rectangles the solve wrote, which is what lets the drop be
        // applied on the frame the release resolves rather than remembered from the frame
        // before it. **Every point of the dockspace is in a zone**: a point
        // between two leaves - a divider's gap - is the nearer leaf's, its zone worked out as if
        // it were inside that leaf's nearest edge, so the preview always says where and a drop
        // the shell took always lands; and an empty dockspace is one zone, its own centre.
        static _dock_target_t _dock_zone_at(const dock_t &dock, vector2_t point, const _dock_metrics_t &geometry, rectangle_t space, uint32_t root)
        {
            _dock_target_t target = {};
            target.before_panel = -1;
            if (point.x < space.x || point.x >= space.x + space.width || point.y < space.y || point.y >= space.y + space.height || root >= dock.nodes.length)
            {
                return target;
            }
            if (dock.nodes.data[root].axis == split_axis_t::none && _dock_leaf_tabs(dock, root) == 0)
            {
                target.zone = dock_zone_t::centre;
                target.root = true;
                target.node = root;
                target.preview = space;
                return target;
            }
            if (_dock_node_hidden(dock, root))
            {
                // **A space the app hid whole** is one zone too, as an empty one is: the
                // centre of its first leaf, which the panel let go there shows again
                target.zone = dock_zone_t::centre;
                target.node = _dock_first_leaf(dock, root);
                target.preview = space;
                return target;
            }
            // **A point in a bar is an insertion in that bar**,
            // at any height and near any edge: the bars are asked before the root's band. Asked
            // after it, the upper part of every top bar and a bar's end beside the dockspace's
            // edge split the whole dockspace under a tab aimed at a place between two tabs. The
            // insertion goes before the tab the pointer is on the leading half of, and at the end
            // when it is past them all.
            for (uint32_t node_index = 0; node_index < dock.nodes.length; node_index++)
            {
                const dock_node_t &node = dock.nodes.data[node_index];
                if (node.axis == split_axis_t::none && _dock_root_of(dock, node_index) == root && point.x >= node.minimum.x && point.x < node.maximum.x &&
                    point.y >= node.minimum.y && point.y < node.content_minimum.y)
                {
                    return _dock_leaf_target(dock, node_index, point, geometry);
                }
            }
            // **The root's band is asked of what is not a bar**: the dockspace's outer
            // DOCK_ROOT_BAND on the left, the right and the bottom, and at the top the band of that
            // depth **under the bars along the top edge** - which is where a split of the whole
            // dockspace at the top is reached, just under its tabs.
            float32_t middle_x = space.x + space.width * 0.5f;
            float32_t middle_y = space.y + space.height * 0.5f;
            float32_t top = space.y + geometry.bar_height;
            bool left = point.x < space.x + DOCK_ROOT_BAND;
            bool right = point.x >= space.x + space.width - DOCK_ROOT_BAND;
            bool upper = point.y >= top && point.y < top + DOCK_ROOT_BAND;
            bool lower = point.y >= space.y + space.height - DOCK_ROOT_BAND;
            if (left || right || upper || lower)
            {
                bool horizontal = left || right;
                bool leading = horizontal ? left : upper;
                target.node = root;
                target.root = true;
                target.zone = horizontal ? (leading ? dock_zone_t::left : dock_zone_t::right) : (leading ? dock_zone_t::top : dock_zone_t::bottom);
                target.preview = {horizontal ? (leading ? space.x : middle_x) : space.x,
                                  horizontal ? space.y : (leading ? space.y : middle_y),
                                  horizontal ? space.width * 0.5f : space.width,
                                  horizontal ? space.height : space.height * 0.5f};
                return target;
            }
            // In a leaf, or between leaves: the nearest leaf, the point taken to the nearest place
            // inside it - itself, where it is inside one. A leaf with no room is no place.
            uint32_t nearest = UINT32_MAX;
            float32_t nearest_distance = 0.0f;
            for (uint32_t node_index = 0; node_index < dock.nodes.length; node_index++)
            {
                const dock_node_t &node = dock.nodes.data[node_index];
                if (node.axis != split_axis_t::none || node.maximum.x <= node.minimum.x || node.maximum.y <= node.minimum.y || _dock_root_of(dock, node_index) != root)
                {
                    continue;
                }
                float32_t away_x = maximum(maximum(node.minimum.x - point.x, point.x - node.maximum.x), 0.0f);
                float32_t away_y = maximum(maximum(node.minimum.y - point.y, point.y - node.maximum.y), 0.0f);
                float32_t distance = away_x * away_x + away_y * away_y;
                if (nearest == UINT32_MAX || distance < nearest_distance)
                {
                    nearest = node_index;
                    nearest_distance = distance;
                }
            }
            if (nearest == UINT32_MAX)
            {
                return target;
            }
            const dock_node_t &leaf = dock.nodes.data[nearest];
            constexpr float32_t INSIDE = 0.01f; // points: a rectangle's far edge is not in it, so the nearest place is this far short of it
            vector2_t inside = {clamp(point.x, leaf.minimum.x, leaf.maximum.x - INSIDE), clamp(point.y, leaf.minimum.y, leaf.maximum.y - INSIDE)};
            return _dock_leaf_target(dock, nearest, inside, geometry);
        }

        // **Its own pane**: the leaf that holds the place of the panel dragged -
        // the leaf it is docked in, or while it is torn out the leaf of its held place. UINT32_MAX
        // for none: an app's drag and another dock's tab name no panel here.
        static uint32_t _dock_own_pane(const dock_t &dock, uint64_t panel)
        {
            if (panel == 0)
            {
                return UINT32_MAX;
            }
            int32_t ghost = _dock_panel_index(dock, DOCK_GHOST);
            if (ghost >= 0 && dock.panels.data[ghost]._held == panel && dock.panels.data[ghost].docked)
            {
                return dock.panels.data[ghost].node;
            }
            int32_t record = _dock_panel_index(dock, panel);
            return record >= 0 && dock.panels.data[record].docked ? dock.panels.data[record].node : UINT32_MAX;
        }

        // Where a drop of `panel`'s tab at this point would land (0 for an app's drag or another
        // dock's tab): the zone at the point, but **over its own pane it stays**
        // - the zone `centre`, the node that pane, the preview its content whole -
        // wherever it, or its held place, is the only tab the pane's bar draws: its sides, its
        // centre, its bar, a divider's gap nearest it, and the dockspace's outer bands where that
        // pane is the whole dockspace. With other tabs its sides split and its bar reorders, and its
        // centre stays. The outer bands of a dockspace of several panes stay a move: their result is
        // another layout, a split of the root at a half. One answer for the preview and the drop,
        // which put a torn tab back exactly where it stays.
        static _dock_target_t _dock_target(const dock_t &dock, vector2_t point, const _dock_metrics_t &geometry, rectangle_t space, uint32_t root, uint64_t panel)
        {
            _dock_target_t target = _dock_zone_at(dock, point, geometry, space, root);
            uint32_t own = _dock_own_pane(dock, panel);
            if (target.zone == dock_zone_t::none || own >= dock.nodes.length || _dock_root_of(dock, own) != root)
            {
                return target;
            }
            uint32_t drawn = 0;
            for (uint32_t index = 0; index < dock.panels.length; index++)
            {
                drawn += _dock_tab_drawn(dock, dock.panels.data[index], own) ? 1 : 0;
            }
            bool alone = drawn == 1;
            bool in_own = !target.root && target.node == own;
            bool whole = target.root && target.node == own; // the dockspace's own band, where its root is that pane
            if ((alone && (in_own || whole)) || (in_own && target.zone == dock_zone_t::centre))
            {
                const dock_node_t &node = dock.nodes.data[own];
                target = {};
                target.zone = dock_zone_t::centre;
                target.node = own;
                target.before_panel = -1;
                target.preview = {node.content_minimum.x, node.content_minimum.y, node.content_maximum.x - node.content_minimum.x, node.content_maximum.y - node.content_minimum.y};
                target.stays = true;
            }
            return target;
        }

        // Where in a bar's run of tabs the pointer is inserting, from the rectangles the solve
        // gave them last frame: the leading half of a tab means "before this one", and past
        // them all means the end. Both halves of the answer come back together - the index the
        // drop applies at and the x the indicator is drawn at - because they are the same
        // decision, and an indicator that disagreed with the drop would be a lie.
        struct _dock_insertion_t
        {
            int32_t before_panel; // the dock->panels index to insert before; -1 = last
            float32_t x;          // window points: the boundary between the two tabs
            bool found;           // false when the bar has no tab laid out to measure against
        };

        static _dock_insertion_t _dock_tab_insertion(builder_t builder, const dock_t &dock, uint32_t node_index, vector2_t point)
        {
            _dock_insertion_t insertion = {};
            insertion.before_panel = -1;
            uint64_t tabs_id = child_id(child_id(dock._frame.shell, DOCK_BAR_NAME, node_index), DOCK_TABS_NAME);
            float32_t after_last = 0.0f;
            for (uint32_t panel_index = 0; panel_index < dock.panels.length; panel_index++)
            {
                const dock_panel_t &record = dock.panels.data[panel_index];
                if (!record.docked || record.node != node_index)
                {
                    continue;
                }
                element_result_t solved = element_result(builder, child_id(tabs_id, DOCK_TAB_NAME, record.id));
                if (!solved.present || solved.hidden || solved.rectangle.width <= 0.0f)
                {
                    continue;
                }
                float32_t leading = solved.rectangle.x / solved.scale; // last frame's pixels, by the scale they were solved at
                float32_t trailing = (solved.rectangle.x + solved.rectangle.width) / solved.scale;
                after_last = trailing;
                insertion.found = true;
                if (point.x < (leading + trailing) * 0.5f)
                {
                    insertion.before_panel = (int32_t)panel_index;
                    insertion.x = leading;
                    return insertion;
                }
            }
            insertion.x = after_last;
            return insertion;
        }

        // A tab let go at a target: the one move, and - where it moved - the panel selected, the
        // drag being the person's word that this is what they want to see.
        static void _dock_apply_drop(dock_t *dock, uint64_t source, const _dock_target_t &target, dock_event_t *event)
        {
            if (!_dock_move(dock, source, target))
            {
                return;
            }
            select_panel(dock, source);
            event->selected = source;
            event->sprung = false;
        }

        // ---- a tab torn out ------------------------------------------------------
        //
        // A tab of a dock that floats, dragged over no dockspace of the dock in any window of the
        // group - past the slack - goes into a floating space of its own at once: its window, made
        // by the app hidden and not focusable, is shown once its dockspace has laid the panel out
        // and moved with the pointer, its tab under the point it was grabbed by; over a dockspace it
        // is hidden and the core's image and the preview are what is seen. **Its old place is held**
        // by a ghost record in its slot - the tab faded where it was, its leaf showing a
        // placeholder where it was the tab in front - so nothing of the tree moves while the drag is
        // in flight: let go, the held place goes and the panel is where it was let go; cancelled, the
        // held place becomes the panel again, exactly. The last panel of a floating space holds no
        // place: its window is what the drag moves, made wholly transparent over a dockspace and
        // never hidden (hiding takes its key, which ends the drag). Followed by the dockspace of the
        // window the drag began in, which shows it from its first frame to the one that shows its end.

        // **The held place given up**: the ghost out of its leaf - its leaf closing where it was the
        // only tab, as a close does - and out of the list, its id the next tear's.
        static void _dock_ghost_free(dock_t *dock)
        {
            int32_t ghost = _dock_panel_index(*dock, DOCK_GHOST);
            if (ghost < 0)
            {
                return;
            }
            if (dock->panels.data[ghost].docked)
            {
                _dock_detach(dock, DOCK_GHOST, nullptr);
            }
            ghost = _dock_panel_index(*dock, DOCK_GHOST);
            if (ghost >= 0)
            {
                list_remove_ordered(&dock->panels, (uint32_t)ghost);
            }
            dock->_changed = true;
        }

        // **A cancel: the held place becomes the panel again, exactly** - the panel out of the space
        // it was torn into, which goes with it, and into the ghost's own slot of the list (a leaf's
        // tab order being the list's), its leaf and that leaf's selection - the ghost gone.
        static void _dock_tear_cancel(dock_t *dock, uint64_t panel)
        {
            int32_t record = _dock_panel_index(*dock, panel);
            if (record >= 0 && dock->panels.data[record].docked)
            {
                _dock_detach(dock, panel, nullptr); // the space it was torn into goes with its only panel
            }
            int32_t ghost = _dock_panel_index(*dock, DOCK_GHOST);
            record = _dock_panel_index(*dock, panel);
            if (ghost < 0 || record < 0 || !dock->panels.data[ghost].docked)
            {
                _dock_ghost_free(dock);
                return;
            }
            dock_panel_t back = dock->panels.data[record];
            uint32_t leaf = dock->panels.data[ghost].node; // tracked through every slot move since
            back.docked = true;
            back.node = leaf;
            list_remove_ordered(&dock->panels, (uint32_t)record);
            ghost = _dock_panel_index(*dock, DOCK_GHOST); // shifted down where the panel stood before it
            dock->panels.data[ghost] = back;
            if (dock->nodes.data[leaf].selected == DOCK_GHOST)
            {
                dock->nodes.data[leaf].selected = panel;
            }
            dock->_changed = true;
            dock->_spaces_changed = true;
        }

        // **The tab torn out**: the ghost into the panel's slot - its place among the leaf's tabs and
        // the leaf's selection, so the leaf stands as it was - and the panel into a floating space
        // of its own at `rectangle`, its window wanted there. The new space's id; 0 = none.
        static uint64_t _dock_tear(dock_t *dock, uint64_t panel, rectangle_t rectangle)
        {
            int32_t record = _dock_panel_index(*dock, panel);
            if (record < 0 || !dock->panels.data[record].docked || _dock_panel_index(*dock, DOCK_GHOST) >= 0)
            {
                return 0;
            }
            uint32_t leaf = dock->panels.data[record].node;
            _dock_attach(dock, DOCK_GHOST, leaf, record); // in the panel's slot, the panel one after it
            int32_t ghost = _dock_panel_index(*dock, DOCK_GHOST);
            record = _dock_panel_index(*dock, panel);
            dock_panel_t *held = &dock->panels.data[ghost];
            const dock_panel_t &source = dock->panels.data[record];
            memcpy(held->label, source.label, sizeof(held->label));
            memcpy(held->detail, source.detail, sizeof(held->detail)); // its tab drawn as the panel's was
            held->figures = source.figures;
            held->icon = source.icon;
            held->no_close = true;
            held->tab_text_color = source.tab_text_color;
            held->tab_face = source.tab_face;
            held->_frame = dock->_frame_index;
            held->_held = panel;
            if (dock->nodes.data[leaf].selected == panel)
            {
                dock->nodes.data[leaf].selected = DOCK_GHOST;
            }
            _dock_target_t target = {};
            target.zone = dock_zone_t::floating;
            target.rectangle = rectangle;
            if (!_dock_move(dock, panel, target))
            {
                _dock_tear_cancel(dock, panel);
                return 0;
            }
            return dock->spaces.data[dock->spaces.length - 1].id;
        }

        // **Over a dockspace of this dock, past the slack**: the record of the space shown in the
        // window the drag is over, written by that window's own dockspace - no, where the drag is
        // over no window of the group (the desktop, another application's window, a window the drag
        // moves) or over one that shows no space of this dock; and **not yet known** where that
        // window's last frame had not the drag in it, the frames of a group running one at a time -
        // a drag carried straight into another window's dockspace is not over nothing in the frame
        // the window it began in runs before that window has seen it.
        enum class _dock_over_t : uint32_t
        {
            nothing = 0,
            dockspace,
            unknown,
        };
        static _dock_over_t _dock_drag_over(const dock_t &dock, uint64_t drag, application::window_t window)
        {
            if (!handle_is_valid(window.handle))
            {
                return _dock_over_t::nothing;
            }
            for (uint32_t index = 0; index < dock.spaces.length; index++)
            {
                const dock_space_t &space = dock.spaces.data[index];
                if (handle_equals(space.window.handle, window.handle))
                {
                    if (space._drag != drag || !space._drag_inside)
                    {
                        return _dock_over_t::unknown;
                    }
                    return space._drag_over ? _dock_over_t::dockspace : _dock_over_t::nothing;
                }
            }
            return _dock_over_t::nothing;
        }

        // The rectangle a tab torn out of `leaf` has: the leaf's size and what stands round a
        // floating window's dockspace (none measured, none added), kept inside the usable bounds of
        // the display under the pointer, placed so that the tab's grab point is under it - by the
        // chrome until its window has laid the tab out, when the tab's own place corrects it.
        static rectangle_t _dock_tear_rectangle(const dock_t &dock, uint32_t leaf, vector2_t desktop, vector2_t grab)
        {
            const dock_node_t &node = dock.nodes.data[leaf];
            vector2_t leading = dock._chrome_measured ? dock._chrome_leading : vector2_t{};
            vector2_t trailing = dock._chrome_measured ? dock._chrome_trailing : vector2_t{};
            rectangle_t rectangle = {desktop.x - grab.x - leading.x, desktop.y - grab.y - leading.y, node.maximum.x - node.minimum.x + leading.x + trailing.x,
                                     node.maximum.y - node.minimum.y + leading.y + trailing.y};
            uint32_t count = application::display_count();
            for (uint32_t index = 0; index < count; index++)
            {
                application::display_t display = application::display(index);
                rectangle_t on = display.bounds;
                if (desktop.x >= on.x && desktop.y >= on.y && desktop.x < on.x + on.width && desktop.y < on.y + on.height)
                {
                    rectangle.width = minimum(rectangle.width, display.usable_bounds.width);
                    rectangle.height = minimum(rectangle.height, display.usable_bounds.height);
                    break;
                }
            }
            return rectangle;
        }

        // **Past every window of the share group** (`dock_tear_out_t::window_edge`): out
        // at a window's edge, back in only DOCK_TEAR_SLACK points inside it, so the image and the window
        // do not trade places while the pointer runs along an edge. A window of the group is the place's
        // `window` - asked below the window the drag moves, so never that one, and none over the desktop
        // or another application's window. The slack is asked of that window's own rectangle in desktop
        // points (`window_position`, `window_size`): a window the place names does not move under the
        // drag - the one that moves is never named - so its origin is the one the place's desktop point
        // was made against.
        static bool _dock_past_windows(const drag_place_t &place, bool was_outside)
        {
            if (!handle_is_valid(place.window.handle))
            {
                return true;
            }
            if (!was_outside)
            {
                return false; // inside, and over a window of the group still
            }
            int32_t x = 0;
            int32_t y = 0;
            int32_t width = 0;
            int32_t height = 0;
            application::window_position(place.window, &x, &y);
            application::window_size(place.window, &width, &height);
            bool deep = place.desktop.x >= (float32_t)x + DOCK_TEAR_SLACK && place.desktop.y >= (float32_t)y + DOCK_TEAR_SLACK &&
                        place.desktop.x < (float32_t)(x + width) - DOCK_TEAR_SLACK && place.desktop.y < (float32_t)(y + height) - DOCK_TEAR_SLACK;
            return !deep;
        }

        // **The drag followed** by the dockspace of the window it began in, each frame it is in flight.
        static void _dock_tear_follow(builder_t builder, dock_t *dock, const drag_payload_t &payload, uint64_t panel, uint64_t shell)
        {
            int32_t record = _dock_panel_index(*dock, panel);
            if (record < 0)
            {
                return;
            }
            drag_place_t place = drag_place(builder);
            application::window_t holder = ui::window(context(builder));
            if (dock->_tear.drag != payload.serial)
            {
                // the drag's first frame here: where the pointer took the tab, and whether it is the
                // last panel of a floating space, whose window is what moves
                dock->_tear = {};
                dock->_tear.drag = payload.serial;
                dock->_tear.panel = panel;
                const dock_panel_t &taken = dock->panels.data[record];
                element_result_t tab = taken.docked ? element_result(builder, _dock_tab_id(shell, taken.node, panel)) : element_result_t{};
                // In the tab's own points, which a torn-out tab is laid out in again: the pointer's
                // pixels and the tab's by the scale the tab was solved at.
                float32_t now = scale(builder);
                dock->_tear.grab = tab.present ? vector2_t{(place.point.x * now - tab.rectangle.x) / tab.scale, (place.point.y * now - tab.rectangle.y) / tab.scale} : vector2_t{};
                uint32_t root = taken.docked ? _dock_root_of(*dock, taken.node) : 0;
                int32_t space = root != 0 ? _dock_space_of_root(*dock, root) : -1;
                uint32_t panels_there = 0;
                for (uint32_t index = 0; index < dock->panels.length && space > 0; index++)
                {
                    const dock_panel_t &listed = dock->panels.data[index];
                    panels_there += listed.docked && !listed._held && _dock_root_of(*dock, listed.node) == root ? 1 : 0;
                }
                if (space > 0 && panels_there == 1 && handle_equals(dock->spaces.data[space].window.handle, holder.handle))
                {
                    dock->_tear.last = true;
                    dock->_tear.space = dock->spaces.data[space].id;
                    dock->_tear.shown = true;
                    dock->_tear.was = dock->spaces.data[space].rectangle;
                    dock->_tear.window_grab = {place.desktop.x - dock->_tear.was.x, place.desktop.y - dock->_tear.was.y};
                }
            }
            if (!dock->floating || dock->panels.data[record].no_float)
            {
                return; // it never leaves its window: rearranged inside it, and past its edge it goes back
            }
            _dock_over_t answer = _dock_drag_over(*dock, payload.serial, place.window);
            if (answer == _dock_over_t::unknown)
            {
                answer = dock->_tear.shown ? _dock_over_t::nothing : _dock_over_t::dockspace; // as it stood - shown (or, carried, opaque) is over nothing: nothing changes on an answer not yet given
                if (!dock->_tear.space)
                {
                    return; // and nothing is torn on one
                }
            }
            bool over = answer == _dock_over_t::dockspace;
            int32_t space = dock->_tear.space ? _dock_space_index(*dock, dock->_tear.space) : -1;
            if (dock->_tear.last)
            {
                // **The last tab moves its own window**: with the pointer, wholly transparent over a
                // dockspace - the image and the preview the picture there - and never hidden
                if (space < 0)
                {
                    return;
                }
                dock_space_t *moving = &dock->spaces.data[space];
                if (place.located)
                {
                    int32_t x = _dock_whole(floorf(place.desktop.x - dock->_tear.window_grab.x + 0.5f));
                    int32_t y = _dock_whole(floorf(place.desktop.y - dock->_tear.window_grab.y + 0.5f));
                    if ((float32_t)x != moving->rectangle.x || (float32_t)y != moving->rectangle.y)
                    {
                        application::set_position(holder, x, y);
                        moving->rectangle.x = (float32_t)x;
                        moving->rectangle.y = (float32_t)y;
                    }
                }
                if (over == dock->_tear.shown)
                {
                    application::set_opacity(holder, over ? 0.0f : 1.0f);
                    dock->_tear.shown = !over;
                }
                set_drag_window(builder, holder, !over);
                return;
            }
            // under `window_edge`, whether it is past every window of the group -
            // kept where nothing is said this frame, and kept for the drag's end, which has no place
            bool at_window = dock->tear_out == dock_tear_out_t::window_edge;
            if (at_window && place.located)
            {
                dock->_tear.outside = _dock_past_windows(place, dock->_tear.outside);
            }
            if (!dock->_tear.space)
            {
                const dock_panel_t &taken = dock->panels.data[record];
                if (over || !place.located || !taken.docked || (at_window && !dock->_tear.outside))
                {
                    return; // over a dockspace - its own included - or nowhere said yet, or under `window_edge` inside a window of the group: nothing torn, the core's image
                }
                rectangle_t rectangle = _dock_tear_rectangle(*dock, taken.node, place.desktop, dock->_tear.grab);
                dock->_tear.space = _dock_tear(dock, panel, rectangle);
                space = dock->_tear.space ? _dock_space_index(*dock, dock->_tear.space) : -1;
            }
            if (space < 0)
            {
                return;
            }
            // **Torn out**: its window moved with the pointer, its tab under the grab point, shown over
            // nothing once laid out and hidden over a dockspace - and the core's image wherever the
            // window is not shown, so no frame has neither
            dock_space_t *torn = &dock->spaces.data[space];
            application::window_t window = torn->window;
            if (place.located && torn->_laid)
            {
                int32_t x = _dock_whole(floorf(place.desktop.x - torn->_tab.x - dock->_tear.grab.x + 0.5f));
                int32_t y = _dock_whole(floorf(place.desktop.y - torn->_tab.y - dock->_tear.grab.y + 0.5f));
                if ((float32_t)x != torn->rectangle.x || (float32_t)y != torn->rectangle.y)
                {
                    torn->rectangle.x = (float32_t)x;
                    torn->rectangle.y = (float32_t)y;
                    if (handle_is_valid(window.handle))
                    {
                        application::set_position(window, x, y);
                    }
                }
            }
            bool visible = !over && (!at_window || dock->_tear.outside) && torn->_laid && handle_is_valid(window.handle); // under `window_edge`, back inside a window of the group past the slack: hidden, the image the picture
            if (visible != dock->_tear.shown && handle_is_valid(window.handle))
            {
                if (visible)
                {
                    application::show(window);
                }
                else
                {
                    application::hide(window);
                }
                dock->_tear.shown = visible;
            }
            set_drag_window(builder, window, visible);
        }

        // **The placeholder**: where the held place is its leaf's open tab and the panel
        // has been laid out in its own window, the leaf shows the panel's icon and name centred in
        // the muted text color inside a dashed outline in `border`, inset by the window padding -
        // **never the accent**, which is the drop preview's. A box and no item: nothing lands on it
        // but what the dockspace's own zones take. Until the panel is laid out in its own window it
        // is still live here, and there is nothing to stand in for.
        static void _dock_held_place(builder_t builder, const dock_t &dock, uint32_t node_index, source_t source)
        {
            int32_t ghost = _dock_panel_index(dock, DOCK_GHOST);
            int32_t torn = dock._tear.space && !dock._tear.last ? _dock_space_index(dock, dock._tear.space) : -1;
            if (ghost < 0 || torn < 0 || !dock.spaces.data[torn]._laid)
            {
                return;
            }
            const dock_node_t &node = dock.nodes.data[node_index];
            const dock_panel_t &held = dock.panels.data[ghost];
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            float32_t width = node.content_maximum.x - node.content_minimum.x;
            float32_t height = node.content_maximum.y - node.content_minimum.y;
            float32_t inner_width = width - metrics.padding_x * 2.0f;
            float32_t inner_height = height - metrics.spacing_y * 2.0f;
            if (inner_width < 1.0f || inner_height < 1.0f)
            {
                return;
            }
            box_t place = {};
            place.id = "held place";
            place.width = fixed(width);
            place.height = fixed(height);
            place.position = position_t::absolute;
            place.offset = {node.content_minimum.x - dock._frame.origin.x, node.content_minimum.y - dock._frame.origin.y};
            place.padding = edges(metrics.padding_x, metrics.spacing_y);
            place.source = source;
            begin_box(builder, place, source);
            element_t outline = begin_box(builder,
                                          {.width = fixed(inner_width),
                                           .height = fixed(inner_height),
                                           .direction = direction_t::row,
                                           .gap = points(metrics.spacing_x),
                                           .align_x = alignment_t::center,
                                           .align_y = alignment_t::center,
                                           .overflow = overflow_t::clip,
                                           .source = source},
                                          source);
            // a hairline inside the box's own edge, so the clip that keeps its words in keeps the whole of it
            float32_t inset = 0.5f / maximum(scale(builder), 0.001f);
            vector2_t edge[5] = {{inset, inset}, {inner_width - inset, inset}, {inner_width - inset, inner_height - inset}, {inset, inner_height - inset}, {inset, inset}};
            _stroke_dashed(element_render(builder, outline), edge, 5, {.width = pixels(1.0f), .paint = solid(tokens.border)}, DOCK_HELD_DASH, DOCK_HELD_GAP);
            if (held.figures && held.icon < held.figures->count)
            {
                icon(builder, *held.figures, held.icon, {.size = metrics.font_size, .paint = solid(tokens.text_muted), .source = source}, source);
            }
            text(builder, held.label, {.truncate = pyco::text::truncate_t::end, .style = {.text = solid(tokens.text_muted)}, .source = source}, source);
            end_box(builder);
            end_box(builder);
        }

        // **What became of it**, in the frame the window it began in shows its end: let go over
        // nothing, the torn window stays where it was let go, shown, focusable and raised, the panel
        // given the keyboard there; let go on a dockspace, the drop has placed the panel; either way
        // the held place goes. Cancelled - Escape, input lost - the held place becomes the panel again
        // and a carried window goes back where it stood.
        static void _dock_tear_end(builder_t builder, dock_t *dock, const drag_payload_t &payload)
        {
            _dock_tear_t tear = dock->_tear;
            dock->_tear = {};
            if (tear.last)
            {
                application::window_t holder = ui::window(context(builder));
                int32_t space = _dock_space_index(*dock, tear.space);
                if (!payload.released && space > 0)
                {
                    application::set_position(holder, _dock_whole(tear.was.x), _dock_whole(tear.was.y));
                    dock->spaces.data[space].rectangle = tear.was;
                }
                application::set_opacity(holder, 1.0f);
                return;
            }
            if (!tear.space)
            {
                return; // never torn out: nothing was held
            }
            if (!payload.released)
            {
                _dock_tear_cancel(dock, tear.panel);
                return;
            }
            // **Let go inside the application with nothing taking it** (`window_edge`):
            // put back exactly, by the cancel's road. Decided by where the release was, as the last frame
            // in flight left it - this frame says no place - and never by whether its window was shown,
            // which one not yet laid out is not over nothing either.
            if (payload.operation == 0 && dock->floating && dock->tear_out == dock_tear_out_t::window_edge && !tear.outside)
            {
                _dock_tear_cancel(dock, tear.panel);
                return;
            }
            _dock_ghost_free(dock);
            int32_t space = _dock_space_index(*dock, tear.space);
            if (payload.operation == 0 && space > 0)
            {
                application::window_t window = dock->spaces.data[space].window;
                if (handle_is_valid(window.handle))
                {
                    application::show(window);
                    application::set_focusable(window, true);
                    application::raise(window);
                }
                dock->_focus = tear.panel;
            }
        }

        dock_event_t dockspace(builder_t builder, const char *id_text, dock_t *dock, const dockspace_options_t &options, source_t source)
        {
            dock_event_t event = {};
            if (!id_text || !dock)
            {
                set_error("ui::dockspace: an id and a dock are required");
                return event;
            }
            if (dock->_frame.active)
            {
                // Recovered rather than refused: a dockspace left open by a missing
                // end_dockspace would otherwise be open for the rest of the program.
                set_error("ui::dockspace: a dockspace was left open");
                dock->_frame = {};
            }
            _dock_prepare(dock);
            _dock_metrics_t geometry = _dock_metrics(builder, options);
            uint64_t shell = ui::id(builder, id_text);
            state_kind_t kind = _dock_kind(builder);
            const _dock_state_t *stored = (const _dock_state_t *)state(builder, shell, kind);
            _dock_state_t live = stored ? *stored : _dock_state_t{};
            dock->_frame = {};
            dock->_frame.active = true;
            dock->_frame.shell = shell;
            dock->_frame_index++;
            // **What each panel's last begin_panel said of hiding, made this frame's**: the
            // bar, the solve and every begin_panel of the frame read one answer, whichever panel is
            // begun first - a frame late, as every option cached with the label is
            for (uint32_t panel_index = 0; panel_index < dock->panels.length; panel_index++)
            {
                dock->panels.data[panel_index].hidden = dock->panels.data[panel_index]._hidden_asked;
            }
            int32_t ghost_at = _dock_panel_index(*dock, DOCK_GHOST);
            if (ghost_at >= 0)
            {
                dock->panels.data[ghost_at]._frame = dock->_frame_index; // the held place is drawn every frame, and no app begins it
            }

            // **Floating turned off** with floating spaces standing: their panels
            // go as a layout's would, undocked to dock again at their next begin_panel, and each
            // space with its last.
            while (!dock->floating && dock->spaces.length > 1)
            {
                uint64_t leaving = _dock_panel_in_space(*dock, dock->spaces.data[1].root);
                if (leaving == 0)
                {
                    list_remove_ordered(&dock->spaces, 1); // (a floating space never stands empty)
                    dock->_spaces_changed = true;
                    continue;
                }
                _dock_detach(dock, leaving, nullptr);
            }
            // **The space this window shows**, and the shell its window declared,
            // which focused_panel asks by
            int32_t shown = _dock_space_shown(dock, builder);
            dock->_frame.shown = shown >= 0;
            dock->_frame.space = shown >= 0 ? dock->spaces.data[shown].id : 0;
            if (shown >= 0)
            {
                dock->spaces.data[shown]._shell = shell;
            }

            // The room the tree is laid out in, and where it sits: last frame's, since
            // declaration never reads this frame's solve. The very first frame has none, and
            // the tree simply solves to nothing until it does. In points by the scale it was solved
            // at, as everything below read of last frame is.
            element_result_t solved = element_result(builder, shell);
            float32_t device = solved.scale;
            rectangle_t space = {solved.rectangle.x / device, solved.rectangle.y / device, solved.rectangle.width / device, solved.rectangle.height / device};
            // **What this window's last frame laid out of its space**: its first
            // leaf's open tab, in this window's points, and whether that panel stood there too - what a
            // torn-out tab's window is placed by and shown after; and what stands round a floating
            // window's dockspace, which a tear sizes the next window by.
            if (shown >= 0)
            {
                dock_space_t *here = &dock->spaces.data[shown];
                uint32_t first = _dock_first_shown_leaf(*dock, here->root);
                uint64_t open = first < dock->nodes.length ? _dock_leaf_showing(*dock, first) : 0;
                element_result_t open_tab = open ? element_result(builder, _dock_tab_id(shell, first, open)) : element_result_t{};
                here->_tab = open_tab.present ? rectangle_t{open_tab.rectangle.x / open_tab.scale, open_tab.rectangle.y / open_tab.scale, open_tab.rectangle.width / open_tab.scale,
                                                            open_tab.rectangle.height / open_tab.scale}
                                              : rectangle_t{};
                here->_laid = open_tab.present && open != DOCK_GHOST && element_result(builder, dock_panel_id(*dock, open)).present;
                application::window_t standing = ui::window(context(builder));
                int32_t window_width = 0;
                int32_t window_height = 0;
                if (shown > 0 && handle_is_valid(standing.handle) && solved.present && space.width > 0.0f)
                {
                    application::window_size(standing, &window_width, &window_height);
                    dock->_chrome_leading = {space.x, space.y};
                    dock->_chrome_trailing = {maximum((float32_t)window_width - space.x - space.width, 0.0f), maximum((float32_t)window_height - space.y - space.height, 0.0f)};
                    dock->_chrome_measured = true;
                }
            }
            dock->_frame.origin = {space.x, space.y};
            dock->_frame.bar_height = geometry.bar_height;
            dock->_frame.lower_bar_height = geometry.lower_bar_height;
            dock->_frame.tab_height = geometry.tab_height;
            dock->_frame.tab_angled = geometry.tab_angled;
            dock->_frame.tab_corner_radius = geometry.tab_corner_radius;
            dock->_frame.no_preview_motion = options.no_preview_motion;

            // **A tab's drag, as this frame shows it**: a payload of the dock's own
            // flavour, read off the drag in flight and never off the tab - so it outlives the tab's
            // element, and nothing here can end it but the drag ending. `drag_panel` is a docked
            // panel of this dock whose tab is dragged; `tab_drag` is any dock's tab in flight, under
            // which no tab springs.
            const drag_payload_t *payload = drag_payload(builder);
            _dock_payload_t carried = {};
            const void *carried_bytes = nullptr;
            size_t carried_size = 0;
            bool tab_drag = payload && !payload->ended && drag_data(builder, DOCK_FORMAT.text, &carried_bytes, &carried_size) && carried_size == sizeof(carried);
            if (tab_drag)
            {
                memcpy(&carried, carried_bytes, sizeof(carried));
            }
            uint64_t identity = (uint64_t)(uintptr_t)dock;
            int32_t carried_index = tab_drag && carried.dock == identity ? _dock_panel_index(*dock, carried.panel) : -1;
            dock->_frame.tab_drag = tab_drag;
            dock->drag_panel = carried_index >= 0 && dock->panels.data[carried_index].docked ? carried.panel : 0;

            // **The drop, applied before anything is declared**, so the panels of *this* frame land
            // where it put them. The shell is the drag's target and its `dropped` the drop - asked of
            // the bytes again, so a tab of another dock moves nothing here - and where it lands is
            // geometry over the rectangles the last solve wrote, at the **drop's own pointer**: the
            // shell's, in its own pixels, where the tab was let go. Under the shell, which is not
            // open yet, so the item is asked by the id it will be declared under.
            item_t answered = interaction(builder, shell);
            if (answered.dropped && answered.drop.format && shown >= 0)
            {
                vector2_t at = {space.x + answered.pointer.x / answered.scale, space.y + answered.pointer.y / answered.scale};
                uint64_t tab_dropped = 0; // a tab of this dock, its panel docked: the panel whose own pane is asked
                _dock_payload_t dropped = {};
                if (format_matches(DOCK_FORMAT.text, answered.drop.format) && answered.drop.size == sizeof(dropped))
                {
                    memcpy(&dropped, answered.drop.data, sizeof(dropped));
                    int32_t dropped_index = dropped.dock == identity ? _dock_panel_index(*dock, dropped.panel) : -1;
                    tab_dropped = dropped_index >= 0 && dock->panels.data[dropped_index].docked ? dropped.panel : 0;
                }
                _dock_target_t target = _dock_target(*dock, at, geometry, space, dock->spaces.data[shown].root, tab_dropped);
                if (target.zone == dock_zone_t::tab)
                {
                    target.before_panel = _dock_tab_insertion(builder, *dock, target.node, at).before_panel;
                }
                if (format_matches(DOCK_FORMAT.text, answered.drop.format))
                {
                    // its place held: torn out, and not the last tab of a space
                    bool held = tab_dropped != 0 && dock->_tear.panel == tab_dropped && dock->_tear.space && !dock->_tear.last;
                    if (tab_dropped != 0 && target.stays)
                    {
                        // **Let go over its own pane, nothing moves and nothing is reported**;
                        // torn out, it is put back exactly - in its slot, its held place gone,
                        // its space and that space's window with it. Instead of the move and the ghost's
                        // freeing below and never after them: freed first, the held place could put
                        // nothing back. The end that follows in this frame (`_dock_tear_end`) then finds
                        // no ghost to free and no space to show, and does nothing.
                        if (held)
                        {
                            _dock_tear_cancel(dock, tab_dropped);
                        }
                    }
                    else if (tab_dropped != 0)
                    {
                        _dock_apply_drop(dock, tab_dropped, target, &event);
                        // **Let go on a dockspace, the held place goes** - in the
                        // frame the panel lands, the ghost's slot having been a place it could land in
                        if (held)
                        {
                            _dock_ghost_free(dock);
                        }
                        // **And let go here from another window, this one takes the keyboard** and the
                        // panel with it: a drag begun here moves no keyboard, but a
                        // panel brought from another window is where the person is now looking
                        application::window_t here_window = ui::window(context(builder));
                        if (payload && payload->source == 0 && handle_is_valid(here_window.handle))
                        {
                            application::set_focusable(here_window, true);
                            application::raise(here_window);
                            dock->_focus = tab_dropped;
                        }
                    }
                }
                else
                {
                    // **An app's drag**, taken by the app's own target: the
                    // drop and its place, said by panels, for the app to make or move a panel
                    // there - in this very frame, nothing of the frame's panels being declared yet.
                    event.dropped = true;
                    event.drop = answered.drop;
                    event.place = _dock_place_of(*dock, target);
                }
            }

            // **A tab of this dock torn out or carried, ended**: in the window it
            // began in, which shows its end, after any drop of it here
            if (payload && payload->ended && payload->source != 0 && dock->_tear.drag == payload->serial)
            {
                _dock_tear_end(builder, dock, *payload);
            }

            // The space shown, by its id again: what the drop moved may have removed another space, and
            // every index after it with it.
            shown = dock->_frame.shown ? _dock_space_index(*dock, dock->_frame.space) : -1;
            dock->_frame.shown = shown >= 0;
            uint32_t root = shown >= 0 ? dock->spaces.data[shown].root : UINT32_MAX;

            // The dividers' drags, also before the solve, so a region follows the pointer on the
            // frame it moves rather than the frame after - of the space shown and no other.
            for (uint32_t node_index = 0; root != UINT32_MAX && node_index < dock->nodes.length; node_index++)
            {
                if (_dock_root_of(*dock, node_index) == root)
                {
                    _dock_divider_drag(builder, dock, node_index, geometry, &live);
                }
            }
            if (root != UINT32_MAX)
            {
                _dock_solve(dock, {space.x, space.y}, {space.x + space.width, space.y + space.height}, geometry.divider, geometry.bar_height, geometry.lower_bar_height,
                            geometry.minimum_size, root);
            }

            box_t box = {};
            box.id = id_text;
            box.width = options.width > 0.0f ? fixed(options.width) : grow();
            box.height = options.height > 0.0f ? fixed(options.height) : grow();
            box.overflow = overflow_t::clip;
            box.style.fill = solid(theme(builder).background);
            box.source = source;
            // **The shell is the tab's target**: an item taking the dock's flavour
            // as a move, and drawing no highlight of the core's - where a tab lands is a zone of its
            // geometry, said by the preview. It declares the target where no drag is in flight or
            // the drag's bytes name this dock, so a second dock in a window never lights for the
            // other's tab, and a whole drag inside one frame's events still lands: the declaration
            // the resolve reads was made with none in flight. An item, so a press on its own ground -
            // a bar's empty space, an empty dockspace - holds it until the release, as any item's does.
            //
            // **One target, by what is in flight** (the tree's rule): a target has
            // one set of operations and the core prefers a move wherever one is allowed, so the tabs'
            // move and an app's formats in one target would take an app's drag that allows a move as
            // a move, against the app's word. Under this dock's tab the tabs'; under another dock's
            // none; under any other drag the app's (`drop_target`, null = none); with nothing in
            // flight the tabs', which is what a whole tab drag inside one frame's events lands on -
            // an app's whole drag in one frame's events then lands on nothing here, the safe side.
            //
            // **Over this dockspace, past the slack**: under a tab of this dock, in a
            // dock that floats, the shell is the tab's target only once the drag is DOCK_TEAR_SLACK
            // points inside its edge, and stays it to the edge - one rule for what lights and what a
            // release takes, since a target is read from the frame that declared it: between, the
            // image goes on with no preview and a release is one over nothing. A drag begun on a tab
            // here is over it from its begin. Written to the space's record, which is the group's
            // answer to "over a dockspace" - this window's points being all this window has. And **a
            // panel that never leaves its window** is taken by no dockspace of another space.
            static const char *const TAB_FORMATS[] = {DOCK_FORMAT.text};
            drop_target_t takes_tabs = {TAB_FORMATS, 1, application::DROP_MOVE};
            bool in_flight = payload && !payload->ended;
            bool takes_this_tab = tab_drag && carried.dock == identity;
            if (takes_this_tab && carried_index >= 0 && dock->panels.data[carried_index].no_float && dock->panels.data[carried_index].docked &&
                (root == UINT32_MAX || _dock_root_of(*dock, dock->panels.data[carried_index].node) != root))
            {
                takes_this_tab = false; // never leaves its window: another space's dockspace takes it not
            }
            if (tab_drag && carried.dock == identity && dock->floating && shown >= 0)
            {
                dock_space_t *here = &dock->spaces.data[shown];
                drag_place_t place = drag_place(builder);
                // The place in the points `space` was read in, last frame's: `drag_place` answers
                // this frame's, a factor of 1 to the bit while no zoom moves.
                float32_t then = scale(builder) / device;
                place.point = {place.point.x * then, place.point.y * then};
                bool first_sight = here->_drag != payload->serial;
                bool was_over = !first_sight && here->_drag_over;
                float32_t slack = first_sight && payload->source != 0 ? 0.0f : DOCK_TEAR_SLACK; // begun on a tab of this window: over its own dockspace from the start
                bool inside = place.inside && !place.on_focus && place.point.x >= space.x && place.point.y >= space.y && place.point.x < space.x + space.width &&
                              place.point.y < space.y + space.height;
                bool deep = inside && place.point.x >= space.x + slack && place.point.y >= space.y + slack && place.point.x < space.x + space.width - slack &&
                            place.point.y < space.y + space.height - slack;
                here->_drag = payload->serial;
                here->_drag_inside = place.inside && !place.on_focus;
                here->_drag_over = inside && (was_over || deep);
                if (here->_drag_over)
                {
                    here->_drag_frame = dock->_frame_index;
                }
                takes_this_tab = takes_this_tab && here->_drag_over;
            }
            if (tab_drag && carried.dock == identity && payload->source != 0)
            {
                _dock_tear_follow(builder, dock, *payload, carried.panel, shell); // in the window it began in
            }
            item_options_t shell_options = {};
            shell_options.drop_target = tab_drag ? (takes_this_tab ? &takes_tabs : nullptr) : (in_flight ? options.drop_target : &takes_tabs);
            if (root == UINT32_MAX)
            {
                shell_options.drop_target = nullptr; // a window that shows no space: an empty shell, taking nothing
            }
            shell_options.no_drop_highlight = true;
            item_t shell_item = begin_item(builder, box, shell_options, source);
            // where a drag the shell takes is over it, in window points, for end_dockspace's
            // preview - and of this dock's tab, only while its panel is docked
            dock->_frame.over = shell_item.drag_over && (!tab_drag || dock->drag_panel != 0);
            dock->_frame.over_point = {space.x + shell_item.pointer.x / shell_item.scale, space.y + shell_item.pointer.y / shell_item.scale};

            // **The leaf that holds the keyboard**, drawn at full strength while every other leaf's
            // open tab is faded: the leaf of the panel `focused_panel` names - the one answer the app
            // reads too - and none at all where the window is behind another, which that answer
            // leaves out. Asked once, before any bar, so a click on a tab is that leaf's in its frame.
            uint64_t keyboard = window_focused(builder) ? focused_panel(builder, *dock) : 0;
            int32_t keyboard_index = keyboard ? _dock_panel_index(*dock, keyboard) : -1;
            uint32_t keyboard_leaf = keyboard_index >= 0 && dock->panels.data[keyboard_index].docked ? dock->panels.data[keyboard_index].node : UINT32_MAX;

            // the system buttons a bar at the window's corner keeps clear (_dock_bar_room): asked once
            application::window_t bars_window = ui::window(context(builder));
            application::titlebar_metrics_t system = options.titlebar && handle_is_valid(bars_window.handle) ? application::titlebar_metrics(bars_window) : application::titlebar_metrics_t{};

            uint64_t close_request = 0;
            for (uint32_t node_index = 0; root != UINT32_MAX && node_index < dock->nodes.length; node_index++)
            {
                if (_dock_root_of(*dock, node_index) != root)
                {
                    continue; // another space's: another window's to show
                }
                if (_dock_node_hidden(*dock, node_index))
                {
                    continue; // the app hid it: no bar, no divider, nothing of its own app's callbacks
                }
                if (dock->nodes.data[node_index].axis == split_axis_t::none)
                {
                    _dock_tab_bar(builder, dock, node_index, geometry, options, system, node_index == keyboard_leaf, &event, &close_request, source);
                    if (dock->nodes.data[node_index].selected == DOCK_GHOST)
                    {
                        _dock_held_place(builder, *dock, node_index, source);
                    }
                }
                else
                {
                    _dock_divider(builder, dock, node_index, geometry, source);
                }
            }
            if (close_request != 0)
            {
                // the app's own call's rule, told here as the frame's event too
                panel_close_t answer = request_close_panel(dock, close_request);
                if (answer == panel_close_t::asked)
                {
                    event.close_asked = close_request;
                }
                else if (answer == panel_close_t::closed)
                {
                    event.closed = close_request;
                }
            }

            if (!stored || memcmp(&live, stored, sizeof(live)) != 0)
            {
                _dock_state_t *write = (_dock_state_t *)write_state(builder, shell, kind);
                if (write)
                {
                    *write = live;
                }
            }

            // **A floating space is where its window stands**: its place, size and
            // display read each frame from the window that shows it, so a saved layout has the
            // windows where a person left them - and its window titled after the panel the keyboard
            // is in there, else its first leaf's.
            shown = dock->_frame.shown ? _dock_space_index(*dock, dock->_frame.space) : -1;
            if (shown >= 0)
            {
                dock_space_t *showing = &dock->spaces.data[shown];
                uint64_t holding = focused_panel(builder, *dock);
                showing->_title = holding ? holding : _dock_leaf_showing(*dock, _dock_first_shown_leaf(*dock, showing->root));
                application::window_t window = ui::window(context(builder));
                // not while the app hides every panel of it: its window is hidden then, and
                // where a hidden window stands is never a person's word for the saved layout
                if (shown > 0 && handle_is_valid(window.handle) && !_dock_node_hidden(*dock, showing->root))
                {
                    int32_t x = 0;
                    int32_t y = 0;
                    int32_t width = 0;
                    int32_t height = 0;
                    application::window_position(window, &x, &y);
                    application::window_size(window, &width, &height);
                    rectangle_t standing = {(float32_t)x, (float32_t)y, (float32_t)width, (float32_t)height};
                    char display_name[sizeof(showing->display)] = {};
                    rectangle_t display_bounds = {};
                    if (application::display_count() > 0)
                    {
                        application::display_t display = application::display(application::window_display(window));
                        snprintf(display_name, sizeof(display_name), "%s", display.name ? display.name : "");
                        display_bounds = display.bounds;
                    }
                    bool moved = memcmp(&standing, &showing->rectangle, sizeof(standing)) != 0 || strcmp(display_name, showing->display) != 0 ||
                                 memcmp(&display_bounds, &showing->display_bounds, sizeof(display_bounds)) != 0;
                    if (moved)
                    {
                        showing->rectangle = standing;
                        memcpy(showing->display, display_name, sizeof(display_name));
                        showing->display_bounds = display_bounds;
                        dock->_changed = true;
                    }
                }
            }
            // **A change of spaces asks every window of the group for a frame**: a
            // panel that joined or left a space, a space made or removed - what another window draws
            // differently, and nothing of its own input brings. Noted wherever it happens, place_panel
            // having no builder, and carried out here.
            if (dock->_spaces_changed)
            {
                dock->_spaces_changed = false;
                request_group_frame(builder, source);
            }
            event.layout_changed = dock->_changed;
            dock->_changed = false;
            return event;
        }

        void end_dockspace(builder_t builder, dock_t *dock, source_t source)
        {
            if (!dock || !dock->_frame.active)
            {
                set_error("ui::end_dockspace: no dockspace is open");
                return;
            }
            if (dock->_frame.panel_open)
            {
                set_error("ui::end_dockspace: a panel was left open");
                end_box(builder);
                dock->_frame.panel_open = false;
            }
            // **The preview**, while a tab of this dock is over the shell: declared after every
            // panel, in an overlay over the shell - over every panel and every
            // layer an app can open, never hit, and **under the core's drag image**, which stands
            // inside the leaf it previews and would be washed and crossed by a preview drawn over it.
            // The image itself is the core's, the tab's icon and label beside the pointer.
            //
            // **It eases between zones**: where the zone under the
            // pointer changes, its rectangle eases to the new zone's in the theme's fast duration -
            // a half sliding to another half, a region shrinking into the insertion line - from where
            // it is drawn now, each of its four numbers the core's `animate`, which asks for its
            // frames until it settles. And how solid its fill is eases with it, or a region shrinking
            // into the line is a block of the accent for the length of the morph. A preview that
            // first appears stands at its target - its numbers were asked of nobody while there was
            // none, and `animate`'s first answer is its target - and fades in from nothing, asked
            // from nothing in the frame its element first appears (`first_frame`). Motion at 0
            // snaps, as `animate` does with no motion; `no_preview_motion` snaps with motion on. The
            // drop is the zone's (`dockspace`), never the rectangle drawn.
            const theme_t &tokens = theme(builder);
            element_result_t solved = element_result(builder, dock->_frame.shell);
            float32_t device = solved.scale; // last frame's pixels, by the scale they were solved at
            rectangle_t space = {solved.rectangle.x / device, solved.rectangle.y / device, solved.rectangle.width / device, solved.rectangle.height / device};
            _dock_target_t target = {};
            if (dock->_frame.over && space.width > 0.0f && space.height > 0.0f)
            {
                // What a bar's tabs are derived from, which is all the preview reads of the
                // metrics: the insertion line spans the tabs of the bar it is over.
                _dock_metrics_t geometry = {};
                geometry.bar_height = dock->_frame.bar_height;
                geometry.lower_bar_height = dock->_frame.lower_bar_height;
                geometry.tab_height = dock->_frame.tab_height;
                geometry.tab_angled = dock->_frame.tab_angled;
                geometry.tab_corner_radius = dock->_frame.tab_corner_radius;
                int32_t shown = dock->_frame.shown ? _dock_space_index(*dock, dock->_frame.space) : -1;
                if (shown >= 0)
                {
                    target = _dock_target(*dock, dock->_frame.over_point, geometry, space, dock->spaces.data[shown].root, dock->drag_panel);
                }
            }
            bool shown = target.zone != dock_zone_t::none;
            bool eases = !dock->_frame.no_preview_motion;
            length_t fast = points(tokens.motion_fast > 0.0f ? tokens.motion_fast : MOTION_FAST);
            uint64_t shell = dock->_frame.shell;
            if (shown)
            {
                float32_t opacity = 1.0f;
                if (eases)
                {
                    uint64_t fade = child_id(shell, DOCK_PREVIEW_NAME, 0);
                    if (first_frame(builder, id(builder, DOCK_PREVIEW_NAME)))
                    {
                        animate(builder, fade, 0.0f, fast); // an entrance: from nothing, the leg beginning in the next frame
                    }
                    opacity = animate(builder, fade, 1.0f, fast).value;
                }
                // the rectangle aimed at, window points: an insertion is a *line between two tabs* -
                // the question a person asks of a bar is "which side of that tab" - and a join or a
                // split the region it would take
                rectangle_t aim = target.preview;
                float32_t solid_fill = 0.0f;
                if (target.zone == dock_zone_t::tab)
                {
                    _dock_insertion_t insertion = _dock_tab_insertion(builder, *dock, target.node, dock->_frame.over_point);
                    float32_t x = insertion.found ? insertion.x : target.preview.x;
                    aim = {x - DOCK_INSERTION_WIDTH * 0.5f, target.preview.y, DOCK_INSERTION_WIDTH, target.preview.height};
                    solid_fill = 1.0f;
                }
                rectangle_t drawn = aim;
                if (eases)
                {
                    drawn.x = animate(builder, child_id(shell, DOCK_PREVIEW_NAME, 1), aim.x, fast).value;
                    drawn.y = animate(builder, child_id(shell, DOCK_PREVIEW_NAME, 2), aim.y, fast).value;
                    drawn.width = animate(builder, child_id(shell, DOCK_PREVIEW_NAME, 3), aim.width, fast).value;
                    drawn.height = animate(builder, child_id(shell, DOCK_PREVIEW_NAME, 4), aim.height, fast).value;
                    solid_fill = animate(builder, child_id(shell, DOCK_PREVIEW_NAME, 5), solid_fill, fast).value;
                }
                // the shell's own rectangle, by its element and not by a point: below it with a gap
                // of its whole height is over it exactly, at either edge of the window
                box_t sheet = {};
                sheet.id = DOCK_PREVIEW_NAME;
                sheet.width = fixed(space.width);
                sheet.height = fixed(space.height);
                sheet.style.opacity = points(opacity);
                sheet.source = source;
                element_t cover = begin_overlay(builder, sheet, {.anchor_id = shell, .placement = {side_t::below, alignment_t::start, -space.height}}, source);
                color_t tint = tokens.accent;
                tint.a *= interpolate(DOCK_PREVIEW_ALPHA, 1.0f, solid_fill);
                style_t look = {};
                look.fill = solid(tint);
                if (solid_fill < 1.0f)
                {
                    look.border = solid(tokens.accent);
                    look.border_width = points(2.0f * (1.0f - solid_fill));
                }
                add_rect(element_render(builder, cover), {drawn.x - space.x, drawn.y - space.y, drawn.width, drawn.height}, look);
                end_overlay(builder);
            }
            end_box(builder); // the shell
            dock->_frame = {};
        }

        bool begin_panel(builder_t builder, dock_t *dock, uint64_t id, const char *label, const panel_options_t &options, source_t source)
        {
            if (!dock || id == 0 || id == DOCK_GHOST)
            {
                set_error("ui::begin_panel: a dock and a nonzero id other than UINT64_MAX are required"); // that one is the held place's
                return false;
            }
            if (!dock->_frame.active)
            {
                set_error("ui::begin_panel: outside dockspace");
                return false;
            }
            if (dock->_frame.panel_open)
            {
                set_error("ui::begin_panel: panels do not nest");
                return false;
            }
            uint32_t panel_index = _dock_panel_ensure(dock, id);
            dock_panel_t *record = &dock->panels.data[panel_index];
            record->_frame = dock->_frame_index;
            if (label && label[0] != 0)
            {
                _dock_copy_text(record->label, sizeof(record->label), label);
            }
            _dock_copy_text(record->detail, sizeof(record->detail), options.tab_detail); // null is none
            _dock_copy_text(record->tooltip, sizeof(record->tooltip), options.tab_tooltip);
            record->figures = options.figures;
            record->icon = options.icon;
            record->no_close = options.no_close;
            record->asks_close = options.asks_close;
            record->no_float = options.no_float;
            record->tab_text_color = options.tab_text_color;
            record->tab_face = options.tab_face;
            record->_hidden_asked = options.hidden; // the next dockspace's `hidden`
            if (record->closed)
            {
                return false;
            }
            if (!record->docked)
            {
                _dock_place(dock, id);                                     // one begun hidden from the start still docks: it has a place to show in
                record = &dock->panels.data[_dock_panel_index(*dock, id)]; // the attach repositioned the record
            }
            if (options.hidden)
            {
                return false; // the app hides it: no content, from this frame
            }
            // **Declared only in the window whose space holds it**: every window
            // begins every panel - which is what stamps it, above - and the rest answer false.
            // **A panel torn out is declared in its held place until its own window has laid it out**:
            // never in neither, so what it keeps while declared - a code view's
            // document, a field's text - is not swept in the frames before that window is made.
            int32_t shown = dock->_frame.shown ? _dock_space_index(*dock, dock->_frame.space) : -1;
            uint32_t at = record->node;
            uint64_t answers = id;
            if (dock->_tear.space && dock->_tear.panel == id && !dock->_tear.last)
            {
                // in its own window it is laid out as any panel is; in every other, its held place
                // shows it live until that window has
                int32_t torn = _dock_space_index(*dock, dock->_tear.space);
                int32_t ghost = _dock_panel_index(*dock, DOCK_GHOST);
                bool own = shown >= 0 && shown == torn;
                if (!own && (torn < 0 || !dock->spaces.data[torn]._laid) && ghost >= 0 && dock->panels.data[ghost].docked)
                {
                    at = dock->panels.data[ghost].node;
                    answers = DOCK_GHOST;
                }
            }
            if (shown < 0 || _dock_root_of(*dock, at) != dock->spaces.data[shown].root)
            {
                return false;
            }
            const dock_node_t &leaf = dock->nodes.data[at];
            if (_dock_leaf_showing(*dock, at) != answers)
            {
                return false; // not the panel its leaf shows: the selection, or what stands for a hidden one
            }
            float32_t width = leaf.content_maximum.x - leaf.content_minimum.x;
            float32_t height = leaf.content_maximum.y - leaf.content_minimum.y;
            if (width < 1.0f || height < 1.0f)
            {
                return false; // nothing has solved yet (the very first frame), or the region collapsed away
            }
            // A panel is a scroll container placed absolutely over its leaf's content: a child
            // of the dockspace and nothing more, where the imgui version needed a child window,
            // a position pushed before it and the host's cursor put back after it.
            _metrics_t metrics = _metrics(builder);
            box_t panel = {};
            panel.id = DOCK_PANEL_NAME;
            panel.key = id;
            panel.id_root = dock_panel_id(*dock, id); // one id in every window: its state goes where it goes
            panel.width = fixed(width);
            panel.height = fixed(height);
            panel.position = position_t::absolute;
            panel.offset = {leaf.content_minimum.x - dock->_frame.origin.x, leaf.content_minimum.y - dock->_frame.origin.y};
            panel.padding = options.padded ? edges(metrics.padding_x, metrics.spacing_y) : edges_t{};
            panel.overflow = overflow_t::scroll_y;
            panel.scrollbars = true;
            panel.source = source;
            // **A panel is an item that takes the keyboard**: a press on its ground, or on
            // anything in it that takes none, gives it the keyboard - which is what `focused_panel`
            // asks and the tabs are faded by. No tab stop and no ring: Tab walks the controls inside
            // it, and the panel says it holds the keyboard on its tab. A scroll container as before.
            item_options_t taking = {};
            taking.focusable = true;
            taking.no_focus_ring = true;
            taking.role = role_t::group;
            char name[DOCK_PANEL_NAME_CAPACITY];
            _dock_panel_name(*record, name, sizeof(name));
            taking.label = name; // copied by the core at the declaration
            begin_item(builder, panel, taking, source);
            dock->_frame.panel_open = true;
            // **The keyboard where a panel landed**: let go in another window, or
            // torn out to one, the panel takes it in the window it is declared in - the request
            // standing until it is declared there, as select_panel's does
            if (dock->_focus == id && answers == id)
            {
                focus(builder, dock_panel_id(*dock, id), focus_reason_t::pointer);
                dock->_focus = 0;
            }
            return true;
        }

        void end_panel(builder_t builder, dock_t *dock)
        {
            if (!dock || !dock->_frame.panel_open)
            {
                set_error("ui::end_panel: no panel is open");
                return;
            }
            dock->_frame.panel_open = false;
            end_box(builder);
        }

        uint64_t focused_panel(builder_t builder, const dock_t &dock)
        {
            // **Of the space this window shows**, by its own shell: asked before this
            // window's dockspace, the dockspace declared last is another window's
            int32_t shown = _dock_space_find(dock, ui::window(context(builder)), frame_seed(builder));
            if (shown < 0 || !dock.spaces.data[shown]._shell)
            {
                return 0; // never declared here: no panel has an element to hold anything
            }
            uint64_t shell = dock.spaces.data[shown]._shell;
            uint32_t root = dock.spaces.data[shown].root;
            // **The frame's own click first.** A click on a tab gives its panel the keyboard by a
            // request that lands at `end`, so in the click's own frame the keyboard is not there yet;
            // the click is this frame's own key, the one thing a component may add to what the core
            // answers. Asked of the resolve, as everything here is, so before the dockspace and after
            // it the answer is the same.
            for (uint32_t panel_index = 0; panel_index < dock.panels.length; panel_index++)
            {
                const dock_panel_t &record = dock.panels.data[panel_index];
                if (record.docked && !record.closed && _dock_root_of(dock, record.node) == root && interaction(builder, _dock_tab_id(shell, record.node, record.id)).clicked)
                {
                    return record.id;
                }
            }
            for (uint32_t node_index = 0; node_index < dock.nodes.length; node_index++)
            {
                const dock_node_t &node = dock.nodes.data[node_index];
                if (node.axis == split_axis_t::none && node.selected && _dock_root_of(dock, node_index) == root && focus_within(builder, dock_panel_id(dock, node.selected)))
                {
                    return node.selected;
                }
            }
            return 0;
        }

        // ---- the windows the dock wants ---------------------------------------
        // The dock asks and the app makes: a floating space wants a window until it is gone, and the
        // dock never makes one and keeps no context.

        uint32_t dock_window_count(const dock_t &dock)
        {
            return dock.spaces.length > 1 ? dock.spaces.length - 1 : 0;
        }

        dock_window_t dock_window(const dock_t &dock, uint32_t index)
        {
            dock_window_t answer = {};
            if (index + 1 >= dock.spaces.length)
            {
                return answer;
            }
            const dock_space_t &space = dock.spaces.data[index + 1];
            answer.space = space.id;
            answer.rectangle = space.rectangle;
            answer.display = space.display;
            answer.display_bounds = space.display_bounds;
            answer.window = space.window;
            // the panel its last dockspace saw the keyboard in, while it is still of this space -
            // else its first leaf's selected one - a held place said as the panel it holds
            int32_t titled = space._title ? _dock_panel_index(dock, space._title) : -1;
            bool here = titled >= 0 && dock.panels.data[titled].docked && _dock_root_of(dock, dock.panels.data[titled].node) == space.root;
            answer.panel = _dock_panel_said(dock, here ? space._title : _dock_leaf_showing(dock, _dock_first_shown_leaf(dock, space.root)));
            answer.torn = dock._tear.drag && !dock._tear.last && dock._tear.space == space.id;
            answer.hidden = !answer.torn && _dock_node_hidden(dock, space.root);
            return answer;
        }

        bool dock_wants_window(const dock_t &dock, uint64_t space)
        {
            return space != 0 && _dock_space_index(dock, space) > 0;
        }

        void set_dock_window(dock_t *dock, uint64_t space, application::window_t window)
        {
            if (!dock)
            {
                return;
            }
            _dock_prepare(dock);
            int32_t index = _dock_space_index(*dock, space);
            if (index < 0)
            {
                return; // gone: the window is the app's to give back
            }
            dock_space_t *handed = &dock->spaces.data[index];
            handed->window = window;
            if (index == 0)
            {
                handed->_claimed = handle_is_valid(window.handle); // the app's word; an invalid window leaves it to the next dockspace
                handed->_seed = 0;
            }
        }

        void close_dock_window(dock_t *dock, uint64_t space)
        {
            if (!dock || space == 0)
            {
                return;
            }
            int32_t index = _dock_space_index(*dock, space);
            if (index <= 0)
            {
                return;
            }
            // The space's panels, taken before any is closed: a close may take the space with it.
            // One walk - a panel that asks is marked and stays, and the window with it.
            uint32_t root = dock->spaces.data[index].root;
            uint64_t *panels = allocate_array<uint64_t>(allocator_temporary(), dock->panels.length + 1);
            uint32_t count = 0;
            for (uint32_t panel_index = 0; panel_index < dock->panels.length; panel_index++)
            {
                const dock_panel_t &record = dock->panels.data[panel_index];
                if (record.docked && !record._held && _dock_root_of(*dock, record.node) == root)
                {
                    panels[count++] = record.id; // never the ghost, whose id no app keeps
                }
            }
            for (uint32_t panel = 0; panel < count; panel++)
            {
                // no_close does not keep a window: no refusal here; a close before it moved
                // no record away, but may have moved this one's index
                _dock_close_or_ask(dock, _dock_panel_index(*dock, panels[panel]));
            }
        }

        // A window the helper made, given back: the app told while the
        // context stands, then the context, the claim and the window - each gone before what it
        // stood on, the claim before the window it presents to.
        static void _dock_window_give_back(dock_windows_t *windows, const _dock_window_entry_t &entry)
        {
            if (windows->gone)
            {
                windows->gone(windows->user_data, entry.window, entry.context);
            }
            destroy(entry.context);
#if !defined(PYCO_NO_GRAPHICS)
            if (graphics::is_valid(entry.graphics))
            {
                graphics::release(entry.graphics, entry.window);
            }
#endif
            application::destroy(entry.window);
        }

        // **The helper**, over public calls and nothing else.
        void dock_windows_update(dock_windows_t *windows, dock_t *dock)
        {
            if (!windows || !dock)
            {
                return;
            }
            if (!windows->_windows.allocator)
            {
                list_init(&windows->_windows, windows->allocator ? windows->allocator : allocator_default());
            }
            // a close button: the space's panels closed, its window given back below
            for (uint32_t index = 0; index < windows->_windows.length; index++)
            {
                if (application::close_requested(windows->_windows.data[index].window))
                {
                    close_dock_window(dock, windows->_windows.data[index].space);
                }
            }
            // each window no longer wanted, given back
            for (uint32_t index = 0; index < windows->_windows.length;)
            {
                _dock_window_entry_t entry = windows->_windows.data[index];
                if (dock_wants_window(*dock, entry.space))
                {
                    index++;
                    continue;
                }
                _dock_window_give_back(windows, entry);
                list_remove_ordered(&windows->_windows, index);
            }
            // each space wanting a window it has none of here: made where the space stands, claimed
            // where its context draws on the gpu, its context made, handed over and told to `made`
            for (uint32_t index = 0; index < dock_window_count(*dock); index++)
            {
                dock_window_t wanted = dock_window(*dock, index);
                bool held = false;
                for (uint32_t entry = 0; entry < windows->_windows.length && !held; entry++)
                {
                    held = windows->_windows.data[entry].space == wanted.space;
                }
                if (held)
                {
                    continue;
                }
                application::window_description_t made = windows->window;
                made.no_quit_on_close = true;
                made.positioned = true;
                // a tab torn out under a drag in flight: hidden, and never key while
                // the drag is held - the dock shows and moves it, and makes it focusable at the release
                made.hidden = made.hidden || wanted.torn || wanted.hidden; // ... and one whose panels the app hides all
                made.not_focusable = made.not_focusable || wanted.torn;
                made.x = _dock_whole(wanted.rectangle.x);
                made.y = _dock_whole(wanted.rectangle.y);
                made.width = wanted.rectangle.width > 0.0f ? _dock_whole(wanted.rectangle.width) : made.width;
                made.height = wanted.rectangle.height > 0.0f ? _dock_whole(wanted.rectangle.height) : made.height;
                application::window_t window = application::make_window(made);
                if (!application::is_valid(window))
                {
                    continue;
                }
                _dock_window_entry_t entry = {};
                entry.space = wanted.space;
                entry.window = window;
                entry.hidden = wanted.hidden;
                // **The claim is the helper's**: the precondition of its own `create` where
                // the context draws on the gpu, made with the app's swapchain description
#if !defined(PYCO_NO_GRAPHICS)
                if (graphics::is_valid(windows->context.graphics))
                {
                    if (!graphics::claim(windows->context.graphics, window, windows->swapchain))
                    {
                        log_error("ui: dock_windows_update: the window for a floating space was not claimed, so it is given back: %s", error());
                        application::destroy(window);
                        continue;
                    }
                    entry.graphics = windows->context.graphics;
                }
#endif
                description_t described = windows->context;
                described.window = window;
                entry.context = create(described);
                if (!is_valid(entry.context))
                {
#if !defined(PYCO_NO_GRAPHICS)
                    if (graphics::is_valid(entry.graphics))
                    {
                        graphics::release(entry.graphics, window);
                    }
#endif
                    application::destroy(window);
                    continue;
                }
                context_t context = entry.context;
                set_dock_window(dock, wanted.space, window);
                list_push(&windows->_windows, entry);
                if (windows->made)
                {
                    windows->made(windows->user_data, window, context, wanted.panel);
                }
            }
            // **hidden while the app hides every panel of its space, and shown again as it was**:
            // its place kept, and the keyboard left in the window where the person is - one
            // shown again never takes it
            for (uint32_t index = 0; index < windows->_windows.length; index++)
            {
                _dock_window_entry_t *entry = &windows->_windows.data[index];
                bool hidden = false;
                for (uint32_t space = 0; space < dock_window_count(*dock); space++)
                {
                    dock_window_t wanted = dock_window(*dock, space);
                    hidden = hidden || (wanted.space == entry->space && wanted.hidden);
                }
                if (hidden != entry->hidden)
                {
                    if (hidden)
                    {
                        application::hide(entry->window);
                    }
                    else
                    {
                        application::show_without_activating(entry->window);
                    }
                    entry->hidden = hidden;
                }
            }
            // titled after its space's panel, set where the text it would show is another than the
            // window's: another panel and a tab renamed are one comparison
            for (uint32_t index = 0; index < windows->_windows.length; index++)
            {
                _dock_window_entry_t *entry = &windows->_windows.data[index];
                uint64_t panel = 0;
                for (uint32_t space = 0; space < dock_window_count(*dock) && panel == 0; space++)
                {
                    dock_window_t wanted = dock_window(*dock, space);
                    panel = wanted.space == entry->space ? wanted.panel : 0;
                }
                // its panel's whole name, made by the one copy into the entry's own room, so
                // what is compared is what was set and a name at both caps retitles once
                int32_t named = panel != 0 ? _dock_panel_index(*dock, panel) : -1;
                if (named < 0)
                {
                    continue;
                }
                char title[sizeof(entry->title)];
                _dock_panel_name(dock->panels.data[named], title, sizeof(title));
                if (strcmp(title, entry->title) != 0)
                {
                    application::set_title(entry->window, title);
                    memcpy(entry->title, title, sizeof(title));
                }
            }
        }

        uint32_t dock_windows_count(const dock_windows_t &windows)
        {
            return windows._windows.length;
        }

        application::window_t dock_windows_window(const dock_windows_t &windows, uint32_t index)
        {
            return index < windows._windows.length ? windows._windows.data[index].window : application::window_t{};
        }

        context_t dock_windows_context(const dock_windows_t &windows, uint32_t index)
        {
            return index < windows._windows.length ? windows._windows.data[index].context : context_t{};
        }

        void clear_dock_windows(dock_windows_t *windows)
        {
            if (!windows)
            {
                return;
            }
            for (uint32_t index = 0; index < windows->_windows.length; index++)
            {
                _dock_window_give_back(windows, windows->_windows.data[index]);
            }
            list_free(&windows->_windows);
        }
    } // namespace ui
} // namespace pyco
