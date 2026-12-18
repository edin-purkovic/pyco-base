// pyco_base/src/ui/components/properties.cpp - the property grid on the ui core.
//
// The inspector: a label column, a value column, and the caller's ordinary fields in it. A row is
// a layout context rather than a control - which is what keeps this file a container of columns
// and groups rather than a family of "property editors" - so everything here is the two columns,
// their divider, the collapsible groups, the filter, the modified marker and its reset.
//
// Two things the port changes, both because the core can say what imgui could not:
//
//  - **a row measures itself.** A row box is a `fit` over its value cell with the grid's row
//    height as its floor, so a taller control makes a taller row in the frame it appears. The
//    imgui version stored what the row's content measured and applied it on the next frame,
//    which is one frame of the row being the wrong height every time a value grows.
//  - **the label scrub is the core's `drag_target`**, not a hand-rolled offer. The row's label is
//    a drag source whose deltas the core reports on the *value's* own element, so the number
//    field cannot tell a label-driven scrub from its own - one code path, where imgui needed a
//    per-context offer, an `active_id` distinct from the `id`, and a documented trap around
//    which of them says the gesture is still alive.
//
// The state a caller owns (`properties_t` - the label width and the collapsed set) and the two
// rules that read and write the collapsed set are in `namespace ui`, one level out from the
// component, exactly as the tree's are: they are public API there.

#include "pyco_base.h"
#include "internal.h"
#include <math.h>

namespace pyco
{
    namespace ui
    {
        void _properties_ensure_lists(properties_t *properties)
        {
            if (!properties->allocator)
            {
                properties->allocator = allocator_default();
            }
            if (!properties->collapsed.allocator)
            {
                properties->collapsed.allocator = properties->allocator;
            }
        }

        bool _property_group_is_collapsed(const properties_t &properties, uint64_t key)
        {
            bool listed = _id_listed(properties.collapsed.data, properties.collapsed.length, key);
            return properties.collapsed_by_default ? !listed : listed;
        }

        void _property_group_write_collapsed(properties_t *properties, uint64_t key, bool collapsed)
        {
            _id_set_listed(&properties->collapsed, key, properties->collapsed_by_default ? !collapsed : collapsed);
        }

        bool property_group_collapsed(const properties_t &properties, const char *label)
        {
            return label ? _property_group_is_collapsed(properties, hash_text(label)) : false;
        }

        void collapse_property_group(properties_t *properties, const char *label, bool collapsed)
        {
            if (!properties || !label)
            {
                return;
            }
            _properties_ensure_lists(properties);
            _property_group_write_collapsed(properties, hash_text(label), collapsed);
        }

        void clear_properties(properties_t *properties)
        {
            if (!properties)
            {
                return;
            }
            list_free(&properties->collapsed);
            *properties = {};
        }

        constexpr float32_t PROPERTY_LABEL_FRACTION = 0.4f;  // the label column when nothing says otherwise
        constexpr float32_t PROPERTY_MINIMUM_LABEL = 64.0f;  // points
        constexpr float32_t PROPERTY_MINIMUM_VALUE = 96.0f;  //
        constexpr float32_t PROPERTY_DIVIDER_GRAB = 4.0f;    // either side of the column boundary; the gap between the columns is never narrower than both of them
        constexpr float32_t PROPERTY_MODIFIED_BAR = 2.0f;    // the accent strip down a modified row's leading edge
        constexpr float32_t PROPERTY_INDENT = 1.25f;         // one group's indent, in padding_x units
        constexpr float32_t PROPERTY_SCRUB_THRESHOLD = 3.0f; // points a label press travels before it is a scrub rather than a click - the number field's own, so the gesture feels the same wherever it is started

        constexpr const char *PROPERTY_GRID_NAME = "properties";
        constexpr const char *PROPERTY_LABEL_NAME = "label";
        constexpr const char *PROPERTY_VALUE_NAME = "value";
        constexpr const char *PROPERTY_REVERT_NAME = "revert";
        constexpr const char *PROPERTY_HEADER_NAME = "header";
        constexpr const char *PROPERTY_DIVIDER_NAME = "divider";
        constexpr const char *PROPERTY_REVERT_ICON = "arrow-back-up"; // the set pyco base ships, so a grid needs no icon set registered to show a reset

        // ---- the label scrub's handshake ---------------------------------------------------
        // Two entries under the value cell's own id: the grid's mark, and the answer a
        // scrubbable control leaves in it. Two kinds rather than two fields of one, because
        // the store applies one write per id and kind at the end of the frame - the grid
        // writes the mark and the control writes the answer, and neither may land on top of
        // the other. Both expire with the cell, which is what a filtered-away row wants.

        struct _property_cell_t
        {
            uint64_t row; // the row the cell belongs to: what a reader (and the inspector) needs to see the pair
        };
        struct _property_scrub_t
        {
            uint64_t value; // the element a drag on the label is re-keyed onto
        };

        static state_kind_t _property_cell_kind(builder_t builder)
        {
            return register_state(context(builder), "ui.property.cell", sizeof(_property_cell_t), alignof(_property_cell_t), state_lifetime_t::while_declared);
        }

        static state_kind_t _property_scrub_kind(builder_t builder)
        {
            return register_state(context(builder), "ui.property.scrub", sizeof(_property_scrub_t), alignof(_property_scrub_t), state_lifetime_t::while_declared);
        }

        void _mark_property_cell(builder_t builder, uint64_t cell_id, uint64_t row_id)
        {
            state_kind_t kind = _property_cell_kind(builder);
            const _property_cell_t *stored = (const _property_cell_t *)state(builder, cell_id, kind);
            if (stored && stored->row == row_id)
            {
                return; // the mark never changes once it is there: nothing to write every frame
            }
            _property_cell_t *write = (_property_cell_t *)write_state(builder, cell_id, kind);
            if (write)
            {
                write->row = row_id;
            }
        }

        uint64_t _property_cell_scrub(builder_t builder, uint64_t cell_id)
        {
            const _property_scrub_t *stored = (const _property_scrub_t *)state(builder, cell_id, _property_scrub_kind(builder));
            return stored ? stored->value : 0;
        }

        uint64_t _property_cell(builder_t builder)
        {
            uint64_t container = element_id(builder, current(builder));
            if (!container)
            {
                return 0;
            }
            return state(builder, container, _property_cell_kind(builder)) ? container : 0;
        }

        void _offer_scrub(builder_t builder, uint64_t cell_id, uint64_t value_id)
        {
            if (!cell_id)
            {
                return;
            }
            state_kind_t kind = _property_scrub_kind(builder);
            const _property_scrub_t *stored = (const _property_scrub_t *)state(builder, cell_id, kind);
            if (stored ? stored->value == value_id : value_id == 0)
            {
                return;
            }
            _property_scrub_t *write = (_property_scrub_t *)write_state(builder, cell_id, kind);
            if (write)
            {
                write->value = value_id;
            }
        }

        // ---- the grid ----------------------------------------------------------------------

        struct _property_tally_t // one group's, kept between frames under the group's own element
        {
            uint32_t visible; // rows that passed the filter inside it
            uint64_t filter;  // the filter it was counted under: trusting a count taken under another one is how a group that filtered itself away would stay hidden for good
        };

        static state_kind_t _property_tally_kind(builder_t builder)
        {
            return register_state(context(builder), "ui.property.group", sizeof(_property_tally_t), alignof(_property_tally_t), state_lifetime_t::while_declared);
        }

        // The gap between the columns, which is also where the divider's grab strip lives - so
        // the strip never overlaps the value control's leading edge and steals its presses.
        static float32_t _properties_gap(const _metrics_t &metrics)
        {
            float32_t both = PROPERTY_DIVIDER_GRAB * 2.0f;
            return metrics.spacing_x > both ? metrics.spacing_x : both;
        }

        // The label column against the room there is: what the person dragged, else what the
        // caller asked for, else a fraction - held between the two minimums either way.
        static float32_t _properties_label_width(const _properties_frame_t &frame, float32_t requested)
        {
            float32_t widest = frame.region - frame.gap - frame.minimum_value;
            if (widest < frame.minimum_label)
            {
                widest = frame.minimum_label;
            }
            float32_t width = requested < frame.minimum_label ? frame.minimum_label : requested;
            return width > widest ? widest : width;
        }

        bool begin_properties(builder_t builder, properties_t *properties, const properties_options_t &options, source_t source)
        {
            if (!properties)
            {
                set_error("ui::begin_properties: a properties_t is required");
                return false;
            }
            if (properties->_frame.active)
            {
                // Recovered rather than refused: a grid left open by a missing end_properties
                // would otherwise be open for the rest of the program.
                set_error("ui::begin_properties: a grid was left open");
                properties->_frame = {};
            }
            _properties_ensure_lists(properties);
            if (options.small)
            {
                push_control_size(builder, control_size_t::small);
            }

            _metrics_t metrics = _metrics(builder);
            _properties_frame_t frame = {};
            frame.active = true;
            frame.filter = options.filter && options.filter[0] != 0 ? options.filter : nullptr;
            frame.striped = options.striped;
            frame.no_indent = options.no_indent;
            frame.fixed_labels = options.fixed_labels;
            frame.pushed_control_size = options.small;
            frame.row_height = metrics.control_height + metrics.spacing_y; // one control plus a spacing unit of air, split above and below
            frame.indent_step = metrics.padding_x * PROPERTY_INDENT;
            frame.minimum_label = options.minimum_label_width > 0.0f ? options.minimum_label_width : PROPERTY_MINIMUM_LABEL;
            frame.minimum_value = options.minimum_value_width > 0.0f ? options.minimum_value_width : PROPERTY_MINIMUM_VALUE;
            frame.gap = _properties_gap(metrics);
            frame.grid_id = id(builder, PROPERTY_GRID_NAME, (uint64_t)(uintptr_t)properties);

            // The room the columns are divided between is last frame's: declaration cannot read
            // this frame's solve, and the first frame has nothing to read at all - there the
            // window's width is an estimate, in the window's points and not the grid's inside a
            // zoom, which the frame after measures.
            element_result_t solved = element_result(builder, frame.grid_id);
            float32_t device = scale(builder) > 0.0f ? scale(builder) : 1.0f;                                                               // what a travel since its press is said in points by, below
            frame.region = solved.present && solved.rectangle.width > 0.0f ? solved.rectangle.width / solved.scale : frame_size(builder).x; // by the scale it was solved at
            float32_t requested = properties->label_width > 0.0f
                                      ? properties->label_width
                                      : (options.label_width > 0.0f ? options.label_width : frame.region * PROPERTY_LABEL_FRACTION);
            frame.label_width = _properties_label_width(frame, requested);

            // The divider's drag, answered here rather than where the strip is declared: the
            // resolve ran at begin, so reading it before the columns are decided is what lays
            // this frame out with it instead of the next one - the same beat a pane's divider
            // keeps. Absolute travel over the width the press began at, like every other drag
            // in the library, so running into a clamp and backing off releases it instead of
            // winding up.
            item_t sash = interaction(builder, child_id(frame.grid_id, PROPERTY_DIVIDER_NAME));
            if (sash.drag_started)
            {
                properties->_dragging = true;
                properties->_drag_start_width = frame.label_width;
            }
            if (sash.dragging && properties->_dragging)
            {
                frame.label_width = _properties_label_width(frame, properties->_drag_start_width + sash.drag_total.x / device);
                properties->label_width = frame.label_width;
            }
            else if (sash.drag_ended)
            {
                properties->_dragging = false;
            }

            // One grid is one properties_t, the way one table is one table_t: the struct is the
            // identity, wherever in the element tree the grid is declared.
            box_t grid = {};
            grid.id = PROPERTY_GRID_NAME;
            grid.key = (uint64_t)(uintptr_t)properties;
            grid.width = grow();
            grid.height = fit(); // as tall as its rows: a long grid goes inside the caller's own scroll container
            grid.direction = direction_t::column;
            grid.source = source;
            begin_box(builder, grid, source);
            properties->_frame = frame;
            return true;
        }

        // The rule between the columns and, unless the caller fixed them, the strip that moves
        // it. Both are absolute children of the grid, so both span it whatever its rows came to
        // without anything counting them up - and the strip is declared last, which is what
        // makes it the topmost item over the label surfaces and the group headers it crosses.
        static void _properties_divider(builder_t builder, properties_t *properties, source_t source)
        {
            const _properties_frame_t &frame = properties->_frame;
            const theme_t &tokens = theme(builder);
            float32_t centre = frame.label_width + frame.gap * 0.5f;
            box_t rule = {};
            rule.id = "divider rule";
            rule.width = fixed(pixels(1));
            rule.height = grow();
            rule.position = position_t::absolute;
            rule.offset = {centre, 0.0f};
            // In `border`, never `divider`: `divider` is every preset's background_recessed,
            // which is what makes a pane's sash melt into the chrome - and this rule has two
            // columns of one surface either side of it instead. On the light presets it came
            // out at 248 against a 239 surface: a *lighter* line where a separator should be
            // darker, which reads as a gap rather than a rule. Measured, not eyeballed.
            rule.style.fill = solid(tokens.border);
            rule.source = source;
            box(builder, rule, source);
            if (frame.fixed_labels)
            {
                return;
            }

            // Declared last of everything in the grid, and absolutely, so it spans the rows
            // however many they came to and the topmost-item rule hands it the press over
            // every label surface and group header it crosses. What the drag did was answered
            // at begin_properties, where the columns are decided.
            item(builder,
                 {.id = PROPERTY_DIVIDER_NAME,
                  .width = fixed(PROPERTY_DIVIDER_GRAB * 2.0f),
                  .height = grow(),
                  .position = position_t::absolute,
                  .offset = {centre - PROPERTY_DIVIDER_GRAB, 0.0f},
                  .source = source},
                 {.drag = true, .no_blur = true, .no_focus_ring = true, .cursor = application::cursor_t::resize_ew, .role = role_t::separator, .label = "column width"},
                 source);
        }

        void end_properties(builder_t builder, properties_t *properties, source_t source)
        {
            if (!properties || !properties->_frame.active)
            {
                set_error("ui::end_properties: no grid is open");
                return;
            }
            _properties_frame_t &frame = properties->_frame;
            // An unbalanced row or group left boxes open on the builder. Closing them here is
            // what turns a caller's mistake into one logged error rather than a tree whose
            // shape drifts for the rest of the frame.
            if (frame.row_open)
            {
                set_error("ui::end_properties: a row was left open");
                end_box(builder); // the value cell
                end_box(builder); // the row
                frame.row_open = false;
            }
            if (frame.depth > 0)
            {
                set_error("ui::end_properties: %u group(s) left open", frame.depth);
                while (frame.depth > 0)
                {
                    frame.depth--;
                    end_box(builder);
                }
            }
            _properties_divider(builder, properties, source);
            end_box(builder); // the grid
            bool pushed = frame.pushed_control_size;
            frame = {};
            if (pushed)
            {
                pop_control_size(builder);
            }
        }

        // The chevron a group header opens and shuts with. Two strokes rather than an icon,
        // for the reason the tree's twisty is: a grid that needed an icon set registered
        // before it could show a group would be a poor grid.
        static void _property_chevron(render_buffer_t buffer, vector2_t center, float32_t size, color_t color, bool collapsed)
        {
            float32_t half = size * 0.5f;
            vector2_t arms[3] = {};
            if (collapsed)
            {
                arms[0] = {center.x - half * 0.5f, center.y - half};
                arms[1] = {center.x + half * 0.5f, center.y};
                arms[2] = {center.x - half * 0.5f, center.y + half};
            }
            else
            {
                arms[0] = {center.x - half, center.y - half * 0.5f};
                arms[1] = {center.x, center.y + half * 0.5f};
                arms[2] = {center.x + half, center.y - half * 0.5f};
            }
            add_stroke(buffer, arms, 3, {.paint = solid(color), .width = pixels(1.5f), .join = shapes::join_t::round, .cap = shapes::cap_t::round});
        }

        bool begin_property(builder_t builder, properties_t *properties, const char *label, const property_options_t &options, source_t source)
        {
            if (!properties || !properties->_frame.active)
            {
                set_error("ui::begin_property: outside begin_properties");
                return false;
            }
            _properties_frame_t &frame = properties->_frame;
            if (frame.row_open)
            {
                set_error("ui::begin_property: a row is already open");
                return false;
            }
            if (!label)
            {
                set_error("ui::begin_property: a label is required");
                return false;
            }
            frame.row_event = {};
            if (frame.filter && !_label_matches(label, frame.filter))
            {
                return false;
            }
            for (uint32_t level = 0; level < frame.depth; level++)
            {
                frame.groups[level].visible++; // a match deep in a nest keeps every group above it as well
            }

            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            float32_t glyph = metrics.font_size;
            float32_t half_gap = metrics.spacing_x * 0.5f;
            float32_t indent = frame.no_indent ? 0.0f : (float32_t)frame.depth * frame.indent_step;
            float32_t floor = options.height > 0.0f ? options.height : frame.row_height;

            // The row is a `fit` over its value with the grid's row height as its floor: a
            // control taller than a row makes the row taller in the frame it appears, and
            // nothing has to be measured back through the store and applied one frame late.
            uint64_t row_id = id(builder, label);
            box_t row = {};
            row.id = label;
            row.width = grow();
            row.height = fit(floor);
            row.direction = direction_t::row;
            row.align_y = alignment_t::center;
            row.source = source;
            if (frame.striped && (frame.row_index & 1) != 0 && tokens.table_stripe.a > 0.0f)
            {
                row.style.fill = solid(tokens.table_stripe);
            }
            frame.row_index++;
            // The row is a container item for one reason: `hovered` is geometric on a container,
            // so it is true for the pointer anywhere in the row and stays true while a scrub
            // runs - which is exactly when the revert button must not blink out of existence.
            // On the imgui engine that answer needed AllowWhenBlockedByActiveItem and was wrong
            // by default.
            item_t row_item = begin_item(builder, row, {.no_focus_ring = true, .role = role_t::group, .label = label}, source);

            // The label column. Its drag is the value's: `drag_target` re-keys the gesture onto
            // the element the control in the cell answered with, so the field's own scrub code
            // runs unchanged and there is only ever one of it. Until that answer is in - the
            // first frame a row exists - the label is not a drag source at all, so the press is
            // an ordinary one rather than a drag nobody reads.
            uint64_t cell_id = id(builder, PROPERTY_VALUE_NAME);
            uint64_t scrub = options.disabled || options.read_only ? 0 : _property_cell_scrub(builder, cell_id);
            const char *visible = _visible_label(builder, label);
            box_t column = {};
            column.id = PROPERTY_LABEL_NAME;
            column.width = fixed(frame.label_width);
            column.height = grow();
            column.direction = direction_t::row;
            column.align_y = alignment_t::center;
            column.overflow = overflow_t::clip;
            column.disabled = options.disabled;
            column.source = source;
            item_options_t taken = {};
            taken.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
            taken.drag = scrub != 0;
            taken.drag_target = scrub;
            taken.drag_threshold = PROPERTY_SCRUB_THRESHOLD;
            taken.relative_pointer = scrub != 0; // hidden and free of the window's edges, as the field's own scrub is
            taken.no_focus_ring = true;
            taken.cursor = scrub != 0 ? application::cursor_t::resize_ew : application::cursor_t::arrow;
            taken.role = role_t::none;
            taken.label = visible;
            item_t label_item = begin_item(builder, column, taken, source);

            // The modified marker: an accent strip at the row's leading edge and the label at
            // full strength instead of muted. Its width is held back whether or not the row is
            // modified, and so is the revert button's, so a label never jogs sideways as
            // either comes and goes.
            if (options.modified)
            {
                color_t accent = tokens.accent;
                if (options.disabled)
                {
                    accent.a *= _disabled_alpha();
                }
                box(builder, {.width = fixed(PROPERTY_MODIFIED_BAR), .height = grow(), .style = {.fill = solid(accent)}, .source = source}, source);
            }
            else
            {
                spacer(builder, PROPERTY_MODIFIED_BAR);
            }
            spacer(builder, half_gap + indent);
            const shapes::figure_set_t *figures = options.figures;
            if (figures && options.icon < figures->count)
            {
                color_t tint = options.disabled ? tokens.text_disabled : (options.modified ? tokens.text : tokens.text_muted);
                icon(builder, *figures, options.icon, {.size = glyph, .paint = solid(tint), .source = source}, source);
                spacer(builder, half_gap);
            }
            text(builder, visible,
                 {.truncate = pyco::text::truncate_t::end,
                  .width = grow(),
                  .style = {.text = solid(options.disabled ? tokens.text_disabled : (options.modified ? tokens.text : tokens.text_muted))},
                  .source = source},
                 source);
            if (options.modified)
            {
                spacer(builder, glyph + half_gap); // the revert button's room, reserved by the option and not by whether it is drawn
            }
            end_box(builder);
            if (options.tooltip)
            {
                tooltip(builder, options.tooltip, {}, source); // it decides the dwell itself, a forced `hovered` included
            }

            // The revert button, over the strip the label just reserved. It is declared after
            // the label, so the topmost-item rule hands it the press - the imgui engine had to
            // keep the two surfaces apart instead, because there both of them fired.
            if (options.modified && !options.disabled)
            {
                item_t revert = begin_item(builder,
                                           {.id = PROPERTY_REVERT_NAME,
                                            .width = fixed(glyph),
                                            .height = grow(),
                                            .align_x = alignment_t::center,
                                            .align_y = alignment_t::center,
                                            .position = position_t::absolute,
                                            .offset = {frame.label_width - glyph, 0.0f},
                                            .source = source},
                                           {.no_blur = true, .no_focus_ring = true, .cursor = application::cursor_t::pointer, .role = role_t::button, .label = "reset"},
                                           source);
                uint32_t index = 0;
                if ((revert.hovered || row_item.hovered || row_item.state == control_state_t::hovered) && icon_index(builtin_icons(), PROPERTY_REVERT_ICON, &index))
                {
                    icon(builder, builtin_icons(), index, {.size = glyph, .paint = solid(revert.hovered ? tokens.text : tokens.text_muted), .source = source}, source);
                }
                end_box(builder);
                if (revert.clicked)
                {
                    frame.row_event.reset = true;
                }
            }

            if (label_item.clicked)
            {
                frame.row_event.activated = true; // a drag never reports a click, so a scrub's tail is not one
            }
            if (label_item.right_clicked)
            {
                frame.row_event.context_menu = true;
            }

            spacer(builder, frame.gap);
            box_t cell = {};
            cell.id = PROPERTY_VALUE_NAME;
            cell.width = grow();
            cell.height = fit();
            cell.direction = direction_t::row;
            cell.align_y = alignment_t::center;
            cell.disabled = options.disabled;
            cell.source = source;
            begin_box(builder, cell, source);
            _mark_property_cell(builder, cell_id, row_id);
            frame.row_open = true;
            return true;
        }

        property_event_t end_property(builder_t builder, properties_t *properties)
        {
            if (!properties || !properties->_frame.active || !properties->_frame.row_open)
            {
                set_error("ui::end_property: no row is open");
                return {};
            }
            _properties_frame_t &frame = properties->_frame;
            end_box(builder); // the value cell
            end_box(builder); // the row, which is what a context menu opened after this anchors to
            property_event_t event = frame.row_event;
            frame.row_event = {};
            frame.row_open = false;
            return event;
        }

        bool begin_property_group(builder_t builder, properties_t *properties, const char *label, const property_group_options_t &options, source_t source)
        {
            if (!properties || !properties->_frame.active)
            {
                set_error("ui::begin_property_group: outside begin_properties");
                return false;
            }
            _properties_frame_t &frame = properties->_frame;
            if (frame.row_open)
            {
                set_error("ui::begin_property_group: a row is open");
                return false;
            }
            if (frame.depth >= MAXIMUM_PROPERTY_GROUPS)
            {
                set_error("ui::begin_property_group: at most %u nested groups", MAXIMUM_PROPERTY_GROUPS);
                return false;
            }
            if (!label)
            {
                set_error("ui::begin_property_group: a label is required");
                return false;
            }

            uint64_t key = hash_text(label);
            uint64_t group_id = id(builder, label);
            state_kind_t tally_kind = _property_tally_kind(builder);
            const _property_tally_t *tally = (const _property_tally_t *)state(builder, group_id, tally_kind);
            if (frame.filter)
            {
                // A group with nothing matching disappears with its rows - but only once it has
                // counted them under *this* filter. Trusting a count taken under another one is
                // how a group that filtered itself away would stay hidden for good, never
                // counting again.
                uint64_t counted = hash_text(frame.filter);
                if (tally && tally->filter == counted && tally->visible == 0)
                {
                    // Declared all the same, and empty: a while_declared entry outlives only an
                    // id that was declared, so a group that vanished without leaving its own
                    // element behind would lose the tally that hid it, count again, appear, and
                    // hide - one flicker per frame.
                    box(builder, {.id = label, .width = fixed(0.0f), .height = fixed(0.0f), .source = source}, source);
                    return false;
                }
            }

            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            float32_t glyph = metrics.font_size;
            float32_t mark = metrics.font_size * 0.5f;
            float32_t half_gap = metrics.spacing_x * 0.5f;
            // Its own level, not the level of the rows inside it: the group's frame is not
            // pushed until its header is drawn.
            float32_t indent = frame.no_indent ? 0.0f : (float32_t)frame.depth * frame.indent_step;
            const char *visible = _visible_label(builder, label);

            // The group's box is its id scope - so two groups may hold a row of the same name -
            // and it is also the element the tally lives under.
            begin_box(builder, {.id = label, .width = grow(), .height = fit(), .direction = direction_t::column, .source = source}, source);
            bool collapsed = _property_group_is_collapsed(*properties, key);

            uint64_t header_id = id(builder, PROPERTY_HEADER_NAME);
            item_t before = interaction(builder, header_id);
            box_t header = {};
            header.id = PROPERTY_HEADER_NAME;
            header.width = grow();
            header.height = fixed(frame.row_height);
            header.direction = direction_t::row;
            header.align_y = alignment_t::center;
            header.overflow = overflow_t::clip;
            header.disabled = options.disabled;
            header.source = source;
            if (!options.disabled)
            {
                color_t header_fill = _state_fill(builder, before.id, before.state, {}, tokens.surface_hovered, {});
                if (header_fill.a > 0.0f)
                {
                    header.style.fill = solid(header_fill);
                }
            }
            // A header spans both columns and so is the one thing the divider's grab strip
            // crosses. Nothing has to be done about that here: the strip is an absolute item
            // declared after every row and header, so the topmost-item rule gives it the press.
            item_t band = begin_item(builder, header,
                                     {.no_blur = true, .no_focus_ring = true, .cursor = options.disabled ? application::cursor_t::arrow : application::cursor_t::pointer, .role = role_t::button, .label = visible},
                                     source);
            color_t color = options.disabled ? tokens.text_disabled : tokens.text;
            spacer(builder, indent + half_gap);
            element_t chevron = box(builder, {.width = fixed(mark), .height = fixed(mark), .source = source}, source);
            _property_chevron(element_render(builder, chevron), {mark * 0.5f, mark * 0.5f}, mark, color, collapsed && !frame.filter);
            spacer(builder, half_gap);
            if (options.figures && options.icon < options.figures->count)
            {
                icon(builder, *options.figures, options.icon, {.size = glyph, .paint = solid(color), .source = source}, source);
                spacer(builder, half_gap);
            }
            text(builder, visible, {.truncate = pyco::text::truncate_t::end, .style = {.text = solid(color)}, .source = source}, source);
            spacer(builder); // the summary sits at the trailing edge, which is what a growing spacer says
            if (options.summary && options.summary[0] != 0)
            {
                text_muted(builder, options.summary, {.truncate = pyco::text::truncate_t::end, .source = source}, source);
            }
            spacer(builder, half_gap);
            end_box(builder);
            // In `border`, never `divider`: divider is every preset's background_recessed, and
            // a band separating two runs of rows on the page has to be visible on a light theme
            // as well - the same reason a menu's rule and a toolbar's separator use it.
            box(builder, {.width = grow(), .height = fixed(pixels(1)), .style = {.fill = solid(tokens.border)}, .source = source}, source);

            if (band.clicked && !options.disabled)
            {
                collapsed = !collapsed;
                _property_group_write_collapsed(properties, key, collapsed);
            }
            // A filter forces every group open: a match inside a collapsed one could never be
            // found otherwise. What a press wrote is still what is stored, so the grid comes
            // back to the shape it was left in once the filter clears.
            if (collapsed && !frame.filter)
            {
                end_box(builder);
                return false;
            }
            frame.groups[frame.depth].id = group_id;
            frame.groups[frame.depth].visible = 0;
            frame.depth++;
            return true;
        }

        void end_property_group(builder_t builder, properties_t *properties)
        {
            if (!properties || !properties->_frame.active || properties->_frame.depth == 0)
            {
                set_error("ui::end_property_group: no group is open");
                return;
            }
            _properties_frame_t &frame = properties->_frame;
            if (frame.row_open)
            {
                set_error("ui::end_property_group: a row was left open");
                end_box(builder); // the value cell
                end_box(builder); // the row
                frame.row_open = false;
            }
            const _property_group_t &group = frame.groups[frame.depth - 1];
            _property_tally_t counted = {};
            counted.visible = group.visible;
            counted.filter = frame.filter ? hash_text(frame.filter) : 0;
            state_kind_t kind = _property_tally_kind(builder);
            const _property_tally_t *stored = (const _property_tally_t *)state(builder, group.id, kind);
            if (!stored || stored->visible != counted.visible || stored->filter != counted.filter)
            {
                _property_tally_t *write = (_property_tally_t *)write_state(builder, group.id, kind);
                if (write)
                {
                    *write = counted;
                }
            }
            frame.depth--;
            end_box(builder); // the group
        }
    } // namespace ui
} // namespace pyco
