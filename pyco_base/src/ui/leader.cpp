// leader.cpp - the leader: a modifier tapped alone, then a key, then keys that pick a row of the app's table; and the
// hint panel the context draws while it is open (pyco_base.h, "the leader"). The tap and the keys are read in the
// frame's events, in order, by input.cpp's resolve; the panel is declared at end(), among the context's own roots.

#include "internal.h"

#include <string.h>

namespace pyco
{
    namespace ui
    {
        // ---- the table and the settings ---------------------------------------------------------------------------

        void _leader_free(_context_t *state)
        {
            _leader_state_t *leader = &state->leader;
            if (leader->rows)
            {
                pyco::free(state->allocator, leader->rows, sizeof(_leader_row_t) * leader->row_count);
            }
            if (leader->text)
            {
                pyco::free(state->allocator, leader->text, leader->text_bytes);
            }
            leader->rows = nullptr;
            leader->row_count = 0;
            leader->text = nullptr;
            leader->text_bytes = 0;
        }

        // The leader closed: what it typed forgotten, the frame told.
        static void _leader_end(_leader_state_t *leader)
        {
            if (leader->open)
            {
                leader->frame.ended = true;
            }
            leader->open = false;
            leader->typed_count = 0;
            leader->shift = 0;
            leader->shown = false;
            leader->unbound_said = false;
        }

        static void _leader_void(_leader_state_t *leader)
        {
            leader->down = false;
            leader->armed = false;
        }

        // The modifier's two keys: a flag of application::MODIFIER_*, or none.
        static bool _leader_modifier_key(uint32_t modifier, application::key_t key)
        {
            using application::key_t;
            switch (modifier)
            {
            case application::MODIFIER_SUPER:
                return key == key_t::left_super || key == key_t::right_super;
            case application::MODIFIER_CONTROL:
                return key == key_t::left_control || key == key_t::right_control;
            case application::MODIFIER_ALT:
                return key == key_t::left_alt || key == key_t::right_alt;
            case application::MODIFIER_SHIFT:
                return key == key_t::left_shift || key == key_t::right_shift;
            default:
                return false;
            }
        }

        static bool _one_flag(uint32_t flags) { return flags != 0 && (flags & (flags - 1)) == 0; }

        // A time is 0 (the default) or a finite number of seconds above it: a NaN would compare false everywhere and
        // an infinity would arm every tap.
        static bool _leader_seconds_valid(float32_t seconds) { return isfinite(seconds) && seconds >= 0.0f; }

        // Why `leader` is refused, or null.
        static const char *_leader_refusal(const leader_t &leader)
        {
            constexpr uint32_t modifiers = application::MODIFIER_SHIFT | application::MODIFIER_CONTROL | application::MODIFIER_ALT | application::MODIFIER_SUPER;
            if (leader.modifier && !_one_flag(leader.modifier))
            {
                return "one modifier is tapped, never several";
            }
            if (leader.modifier & ~modifiers)
            {
                return "a modifier no key is";
            }
            if (leader.modifier && leader.key == application::key_t::none)
            {
                return "a leader with no key after its tap";
            }
            if (!_leader_seconds_valid(leader.tap_seconds) || !_leader_seconds_valid(leader.key_seconds) || !_leader_seconds_valid(leader.hint_seconds))
            {
                return "a time below 0 or not a finite number";
            }
            if ((uint32_t)leader.place > (uint32_t)leader_place_t::bottom_left)
            {
                return "a place the panel has not";
            }
            return nullptr;
        }

        bool set_leader(context_t context, const leader_t &leader)
        {
            _context_t *state = _context(context);
            const char *reason = state ? _leader_refusal(leader) : "invalid context";
            if (reason)
            {
                set_error("ui: set_leader: %s", reason);
                return false;
            }
            _leader_state_t *held = &state->leader;
            _leader_end(held);
            _leader_void(held);
            held->settings = leader;
            held->settings.tap_seconds = leader.tap_seconds > 0.0f ? leader.tap_seconds : LEADER_TAP_SECONDS;
            held->settings.key_seconds = leader.key_seconds > 0.0f ? leader.key_seconds : LEADER_KEY_SECONDS;
            held->settings.hint_seconds = leader.hint_seconds > 0.0f ? leader.hint_seconds : LEADER_HINT_SECONDS;
            return true;
        }

        bool set_leader_area(context_t context, rectangle_t area)
        {
            _context_t *state = _context(context);
            const char *reason = !state                                                                                      ? "invalid context"
                                 : !isfinite(area.x) || !isfinite(area.y) || !isfinite(area.width) || !isfinite(area.height) ? "a field that is not a finite number"
                                 : area.width < 0.0f || area.height < 0.0f                                                   ? "a width or height below 0"
                                                                                                                             : nullptr;
            if (reason)
            {
                set_error("ui: set_leader_area: %s", reason);
                return false;
            }
            state->leader.area = area; // read where the panel is declared: an open leader stays as it is
            return true;
        }

        static uint32_t _row_keys(const leader_row_t &row)
        {
            uint32_t count = 0;
            while (count < LEADER_DEPTH && row.keys[count] != application::key_t::none)
            {
                count++;
            }
            return count;
        }

        // `prefix` (count keys, shift bits) begins `row`'s keys.
        static bool _begins(const application::key_t *prefix, uint32_t prefix_shift, uint32_t prefix_count, const application::key_t *keys, uint32_t shift, uint32_t count)
        {
            if (prefix_count > count)
            {
                return false;
            }
            for (uint32_t index = 0; index < prefix_count; index++)
            {
                if (prefix[index] != keys[index] || ((prefix_shift >> index) & 1u) != ((shift >> index) & 1u))
                {
                    return false;
                }
            }
            return true;
        }

        bool set_leader_rows(context_t context, const leader_row_t *rows, uint32_t count)
        {
            _context_t *state = _context(context);
            const char *reason = !state                ? "invalid context"
                                 : count > LEADER_ROWS ? "more rows than LEADER_ROWS"
                                 : count && !rows      ? "rows counted and none given"
                                                       : nullptr;
            uint64_t text_bytes = 0;
            for (uint32_t row_index = 0; !reason && row_index < count; row_index++)
            {
                const leader_row_t &row = rows[row_index];
                uint32_t keys = _row_keys(row);
                for (uint32_t after = keys; after < LEADER_DEPTH && !reason; after++)
                {
                    reason = row.keys[after] != application::key_t::none ? "a key after a none" : nullptr;
                }
                size_t label_length = row.label ? strnlen(row.label, LEADER_LABEL_BYTES + 1) : 0;
                reason = reason                                                                         ? reason
                         : keys == 0                                                                    ? "a row with no key"
                         : (row.shift >> keys) != 0                                                     ? "a shift bit past the row's keys"
                         : label_length == 0                                                            ? "a row with no label"
                         : label_length > LEADER_LABEL_BYTES                                            ? "a label past LEADER_LABEL_BYTES"
                         : text::utf8_valid_end({row.label, (uint32_t)label_length}, 0) != label_length ? "a label that is not UTF-8"
                                                                                                        : nullptr;
                text_bytes += label_length;
                for (uint32_t other_index = 0; !reason && other_index < count; other_index++)
                {
                    if (other_index == row_index)
                    {
                        continue;
                    }
                    const leader_row_t &other = rows[other_index];
                    uint32_t other_keys = _row_keys(other);
                    if (keys == other_keys && _begins(row.keys, row.shift, keys, other.keys, other.shift, other_keys))
                    {
                        reason = "two rows with the same keys";
                    }
                    else if (row.command && keys < other_keys && _begins(row.keys, row.shift, keys, other.keys, other.shift, other_keys))
                    {
                        reason = "a leaf whose keys begin another row's: nothing could tell them apart";
                    }
                }
                if (!reason && !row.command)
                {
                    bool extended = false;
                    for (uint32_t other_index = 0; other_index < count && !extended; other_index++)
                    {
                        const leader_row_t &other = rows[other_index];
                        uint32_t other_keys = _row_keys(other);
                        extended = other.command && other_keys > keys && _begins(row.keys, row.shift, keys, other.keys, other.shift, other_keys);
                    }
                    reason = extended ? nullptr : "a group's row that no leaf extends";
                }
            }
            if (reason)
            {
                set_error("ui: set_leader_rows: %s", reason);
                return false;
            }
            _leader_row_t *kept = count ? allocate_array<_leader_row_t>(state->allocator, count) : nullptr;
            char *text = text_bytes ? (char *)allocate(state->allocator, (size_t)text_bytes, 1) : nullptr;
            if ((count && !kept) || (text_bytes && !text))
            {
                if (kept)
                {
                    pyco::free(state->allocator, kept, sizeof(_leader_row_t) * count);
                }
                if (text)
                {
                    pyco::free(state->allocator, text, (size_t)text_bytes);
                }
                set_error("ui: set_leader_rows: the room for %u rows was refused", count);
                return false;
            }
            uint32_t at = 0;
            for (uint32_t row_index = 0; row_index < count; row_index++)
            {
                const leader_row_t &row = rows[row_index];
                _leader_row_t &made = kept[row_index];
                made = {};
                made.key_count = _row_keys(row);
                memcpy(made.keys, row.keys, sizeof(made.keys));
                made.shift = row.shift;
                made.command = row.command;
                made.label_length = (uint32_t)strlen(row.label);
                made.label_offset = at;
                memcpy(text + at, row.label, made.label_length);
                at += made.label_length;
            }
            _leader_state_t *leader = &state->leader;
            _leader_end(leader);
            _leader_free(state);
            leader->rows = kept;
            leader->row_count = count;
            leader->text = text;
            leader->text_bytes = (uint32_t)text_bytes;
            return true;
        }

        leader_state_t leader(context_t context)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                return {};
            }
            const _leader_state_t *held = &state->leader;
            leader_state_t answer = held->frame;
            answer.open = held->open;
            answer.typed_count = held->typed_count;
            answer.shift = held->shift;
            memcpy(answer.typed, held->typed, sizeof(answer.typed));
            return answer;
        }

        void end_leader(context_t context)
        {
            _context_t *state = _context(context);
            if (state)
            {
                _leader_end(&state->leader);
            }
        }

        // ---- the tap and the keys, in the frame's events ------------------------------------------------------------

        void _leader_frame_begin(_context_t *state)
        {
            leader_state_t *frame = &state->leader.frame;
            frame->began = false;
            frame->ended = false;
            frame->command = 0;
            frame->unbound = false;
        }

        void _leader_observe(_context_t *state, const application::event_t &event, const char *editing)
        {
            _leader_state_t *leader = &state->leader;
            if (!leader->settings.modifier)
            {
                return;
            }
            switch (event.type)
            {
            // Whatever comes between a tap's down and up, or between its up and the key, voids it: a chord's other key
            // or button, a scroll (Command and the wheel zoom), a pinch, a touch, the window losing the keyboard, and a
            // menu item the bar performed (its key is told to nobody: application's `menu_barred`, so the item chosen is
            // what says a key came).
            case application::event_type_t::mouse_down:
            case application::event_type_t::window_focus_lost:
                _leader_void(leader);
                _leader_end(leader); // passed on as itself: a press, or the keyboard gone, ends an open leader
                break;
            case application::event_type_t::mouse_wheel:
            case application::event_type_t::pinch_begin:
            case application::event_type_t::finger_down:
            case application::event_type_t::menu_chosen:
                _leader_void(leader);
                break;
            case application::event_type_t::text_editing:
                leader->composing = editing && editing[0];
                if (leader->composing)
                {
                    _leader_void(leader);
                    _leader_end(leader); // an input method composing: the keys are its own
                }
                break;
            case application::event_type_t::text_input:
                leader->composing = false; // committed: the preedit is over
                break;
            case application::event_type_t::key_up:
                if (leader->down && _leader_modifier_key(leader->settings.modifier, event.key))
                {
                    leader->down = false;
                    bool clean = (event.modifiers & ~leader->settings.modifier) == 0;
                    leader->armed = clean && event.time - leader->down_time <= (float64_t)leader->settings.tap_seconds;
                    leader->armed_time = event.time;
                }
                break;
            default:
                break;
            }
        }

        // A key typed while open: a step into a group, a leaf's command, or a key no row has.
        static void _leader_typed(_context_t *state, application::key_t key, bool shifted)
        {
            _leader_state_t *leader = &state->leader;
            application::key_t typed[LEADER_DEPTH + 1];
            memcpy(typed, leader->typed, sizeof(leader->typed));
            uint32_t count = leader->typed_count;
            uint32_t shift = leader->shift;
            bool room = count < LEADER_DEPTH;
            if (room)
            {
                typed[count] = key;
                shift |= shifted ? (1u << count) : 0u;
                count++;
            }
            const _leader_row_t *leaf = nullptr;
            bool group = false;
            for (uint32_t row_index = 0; room && row_index < leader->row_count; row_index++)
            {
                const _leader_row_t &row = leader->rows[row_index];
                if (!_begins(typed, shift, count, row.keys, row.shift, row.key_count))
                {
                    continue;
                }
                if (row.key_count == count && row.command)
                {
                    leaf = &row;
                }
                else if (row.key_count > count)
                {
                    group = true;
                }
            }
            leader->rest_since = state->time;
            if (leaf)
            {
                leader->frame.command = leaf->command;
                _leader_end(leader);
                return;
            }
            if (group)
            {
                memcpy(leader->typed, typed, sizeof(leader->typed));
                leader->typed_count = count;
                leader->shift = shift;
                leader->unbound_said = false;
                return;
            }
            leader->frame.unbound = true;
            leader->unbound_said = true;
            leader->unbound_key = key;
            leader->unbound_shift = shifted ? 1u : 0u;
        }

        bool _leader_key(_context_t *state, const application::event_t &event, bool blocked)
        {
            _leader_state_t *leader = &state->leader;
            const leader_t &settings = leader->settings;
            if (!settings.modifier)
            {
                return false;
            }
            blocked = blocked || leader->composing || !state->window_focused;
            application::key_t key = event.chord_key != application::key_t::none ? event.chord_key : event.key;
            if (leader->open)
            {
                // Every key is the leader's, and none types: repeats do nothing, Escape closes, Backspace steps back.
                if (event.repeat)
                {
                    return true;
                }
                if (key == application::key_t::escape)
                {
                    _leader_end(leader);
                    return true;
                }
                if (key == application::key_t::backspace)
                {
                    if (leader->typed_count)
                    {
                        leader->typed_count--;
                        leader->typed[leader->typed_count] = application::key_t::none;
                        leader->shift &= ~(1u << leader->typed_count);
                    }
                    leader->unbound_said = false;
                    leader->rest_since = state->time;
                    return true;
                }
                if (_leader_modifier_key(application::MODIFIER_SHIFT, event.key) || _leader_modifier_key(application::MODIFIER_CONTROL, event.key) ||
                    _leader_modifier_key(application::MODIFIER_ALT, event.key) || _leader_modifier_key(application::MODIFIER_SUPER, event.key))
                {
                    return true; // a modifier alone is no key of a row: it waits for the key it modifies
                }
                bool other = (event.modifiers & ~application::MODIFIER_SHIFT) != 0;
                if (other)
                {
                    leader->frame.unbound = true; // a row's keys carry Shift alone
                    leader->unbound_said = true;
                    leader->unbound_key = key;
                    leader->unbound_shift = 0;
                    return true;
                }
                _leader_typed(state, key, (event.modifiers & application::MODIFIER_SHIFT) != 0);
                return true;
            }
            if (event.repeat)
            {
                return false; // a held key's repeats void nothing and arm nothing
            }
            // The key after the tap.
            if (leader->armed && !blocked && key == settings.key && event.modifiers == 0 && event.time - leader->armed_time <= (float64_t)settings.key_seconds)
            {
                _leader_void(leader);
                leader->open = true;
                leader->typed_count = 0;
                leader->shift = 0;
                leader->shown = false;
                leader->unbound_said = false;
                leader->rest_since = state->time;
                leader->frame.began = true;
                return true;
            }
            // The tap's down - or any other key, which voids one in hand.
            bool modifier_down = _leader_modifier_key(settings.modifier, event.key) && (event.modifiers & ~settings.modifier) == 0 && !blocked;
            leader->down = modifier_down;
            leader->down_time = event.time;
            leader->armed = false;
            return false;
        }

        // ---- the hint panel ------------------------------------------------------------------------------------------

        static constexpr float32_t _HINT_WIDTH = 0.7f;  // the area's width, at most
        static constexpr float32_t _HINT_KEYCAP = 1.6f; // a keycap's least width, in the face's size

        // A key as the person's keyboard types it, Shift's character where the layout has one.
        static void _keycap(application::key_t key, bool shifted, char *buffer, size_t size)
        {
            if (!application::chord_label(key, shifted ? application::MODIFIER_SHIFT : 0, buffer, size))
            {
                snprintf(buffer, size, "?");
            }
        }

        static void _hint_row(builder_t handle, const _leader_state_t *leader, const _leader_row_t &row, uint32_t depth, bool group, const theme_t &theme)
        {
            box_t line = {};
            line.direction = direction_t::row;
            line.gap = points(theme.spacing_x);
            line.align_y = alignment_t::center;
            begin_box(handle, line);
            char cap[64];
            _keycap(row.keys[depth], ((row.shift >> depth) & 1u) != 0, cap, sizeof(cap));
            box_t keycap = {};
            keycap.padding = edges(theme.padding_x * 0.5f, theme.padding_x * 0.15f);
            keycap.width = fit(font_size(handle) * _HINT_KEYCAP, 0.0f);
            keycap.align_x = alignment_t::center;
            keycap.style.fill = solid(theme.background_recessed);
            keycap.style.corner_radius = corners(theme.corner_radius * 0.5f);
            begin_box(handle, keycap);
            text(handle, cap);
            end_box(handle);
            text_options_t label = {};
            label.truncate = pyco::text::truncate_t::end;
            if (group)
            {
                label.style.text = solid(theme.accent);
            }
            char words[LEADER_LABEL_BYTES + 8];
            snprintf(words, sizeof(words), group ? "%.*s\xE2\x80\xA6" : "%.*s", (int)row.label_length, leader->text + row.label_offset);
            text(handle, words, label);
            end_box(handle);
        }

        // The panel's area this frame: the app's, cut to the window; the window where it names none or none of it is left.
        static rectangle_t _leader_area(const _leader_state_t *leader, vector2_t window)
        {
            const rectangle_t &area = leader->area;
            float32_t left = maximum(area.x, 0.0f);
            float32_t top = maximum(area.y, 0.0f);
            float32_t right = minimum(area.x + area.width, window.x);
            float32_t bottom = minimum(area.y + area.height, window.y);
            if (!(area.width > 0.0f && area.height > 0.0f) || !(right > left && bottom > top))
            {
                return {0.0f, 0.0f, window.x, window.y};
            }
            return {left, top, right - left, bottom - top};
        }

        void _leader_declare(_builder_t *builder)
        {
            _context_t *state = builder->state;
            _leader_state_t *leader = &state->leader;
            if (!leader->open)
            {
                return;
            }
            builder_t handle = builder->self;
            float64_t due = leader->rest_since + (float64_t)leader->settings.hint_seconds;
            if (!leader->shown && !leader->unbound_said && state->time < due)
            {
                request_frame_at(handle, due); // the rest is over then: the panel shows, with no event to wake the loop
                return;
            }
            leader->shown = true;
            const theme_t &theme = state->theme;
            rectangle_t area = _leader_area(leader, frame_size(handle));

            // A popup's sheet - raised, its corners and its shadow - with an edge in `accent`: a panel that comes unasked
            // over the app's own surfaces is the one thing on them that must not blend in.
            box_t frame = {};
            frame.id = "_leader_hint";
            frame.direction = direction_t::column;
            frame.gap = points(theme.spacing_y);
            frame.padding = edges(theme.padding_x, theme.padding_x * 0.75f);
            frame.width = fit(0.0f, area.width * _HINT_WIDTH);
            frame.style.fill = solid(theme.background_raised);
            frame.style.border = solid(theme.accent);
            frame.style.border_width = pixels(1.0f);
            frame.style.corner_radius = corners(theme.corner_radius);
            if (theme.shadow.a > 0.0f)
            {
                frame.style.shadow = {.blur = points(POPUP_SHADOW_BLUR), .offset = {0.0f, POPUP_SHADOW_OFFSET}, .color = theme.shadow};
            }
            vector2_t at = {area.x + area.width * 0.5f, area.y + area.height - LEADER_HINT_MARGIN};
            alignment_t align = alignment_t::center;
            switch (leader->settings.place)
            {
            case leader_place_t::bottom_center:
                break;
            case leader_place_t::bottom_right:
                at.x = area.x + area.width - LEADER_HINT_MARGIN;
                align = alignment_t::end;
                break;
            case leader_place_t::bottom_left:
                at.x = area.x + LEADER_HINT_MARGIN;
                align = alignment_t::start;
                break;
            }
            _begin_floating(handle, frame, 0, at, true, {side_t::above, align, 0.0f}, "leader hint", {});
            _root_layer_t *layer = &builder->root_layers.data[builder->root_layers.length - 1];
            layer->kind = layer_kind_t::overlay;

            // The path typed: the leader, then each key, a group's label after its keys.
            char title[256];
            char cap[64];
            _keycap(leader->settings.key, false, cap, sizeof(cap));
            size_t written = (size_t)snprintf(title, sizeof(title), "%s", cap);
            for (uint32_t index = 0; index < leader->typed_count && written < sizeof(title); index++)
            {
                _keycap(leader->typed[index], ((leader->shift >> index) & 1u) != 0, cap, sizeof(cap));
                written += (size_t)snprintf(title + written, sizeof(title) - written, " \xE2\x80\xBA %s", cap);
            }
            for (uint32_t row_index = 0; row_index < leader->row_count && leader->typed_count; row_index++)
            {
                const _leader_row_t &row = leader->rows[row_index];
                if (!row.command && row.key_count == leader->typed_count && _begins(leader->typed, leader->shift, leader->typed_count, row.keys, row.shift, row.key_count) && written < sizeof(title))
                {
                    snprintf(title + written, sizeof(title) - written, "  %.*s", (int)row.label_length, leader->text + row.label_offset);
                }
            }
            text_options_t heading = {};
            heading.id = "title";
            heading.style.text = solid(theme.text_muted);
            heading.truncate = pyco::text::truncate_t::end;
            text(handle, title, heading);

            // The next keys: groups first, then leaves, each run by key. A group is shown once, by its first row met: its
            // own row's label where it has one, else the key alone.
            box_t list = {};
            list.id = "rows";
            list.direction = direction_t::row;
            list.wrap = true;
            list.gap = points(theme.spacing_x * 2.0f);
            begin_box(handle, list);
            uint32_t listed = 0;
            uint32_t more = 0;
            uint32_t depth = leader->typed_count;
            for (uint32_t pass = 0; pass < 2; pass++)
            {
                bool groups = pass == 0;
                for (uint32_t key_value = 0; key_value < application::KEY_COUNT; key_value++)
                {
                    for (uint32_t shifted = 0; shifted < 2; shifted++)
                    {
                        const _leader_row_t *named = nullptr;
                        bool is_group = false;
                        bool is_leaf = false;
                        for (uint32_t row_index = 0; row_index < leader->row_count; row_index++)
                        {
                            const _leader_row_t &row = leader->rows[row_index];
                            if (row.key_count <= depth || (uint32_t)row.keys[depth] != key_value || ((row.shift >> depth) & 1u) != shifted ||
                                !_begins(leader->typed, leader->shift, depth, row.keys, row.shift, row.key_count))
                            {
                                continue;
                            }
                            if (row.key_count == depth + 1 && row.command)
                            {
                                is_leaf = true;
                                named = &row;
                            }
                            else
                            {
                                is_group = true;
                                if (row.key_count == depth + 1 || !named)
                                {
                                    named = &row; // its own row's label, where it has one
                                }
                            }
                        }
                        if (!named || is_group != groups || (is_leaf && groups))
                        {
                            continue;
                        }
                        if (listed >= LEADER_HINT_ROWS)
                        {
                            more++;
                            continue;
                        }
                        listed++;
                        if (groups && named->key_count != depth + 1)
                        {
                            // no row names the group: its key alone, with the ellipsis
                            _leader_row_t bare = *named;
                            bare.label_length = 0;
                            _hint_row(handle, leader, bare, depth, true, theme);
                        }
                        else
                        {
                            _hint_row(handle, leader, *named, depth, groups, theme);
                        }
                    }
                }
            }
            end_box(handle);
            if (more)
            {
                char words[64];
                snprintf(words, sizeof(words), "and %u more", more);
                text_options_t rest = {};
                rest.id = "more";
                rest.style.text = solid(theme.text_muted);
                text(handle, words, rest);
            }
            if (leader->unbound_said)
            {
                char words[128];
                _keycap(leader->unbound_key, leader->unbound_shift != 0, cap, sizeof(cap));
                snprintf(words, sizeof(words), "%s is not bound", cap);
                text_options_t said = {};
                said.id = "unbound";
                said.style.text = solid(theme.text_muted);
                text(handle, words, said);
            }
            end_box(handle);
        }
    } // namespace ui
} // namespace pyco
