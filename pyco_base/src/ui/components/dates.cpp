// pyco_base/src/ui/components/dates.cpp - group 5's dates: the calendar and the
// four fields built on it.
//
// Two things live here. The **segment editor** is a run of parts of a date - year, month, day,
// hour, meridiem - typed and stepped in place: one focusable item holding a row of segment items,
// where the run carries the keyboard and the segments carry the presses. On imgui that had to be a
// single InvisibleButton with the segments drawn inside it and every press answered geometrically,
// because two overlapping items are never both usable there and because holding the active id cost
// `ActiveIdAllowOverlap` and a release-on-outside-click by hand. Here the segments are ordinary
// items that do not overlap, they say which one was pressed, and the run keeps the keyboard because
// `no_blur` says a press on a segment is not a press away from the field.
//
// The **calendar** is four views over one grid - days, months, years, decades - where the header
// button goes up a level and a cell comes back down, so any month of any century is three presses
// away and the arrows are never the only way to travel.

#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace ui
    {
        // ---- the segments ------------------------------------------------------------------

        enum class _segment_kind_t : uint32_t
        {
            literal = 0, // separators and quoted text: drawn, never focused
            glyph,       // an icon standing before the date it belongs to: pressed, never focused - see _segments_glyph
            weekday,     // derived from the date: drawn, never focused
            year,
            month,
            month_name, // MMM / MMMM: stepped and cycled, not typed
            day,
            hour24,
            hour12,
            minute,
            second,
            meridiem, // AM / PM
        };

        constexpr uint32_t MAXIMUM_SEGMENTS = 32; // a range is two runs of one format plus its separator, so one field's worth is not enough
        constexpr uint32_t SEGMENT_TEXT_SIZE = 24;
        constexpr uint32_t MAXIMUM_SEGMENT_VALUES = 2;

        struct _segment_t
        {
            _segment_kind_t kind;
            uint8_t run;                     // the pattern's run length, so MMM and MMMM stay apart
            uint8_t digits;                  // how many a typed segment holds
            uint8_t value_index;             // which of the editor's values this segment reads and writes: a range's two ends are one run of segments over two dates
            const shapes::figure_set_t *set; // a glyph segment's figure set, and its index in `run`
            char text[SEGMENT_TEXT_SIZE];
        };

        // One date the editor may write, with the bounds that apply to it alone. A range's ends
        // hold each other as a limit here - the same rule range_slider's two handles follow, so
        // a typed value cannot cross over any more than a picked one can.
        struct _segment_value_t
        {
            date_time_t *value;
            date_time_t minimum;
            date_time_t maximum;
            date_time_t today; // what an empty value starts from: the caller's pinned day, {} for the clock's
        };

        // "Today" wherever a field or a calendar reads it: the caller's pinned day when there is
        // one - a tool showing a simulated date, a golden image - and the clock's otherwise.
        static date_time_t _today(date_time_t pinned)
        {
            return date_time_valid(pinned) ? pinned : date_time_today();
        }

        // Seconds from the civil time now to the next local midnight, from one reading of the
        // clock - two, either side of a midnight, would ask for the one after it. Civil seconds:
        // a midnight an offset moves across is put right by the frame that comes, which asks
        // again from the time it reads.
        static float64_t _seconds_to_midnight()
        {
            date_time_t now = date_time_now_local();
            date_time_t midnight = now;
            midnight.hour = 0;
            midnight.minute = 0;
            midnight.second = 0;
            midnight.nanosecond = 0;
            midnight = date_time_add_days(midnight, 1);
            int64_t from = 0;
            int64_t to = 0;
            if (!date_time_to_epoch(now, &from) || !date_time_to_epoch(midnight, &to))
            {
                return (float64_t)INFINITY;
            }
            return (float64_t)(to - from) * 1e-9;
        }

        struct _segments_t
        {
            _segment_t items[MAXIMUM_SEGMENTS];
            uint32_t count;
        };

        static void _segments_literal(_segments_t *segments, const char *text, uint32_t value_index)
        {
            if (!text || segments->count >= MAXIMUM_SEGMENTS)
            {
                return;
            }
            _segment_t &segment = segments->items[segments->count];
            segment = {};
            segment.value_index = (uint8_t)value_index;
            uint32_t length = 0;
            while (text[length] != 0 && length + 1 < SEGMENT_TEXT_SIZE)
            {
                segment.text[length] = text[length];
                length++;
            }
            segment.text[length] = 0;
            segments->count++;
        }

        // A glyph segment: an icon inside the run, standing before the date it belongs to. A
        // range is two dates in one run, and one door at the frame's leading edge can only mark
        // the first of them - so the marker goes where the date is, and each is the door to the
        // field's calendar. The same shape the color field's channel run already has: when the
        // value is a run, its door is a segment of that run rather than a zone beside it.
        static void _segments_glyph(_segments_t *segments, const shapes::figure_set_t *set, uint32_t glyph, uint32_t value_index)
        {
            if (!set || segments->count >= MAXIMUM_SEGMENTS)
            {
                return;
            }
            _segment_t &segment = segments->items[segments->count];
            segment = {};
            segment.kind = _segment_kind_t::glyph;
            segment.value_index = (uint8_t)value_index;
            segment.set = set;
            segment.run = (uint8_t)glyph;
            segments->count++;
        }

        // The pattern, split into what is drawn. The same letters date_time_to_string takes, so
        // one format string describes both the display and the editing. It **appends**, because
        // a range is the same pattern twice over two dates with a separator between - one run of
        // segments, so the caret walks from the start's last part to the end's first with
        // nothing to special-case.
        static void _segments_append(_segments_t *segments, const char *format, uint32_t value_index)
        {
            for (const char *cursor = format; *cursor != 0 && segments->count < MAXIMUM_SEGMENTS;)
            {
                _segment_t &segment = segments->items[segments->count];
                segment = {};
                segment.value_index = (uint8_t)value_index;
                if (*cursor == '\'')
                {
                    cursor++;
                    uint32_t length = 0;
                    if (*cursor == '\'')
                    {
                        segment.text[length++] = '\'';
                        cursor++;
                    }
                    else
                    {
                        while (*cursor != 0 && *cursor != '\'' && length + 1 < SEGMENT_TEXT_SIZE)
                        {
                            segment.text[length++] = *cursor++;
                        }
                        cursor += *cursor == '\'' ? 1 : 0;
                    }
                    segment.text[length] = 0;
                    segments->count++;
                    continue;
                }
                char letter = *cursor;
                bool is_letter = (letter >= 'A' && letter <= 'Z') || (letter >= 'a' && letter <= 'z');
                if (!is_letter)
                {
                    // Separators run together, so "-" and ", " are each one segment and the
                    // caret never lands between two of them.
                    uint32_t length = 0;
                    while (*cursor != 0 && *cursor != '\'' && length + 1 < SEGMENT_TEXT_SIZE)
                    {
                        char next = *cursor;
                        if ((next >= 'A' && next <= 'Z') || (next >= 'a' && next <= 'z'))
                        {
                            break;
                        }
                        segment.text[length++] = *cursor++;
                    }
                    segment.text[length] = 0;
                    segments->count++;
                    continue;
                }
                uint32_t run = 0;
                while (cursor[run] == letter)
                {
                    run++;
                }
                cursor += run;
                segment.run = (uint8_t)run;
                switch (letter)
                {
                case 'Y':
                    segment.kind = _segment_kind_t::year;
                    segment.digits = (uint8_t)(run == 2 ? 2 : 4);
                    break;
                case 'M':
                    segment.kind = run >= 3 ? _segment_kind_t::month_name : _segment_kind_t::month;
                    segment.digits = 2;
                    break;
                case 'D':
                    segment.kind = _segment_kind_t::day;
                    segment.digits = 2;
                    break;
                case 'd':
                    segment.kind = _segment_kind_t::weekday;
                    break;
                case 'H':
                    segment.kind = _segment_kind_t::hour24;
                    segment.digits = 2;
                    break;
                case 'h':
                    segment.kind = _segment_kind_t::hour12;
                    segment.digits = 2;
                    break;
                case 'm':
                    segment.kind = _segment_kind_t::minute;
                    segment.digits = 2;
                    break;
                case 's':
                    segment.kind = _segment_kind_t::second;
                    segment.digits = 2;
                    break;
                case 'A':
                case 'a':
                    segment.kind = _segment_kind_t::meridiem;
                    break;
                default:
                    segment.kind = _segment_kind_t::literal;
                    for (uint32_t index = 0; index < run && index + 1 < SEGMENT_TEXT_SIZE; index++)
                    {
                        segment.text[index] = letter;
                    }
                    break;
                }
                segments->count++;
            }
        }

        // What each segment shows for this value. An unset value draws the pattern's own letters
        // as the placeholder ("YYYY", "MM"), which is what a date field with nothing in it looks
        // like everywhere.
        static void _segments_fill(_segments_t *segments, const _segment_value_t *values, uint32_t value_count, const date_time_names_t *names)
        {
            for (uint32_t index = 0; index < segments->count; index++)
            {
                _segment_t &segment = segments->items[index];
                if (segment.kind == _segment_kind_t::literal || segment.kind == _segment_kind_t::glyph)
                {
                    continue; // nothing of the value is in it
                }
                date_time_t value = segment.value_index < value_count ? *values[segment.value_index].value : date_time_t{};
                static const char *PLACEHOLDERS[] = {"", "", "ddd", "YYYY", "MM", "MMM", "DD", "HH", "hh", "mm", "ss", "--"};
                if (!date_time_valid(value))
                {
                    const char *placeholder = PLACEHOLDERS[(uint32_t)segment.kind];
                    uint32_t length = 0;
                    while (placeholder[length] != 0 && length + 1 < SEGMENT_TEXT_SIZE)
                    {
                        segment.text[length] = placeholder[length];
                        length++;
                    }
                    // A two-digit year placeholder is "YY", not "YYYY".
                    segment.text[segment.kind == _segment_kind_t::year ? minimum(length, (uint32_t)segment.digits) : length] = 0;
                    continue;
                }
                char pattern[8] = {};
                static const char LETTERS[] = {0, 0, 'd', 'Y', 'M', 'M', 'D', 'H', 'h', 'm', 's', 'A'};
                char letter = LETTERS[(uint32_t)segment.kind];
                for (uint32_t repeat = 0; repeat < segment.run && repeat + 1 < PYCO_COUNT_OF(pattern); repeat++)
                {
                    pattern[repeat] = letter;
                }
                date_time_to_string(segment.text, SEGMENT_TEXT_SIZE, value, pattern, names);
            }
        }

        static bool _segment_editable(_segment_kind_t kind)
        {
            return kind != _segment_kind_t::literal && kind != _segment_kind_t::glyph && kind != _segment_kind_t::weekday;
        }
        static bool _segment_typed(_segment_kind_t kind) { return _segment_editable(kind) && kind != _segment_kind_t::month_name && kind != _segment_kind_t::meridiem; }

        static int32_t _segments_step_focus(const _segments_t &segments, int32_t from, int32_t step)
        {
            for (int32_t index = from + step; index >= 0 && index < (int32_t)segments.count; index += step)
            {
                if (_segment_editable(segments.items[index].kind))
                {
                    return index;
                }
            }
            return -1;
        }

        static int32_t _segments_first_focus(const _segments_t &segments) { return _segments_step_focus(segments, -1, +1); }

        // What a segment's arrows move, and what a typed digit lands in. The value is the whole
        // date throughout - each of these reads one part of it and writes the part back - so
        // there is never a half-built date to reconcile.
        static int32_t _segment_read(const _segment_t &segment, date_time_t value)
        {
            switch (segment.kind)
            {
            case _segment_kind_t::year:
                return value.year;
            case _segment_kind_t::month:
            case _segment_kind_t::month_name:
                return value.month;
            case _segment_kind_t::day:
                return value.day;
            case _segment_kind_t::hour24:
                return value.hour;
            case _segment_kind_t::hour12:
                return value.hour % 12 == 0 ? 12 : value.hour % 12;
            case _segment_kind_t::minute:
                return value.minute;
            case _segment_kind_t::second:
                return value.second;
            case _segment_kind_t::meridiem:
                return value.hour >= 12 ? 1 : 0;
            default:
                return 0;
            }
        }

        static void _segment_range(const _segment_t &segment, date_time_t value, int32_t *low, int32_t *high)
        {
            switch (segment.kind)
            {
            case _segment_kind_t::year:
                *low = 1;
                *high = 9999;
                break;
            case _segment_kind_t::month:
            case _segment_kind_t::month_name:
                *low = 1;
                *high = 12;
                break;
            case _segment_kind_t::day:
                *low = 1;
                *high = (int32_t)maximum(days_in_month(value.year, value.month), 1u);
                break;
            case _segment_kind_t::hour24:
                *low = 0;
                *high = 23;
                break;
            case _segment_kind_t::hour12:
                *low = 1;
                *high = 12;
                break;
            case _segment_kind_t::minute:
            case _segment_kind_t::second:
                *low = 0;
                *high = 59;
                break;
            case _segment_kind_t::meridiem:
                *low = 0;
                *high = 1;
                break;
            default:
                *low = 0;
                *high = 0;
                break;
            }
        }

        static date_time_t _segment_write(const _segment_t &segment, date_time_t value, int32_t part)
        {
            date_time_t result = value;
            switch (segment.kind)
            {
            case _segment_kind_t::year:
                result.year = part;
                break;
            case _segment_kind_t::month:
            case _segment_kind_t::month_name:
                result.month = (uint8_t)clamp(part, 1, 12);
                break;
            case _segment_kind_t::day:
                result.day = (uint8_t)maximum(part, 1);
                break;
            case _segment_kind_t::hour24:
                result.hour = (uint8_t)clamp(part, 0, 23);
                break;
            case _segment_kind_t::hour12:
            {
                bool afternoon = value.hour >= 12;
                int32_t hour = clamp(part, 1, 12) % 12;
                result.hour = (uint8_t)(hour + (afternoon ? 12 : 0));
                break;
            }
            case _segment_kind_t::minute:
                result.minute = (uint8_t)clamp(part, 0, 59);
                break;
            case _segment_kind_t::second:
                result.second = (uint8_t)clamp(part, 0, 59);
                break;
            case _segment_kind_t::meridiem:
                result.hour = (uint8_t)(value.hour % 12 + (part != 0 ? 12 : 0));
                break;
            default:
                break;
            }
            // The day always follows the month it is in: setting February over the 31st leaves
            // the 28th, exactly as date_time_add_months clamps.
            result.day = (uint8_t)clamp((uint32_t)result.day, 1u, maximum(days_in_month(result.year, result.month), 1u));
            return result;
        }

        static date_time_t _segment_clamped(date_time_t working, const _segment_value_t &target)
        {
            if (date_time_valid(target.minimum) && date_time_compare(working, target.minimum) < 0)
            {
                return target.minimum;
            }
            if (date_time_valid(target.maximum) && date_time_compare(working, target.maximum) > 0)
            {
                return target.maximum;
            }
            return working;
        }

        // ---- the segment editor ------------------------------------------------------------
        //
        // One focusable item - the run - holding one item per editable segment. The run carries
        // the keyboard, an OS text input session and every chord; the segments carry the
        // presses, and because a segment asks for `no_blur` a press on one is not a press away
        // from the field. Nothing is answered geometrically and nothing overlaps.

        struct _segment_state_t
        {
            int32_t focused;                             // -1 = none
            uint32_t typed;                              // digits into the focused segment since it took the caret
            uint32_t pending;                            // the number they spell. Kept here rather than read back off the value, which clamps as it is written - a day of 0 becomes the 1st, and "07" built on that 1 came out as 17
            date_time_t reverts[MAXIMUM_SEGMENT_VALUES]; // what Escape puts back: the values the field took the keyboard with
            bool has_reverts;
        };

        static state_kind_t _segment_kind(context_t owner)
        {
            return register_state(owner, "ui.segments", sizeof(_segment_state_t), alignof(_segment_state_t), state_lifetime_t::while_declared);
        }

        // The caret moved: whatever was half-typed into the old segment is not part of the new one.
        static void _segment_move_caret(_segment_state_t *state, int32_t to)
        {
            state->focused = to;
            state->typed = 0;
            state->pending = 0;
        }

        struct _segment_edit_t
        {
            bool changed;
            bool committed;
            bool activated;
            bool deactivated;
            bool cancelled;
            bool disclosed; // a glyph segment was pressed: the field's own door, inside the run
            item_t run;
        };

        // The chords the run owns while it has the keyboard. Tab is not among them, so it leaves
        // the field as it leaves any other; Alt + arrow is the picker's, so a field whose
        // calendar is opening does not step the day it is about to be given.
        constexpr uint32_t SEGMENT_CHORD_COUNT = 10;
        static const chord_t _SEGMENT_CHORDS[SEGMENT_CHORD_COUNT] = {
            {application::key_t::left, 0},
            {application::key_t::right, 0},
            {application::key_t::up, 0},
            {application::key_t::down, 0},
            {application::key_t::home, 0},
            {application::key_t::end, 0},
            {application::key_t::backspace, 0},
            {application::key_t::delete_key, 0},
            {application::key_t::enter, 0},
            {application::key_t::keypad_enter, 0},
        };

        static _segment_edit_t _segment_editor(builder_t builder, const char *name, const _segments_t &pattern, _segment_value_t *values, uint32_t value_count,
                                               const date_time_names_t *names, bool read_only, bool disabled, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            context_t owner = context(builder);
            state_kind_t kind = _segment_kind(owner);
            _segment_edit_t edit = {};

            uint64_t run_id = id(builder, name);
            const _segment_state_t *stored = (const _segment_state_t *)state(builder, run_id, kind);
            _segment_state_t caret = stored ? *stored : _segment_state_t{};
            bool had_focus = stored != nullptr && caret.has_reverts;

            box_t run = {};
            run.id = name;
            run.width = grow();
            run.height = grow();
            run.direction = direction_t::row;
            run.align_y = alignment_t::center;
            run.overflow = overflow_t::clip; // a pattern wider than the frame stops at its edge, as a field's line does
            run.source = source;
            item_options_t options = {};
            options.focusable = !disabled;
            options.tab_stop = !disabled;
            options.no_activation_keys = true; // Enter commits here, it does not activate
            options.no_focus_ring = true;      // the frame around it draws the focused look
            options.text_input = !read_only && !disabled;
            options.cursor = application::cursor_t::text;
            options.role = role_t::text_field;
            options.label = name;
            chord_t chords[SEGMENT_CHORD_COUNT + 1];
            if (!read_only && !disabled) // the run's `focus_keys`, every frame: the frame the keyboard arrives in is routed by this one's
            {
                uint32_t chord_count = 0;
                for (; chord_count < SEGMENT_CHORD_COUNT; chord_count++)
                {
                    chords[chord_count] = _SEGMENT_CHORDS[chord_count];
                }
                // Escape only while there is something to put back, exactly as the editing
                // element declares it: an untouched field inside a dialog lets it through.
                bool edited = false;
                for (uint32_t index = 0; index < value_count && index < MAXIMUM_SEGMENT_VALUES && !edited; index++)
                {
                    edited = caret.has_reverts && date_time_compare(caret.reverts[index], *values[index].value) != 0;
                }
                if (edited)
                {
                    chords[chord_count++] = {application::key_t::escape, 0};
                }
                options.focus_keys = chords;
                options.focus_key_count = chord_count;
            }
            item_t run_item = begin_item(builder, run, options, source);
            edit.run = run_item;
            edit.activated = run_item.focus_gained;
            edit.deactivated = run_item.focus_lost;

            if (run_item.focus_gained)
            {
                // What Escape puts back, taken the moment the field takes the keyboard - the
                // same undo mark the editing element records for a text field.
                for (uint32_t index = 0; index < value_count && index < MAXIMUM_SEGMENT_VALUES; index++)
                {
                    caret.reverts[index] = *values[index].value;
                }
                caret.has_reverts = true;
                // The first part, but only when the keyboard arrived without saying where: Tab
                // and a focus request from elsewhere leave the caret unplaced (it is cleared
                // the moment the run loses focus), while a press on a part places it before
                // asking for the keyboard, and the part pressed is the part meant.
                if (caret.focused < 0)
                {
                    _segment_move_caret(&caret, _segments_first_focus(pattern));
                }
            }
            if (!run_item.focused)
            {
                edit.committed = run_item.focus_lost && had_focus;
                _segment_move_caret(&caret, -1);
                caret.has_reverts = false;
            }
            if (caret.focused >= (int32_t)pattern.count)
            {
                caret.focused = _segments_first_focus(pattern);
            }

            // The keyboard, while the run has it.
            if (run_item.focused && !read_only && !disabled && caret.focused >= 0)
            {
                for (uint32_t index = 0; index < run_item.key_count; index++)
                {
                    const key_event_t &event = run_item.keys[index];
                    if (caret.focused < 0 || caret.focused >= (int32_t)pattern.count)
                    {
                        break;
                    }
                    const _segment_t &segment = pattern.items[caret.focused];
                    if (event.key == application::key_t::left || event.key == application::key_t::right)
                    {
                        int32_t moved = _segments_step_focus(pattern, caret.focused, event.key == application::key_t::left ? -1 : +1);
                        _segment_move_caret(&caret, moved >= 0 ? moved : caret.focused);
                        continue;
                    }
                    if (event.key == application::key_t::home || event.key == application::key_t::end)
                    {
                        int32_t moved = event.key == application::key_t::home ? _segments_first_focus(pattern)
                                                                              : _segments_step_focus(pattern, (int32_t)pattern.count, -1);
                        _segment_move_caret(&caret, moved >= 0 ? moved : caret.focused);
                        continue;
                    }
                    if (event.key == application::key_t::backspace || event.key == application::key_t::delete_key)
                    {
                        // The date the caret is in, and only that one: there is no half-cleared
                        // date, but a range with one end set is an ordinary thing to have.
                        _segment_value_t &target = values[segment.value_index];
                        edit.changed = edit.changed || date_time_valid(*target.value);
                        *target.value = {};
                        caret.typed = 0;
                        caret.pending = 0;
                        continue;
                    }
                    if (event.key == application::key_t::enter || event.key == application::key_t::keypad_enter)
                    {
                        edit.committed = true;
                        continue;
                    }
                    if (event.key == application::key_t::up || event.key == application::key_t::down)
                    {
                        if (event.modifiers & application::MODIFIER_ALT)
                        {
                            continue; // the picker's chord: a field whose calendar is opening must not step the day it is about to be given
                        }
                        _segment_value_t &target = values[segment.value_index];
                        int32_t step = event.key == application::key_t::up ? +1 : -1;
                        // A field with no date yet starts at today rather than at year 1: the
                        // arrows are how an empty field is filled, and they have to land
                        // somewhere a person recognises.
                        date_time_t working = date_time_valid(*target.value) ? *target.value : _today(target.today);
                        if (date_time_valid(*target.value))
                        {
                            int32_t low = 0, high = 0;
                            _segment_range(segment, working, &low, &high);
                            int32_t part = _segment_read(segment, working) + step;
                            // Wraps within the segment, the way every stepper of a clock does -
                            // except the year, where wrapping means nothing.
                            part = segment.kind == _segment_kind_t::year ? clamp(part, low, high) : (part > high ? low : (part < low ? high : part));
                            working = _segment_write(segment, working, part);
                        }
                        working = _segment_clamped(working, target);
                        edit.changed = edit.changed || date_time_compare(working, *target.value) != 0;
                        *target.value = working;
                        caret.typed = 0;
                        caret.pending = 0;
                    }
                }

                // What was typed. Re-read the segment every character: one can complete its
                // segment and hand the caret on, and the next in the same frame belongs to the
                // new one - which, across a range's separator, may belong to the other date.
                for (const char *character = run_item.typed; character && *character; character++)
                {
                    if (caret.focused < 0 || caret.focused >= (int32_t)pattern.count)
                    {
                        break;
                    }
                    const _segment_t &current = pattern.items[caret.focused];
                    _segment_value_t &target = values[current.value_index];
                    date_time_t working = date_time_valid(*target.value) ? *target.value : _today(target.today);
                    bool wrote = false;
                    if (_segment_typed(current.kind) && *character >= '0' && *character <= '9')
                    {
                        // Digits accumulate inside the segment and it hands over when it can
                        // hold no more - so 0 9 in a month segment is September and moves on,
                        // and a third digit starts the segment again.
                        int32_t low = 0, high = 0;
                        _segment_range(current, working, &low, &high);
                        int32_t digit = *character - '0';
                        int32_t part = caret.typed > 0 ? (int32_t)caret.pending * 10 + digit : digit;
                        if (part > high)
                        {
                            part = digit; // the pair overflowed the segment, so this digit starts it again
                            caret.typed = 0;
                        }
                        caret.pending = (uint32_t)part;
                        caret.typed++;
                        // The segment hands the caret on when it is full, or when no further
                        // digit could fit inside it - 4 in a month is April, and there is
                        // nothing to wait for.
                        bool full = caret.typed >= current.digits || part * 10 > high;
                        working = _segment_write(current, working, maximum(part, low));
                        if (full)
                        {
                            caret.typed = 0;
                            caret.pending = 0;
                        }
                        wrote = true;
                    }
                    else if (current.kind == _segment_kind_t::month_name || current.kind == _segment_kind_t::meridiem)
                    {
                        // A named segment takes the letter that names it: "s" is September, "p"
                        // is PM. First match from the current one, so pressing "j" walks
                        // January, June, July.
                        const date_time_names_t *table = names ? names : date_time_names_english();
                        char letter = (char)(*character >= 'A' && *character <= 'Z' ? *character - 'A' + 'a' : *character);
                        uint32_t count = current.kind == _segment_kind_t::meridiem ? 2u : 12u;
                        int32_t from = _segment_read(current, working) - (current.kind == _segment_kind_t::meridiem ? 0 : 1);
                        for (uint32_t offset = 1; offset <= count; offset++)
                        {
                            uint32_t candidate = ((uint32_t)from + offset) % count;
                            const char *label = current.kind == _segment_kind_t::meridiem
                                                    ? (candidate == 0 ? (table->am ? table->am : "AM") : (table->pm ? table->pm : "PM"))
                                                    : (table->months[candidate] ? table->months[candidate] : date_time_names_english()->months[candidate]);
                            char first = label[0] >= 'A' && label[0] <= 'Z' ? (char)(label[0] - 'A' + 'a') : label[0];
                            if (first == letter)
                            {
                                working = _segment_write(current, working, (int32_t)candidate + (current.kind == _segment_kind_t::meridiem ? 0 : 1));
                                caret.typed = 0;
                                caret.pending = 0;
                                wrote = true;
                                break;
                            }
                        }
                    }
                    if (!wrote)
                    {
                        continue;
                    }
                    working = _segment_clamped(working, target);
                    edit.changed = edit.changed || date_time_compare(working, *target.value) != 0;
                    *target.value = working;
                    if (caret.typed == 0)
                    {
                        int32_t moved = _segments_step_focus(pattern, caret.focused, +1);
                        _segment_move_caret(&caret, moved >= 0 ? moved : caret.focused); // the last segment keeps the caret rather than losing it
                        edit.committed = true;
                    }
                }
            }

            // Escape: the values the field took the keyboard with, put back. Declared through
            // the frame's own chord list rather than here, because Escape belongs to whatever
            // layer is open over the field first.
            if (run_item.focused && !read_only && !disabled)
            {
                for (uint32_t index = 0; index < run_item.key_count; index++)
                {
                    if (run_item.keys[index].key != application::key_t::escape)
                    {
                        continue;
                    }
                    for (uint32_t value_index = 0; value_index < value_count && value_index < MAXIMUM_SEGMENT_VALUES; value_index++)
                    {
                        *values[value_index].value = caret.reverts[value_index];
                    }
                    edit.cancelled = true;
                    edit.changed = true;
                    focus(builder, 0);
                }
            }

            // Drawn from the value as it now stands, so a keystroke shows on its own frame
            // rather than the next one.
            _segments_t drawn = pattern;
            _segments_fill(&drawn, values, value_count, names);
            for (uint32_t index = 0; index < drawn.count; index++)
            {
                const _segment_t &segment = drawn.items[index];
                bool has_caret = run_item.focused && (int32_t)index == caret.focused && !disabled;
                bool placeholder = segment.value_index >= value_count || !date_time_valid(*values[segment.value_index].value);
                color_t color = has_caret ? tokens.text_on_accent : (disabled ? tokens.text_disabled : (placeholder ? tokens.text_muted : tokens.text));
                if (segment.kind == _segment_kind_t::glyph)
                {
                    // A door, so it answers the pointer the way the leading zone of a single date
                    // field does - `text` under it, `text_muted` at rest - and it is an item of
                    // its own rather than part of the run's hit area. `no_blur`: it acts on the
                    // field it stands in, so the keyboard stays wherever it already was.
                    float32_t square = metrics.font_size;
                    box_t mark = {};
                    mark.id = "glyph";
                    mark.key = index + 1;
                    mark.padding = {points(0.0f), points(0.0f), points(metrics.spacing_x * 0.5f), points(0.0f)}; // room between the mark and the date it stands before
                    mark.align_y = alignment_t::center;
                    mark.disabled = disabled;
                    mark.source = source;
                    item_t marked = begin_item(builder, mark, {.no_blur = true, .cursor = application::cursor_t::pointer, .no_focus_ring = true, .role = role_t::button, .label = "calendar"}, source);
                    color_t tint = disabled ? tokens.text_disabled : (marked.state == control_state_t::normal ? tokens.text_muted : tokens.text);
                    icon(builder, *segment.set, segment.run, {.size = square, .paint = solid(tint), .id = "icon", .source = source}, source);
                    end_box(builder);
                    edit.disclosed = edit.disclosed || marked.clicked;
                    continue;
                }
                if (!_segment_editable(segment.kind))
                {
                    text(builder, segment.text, {.style = {.text = solid(color)}, .source = source}, source);
                    continue;
                }
                // A part the caret can land on is an item: it says which one was pressed, and
                // `no_blur` is what makes that press the field's rather than a press away from
                // it. The focused one is a filled block, not a thin bar, because what the next
                // digit replaces is a whole segment - and it is `accent` with the text
                // inverted, the pair the calendar's selected day uses and the one a theme has
                // to keep legible by construction. `selection` is a text selection's tint, and
                // three of the dark presets set it within a dozen values of the field surface.
                box_t part = {};
                part.key = index + 1;
                part.padding = edges(0.5f, 0.0f); // just enough that the caret block is not flush against its digits
                part.align_y = alignment_t::center;
                part.style.corner_radius = corners(minimum(metrics.corner_radius, 3.0f));
                part.style.fill = has_caret ? solid(tokens.accent) : paint_t{};
                part.style.text = solid(color);
                part.disabled = disabled;
                part.source = source;
                item_t pressed = begin_item(builder, part, {.no_blur = true, .cursor = application::cursor_t::text, .no_focus_ring = true, .role = role_t::text}, source);
                text(builder, segment.text, {.source = source}, source);
                end_box(builder);
                if (pressed.pressed && !disabled)
                {
                    _segment_move_caret(&caret, (int32_t)index);
                    // At the press and not at the end of the gesture, as a part that only hands the
                    // keyboard on does: the press places the caret, and the caret is the
                    // keyboard's.
                    focus(builder, run_id, focus_reason_t::pointer); // a press on a part: no ring
                }
            }
            end_box(builder);

            bool moved = !stored || stored->focused != caret.focused || stored->typed != caret.typed || stored->pending != caret.pending ||
                         stored->has_reverts != caret.has_reverts;
            for (uint32_t index = 0; index < MAXIMUM_SEGMENT_VALUES && !moved; index++)
            {
                moved = date_time_compare(stored->reverts[index], caret.reverts[index]) != 0;
            }
            if (moved)
            {
                _segment_state_t *write = (_segment_state_t *)write_state(builder, run_id, kind);
                if (write)
                {
                    *write = caret;
                }
            }
            return edit;
        }

        // ---- the calendar -------------------------------------------------------------------
        //
        // Four views over one grid. The header button goes up a level and a cell comes back
        // down, so any month of any century is three presses away and `<` `>` are never the only
        // way to travel. `minimum` / `maximum` bound every level; the per-day callback is asked
        // only in the day view, because a month holding one available day has to stay reachable
        // and asking the callback 31 times to find that out would be both slow and wrong at the
        // edges.
        //
        // The grid is a **wrapping row**: seven day cells to a line (eight with a week number),
        // twelve zoomed-out cells three to a line. There are no row boxes and no positions - the
        // solver breaks the lines, which is what removes the whole of the imgui version's cell
        // arithmetic.

        constexpr uint32_t CALENDAR_COLUMNS = 7;
        constexpr uint32_t CALENDAR_ROWS = 6; // a month never needs more, and a fixed six stops the grid resizing as it is paged
        constexpr float32_t CALENDAR_CELL_FACTOR = 1.15f;
        constexpr float32_t CALENDAR_RANGE_ALPHA = 0.22f;
        constexpr float32_t CALENDAR_MARK_RADIUS = 1.75f;
        constexpr uint64_t CALENDAR_WEEK_KEY = 1000; // week-number cells, keyed clear of the days

        struct _calendar_state_t
        {
            calendar_view_t view;
            int32_t year;
            uint8_t month; // the page being shown; the day is never part of the page
            bool opened;   // it has been drawn before, so `initial_view` is spent
        };

        static state_kind_t _calendar_kind(context_t owner)
        {
            return register_state(owner, "ui.calendar", sizeof(_calendar_state_t), alignof(_calendar_state_t), state_lifetime_t::while_declared);
        }

        // Whether a day, a month, a year or a decade has anything inside the bounds. One test
        // for every level: a cell is reachable when the span it stands for overlaps the range.
        static bool _span_allowed(date_time_t first, date_time_t last, date_time_t minimum_allowed, date_time_t maximum_allowed)
        {
            if (date_time_valid(minimum_allowed) && date_time_compare(last, minimum_allowed) < 0)
            {
                return false;
            }
            if (date_time_valid(maximum_allowed) && date_time_compare(first, maximum_allowed) > 0)
            {
                return false;
            }
            return true;
        }

        static bool _day_allowed(date_time_t day, date_time_t minimum_allowed, date_time_t maximum_allowed)
        {
            date_time_t start = day;
            start.hour = 0;
            start.minute = 0;
            start.second = 0;
            start.nanosecond = 0;
            date_time_t end = start;
            end.hour = 23;
            end.minute = 59;
            end.second = 59;
            end.nanosecond = 999999999u;
            return _span_allowed(start, end, minimum_allowed, maximum_allowed);
        }

        static bool _same_day(date_time_t first, date_time_t second)
        {
            return date_time_valid(first) && date_time_valid(second) && first.year == second.year && first.month == second.month && first.day == second.day;
        }

        // One cell of any view: the same face, so a month button and a day cell read as the same
        // control at different zooms.
        struct _calendar_cell_t
        {
            bool pressed;
            bool hovered;
        };

        static _calendar_cell_t _calendar_cell(builder_t builder, uint64_t key, float32_t width, float32_t height, const char *label, bool selected,
                                               bool in_range, bool today, bool disabled, bool muted, color_t mark, source_t source)
        {
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            box_t cell = {};
            // Named by what it says and keyed by where it is: the name is what the inspector
            // and a test call it, and the key is the identity - a six-week grid can hold the
            // 1st of two different months, so the number alone is not unique.
            cell.id = label;
            cell.key = key;
            cell.width = fixed(width);
            cell.height = fixed(height);
            cell.align_x = alignment_t::center;
            cell.align_y = alignment_t::center;
            cell.disabled = disabled;
            cell.source = source;
            item_t probe = interaction(builder, cell);
            bool hovered = probe.hovered && !disabled;
            if (selected)
            {
                cell.style.fill = solid(tokens.accent);
                cell.style.corner_radius = corners(metrics.corner_radius);
            }
            else if (hovered)
            {
                cell.style.fill = solid(tokens.surface_hovered);
                cell.style.corner_radius = corners(metrics.corner_radius);
            }
            if (today && !selected)
            {
                cell.style.border = solid(tokens.accent);
                cell.style.border_width = points(maximum(metrics.border_width, 1.0f));
                cell.style.corner_radius = corners(metrics.corner_radius);
            }
            color_t color = selected ? tokens.text_on_accent : (disabled ? tokens.text_disabled : (muted ? tokens.text_muted : tokens.text));
            cell.style.text = solid(color);
            item_t taken = begin_item(builder, cell,
                                      {.cursor = disabled ? application::cursor_t::arrow : application::cursor_t::pointer, .role = role_t::button, .label = label},
                                      source);
            if (in_range && !selected)
            {
                // The span behind the ends, square-edged and drawn under the number so that
                // consecutive days join into one band with no seam between them.
                render_buffer_t buffer = element_render(builder, taken.element);
                add_rect(buffer, {0.0f, 0.0f, width, height}, {.fill = solid(_fade(tokens.accent, CALENDAR_RANGE_ALPHA))});
            }
            text(builder, label, {.source = source}, source);
            if (mark.a > 0.0f)
            {
                render_buffer_t buffer = element_render(builder, taken.element);
                float32_t radius = CALENDAR_MARK_RADIUS;
                add_rect(buffer, {width * 0.5f - radius, height - radius * 3.0f, radius * 2.0f, radius * 2.0f},
                         {.fill = solid(selected ? tokens.text_on_accent : mark), .corner_radius = pill()});
            }
            end_box(builder);
            _calendar_cell_t result = {};
            result.pressed = taken.activated && !disabled;
            result.hovered = hovered;
            return result;
        }

        // The strip a calendar is navigated with: `<`, the page's name (which zooms out), `>`.
        struct _calendar_header_t
        {
            bool previous;
            bool next;
            bool zoom_out;
        };

        static _calendar_header_t _calendar_header(builder_t builder, const char *title, bool previous_allowed, bool next_allowed, bool can_zoom_out,
                                                   source_t source)
        {
            _calendar_header_t header = {};
            begin_box(builder, {.id = "header", .width = grow(), .direction = direction_t::row, .align_y = alignment_t::center, .source = source}, source);
            uint32_t left = 0;
            uint32_t right = 0;
            icon_index(builtin_icons(), "chevron-left", &left);
            icon_index(builtin_icons(), "chevron-right", &right);
            header.previous = icon_button(builder, builtin_icons(), left, "##previous", {.kind = button_kind_t::ghost, .disabled = !previous_allowed}, source);
            spacer(builder);
            header.zoom_out = button(builder, title, {.kind = button_kind_t::ghost, .disabled = !can_zoom_out}, source) && can_zoom_out;
            spacer(builder);
            header.next = icon_button(builder, builtin_icons(), right, "##next", {.kind = button_kind_t::ghost, .disabled = !next_allowed}, source);
            end_box(builder);
            return header;
        }

        bool calendar(builder_t builder, const char *label, date_time_t *value, const calendar_options_t &options, source_t source)
        {
            if (!value)
            {
                set_error("ui::calendar: a date is required");
                return false;
            }
            // The option, where set, wins - `box_t::source`'s rule, and every field's. It was read by
            // nothing here.
            source = options.source.file ? options.source : source;
            const theme_t &tokens = theme(builder);
            _metrics_t metrics = _metrics(builder);
            context_t owner = context(builder);
            state_kind_t kind = _calendar_kind(owner);
            const date_time_names_t *names = options.names ? options.names : date_time_names_english();
            uint32_t month_count = maximum(options.months, 1u);
            float32_t cell = metrics.control_height * CALENDAR_CELL_FACTOR;
            uint32_t columns = CALENDAR_COLUMNS + (options.week_numbers ? 1u : 0u);
            float32_t grid_width = cell * (float32_t)columns;
            date_time_t today = _today(options.today);
            bool picked = false;

            uint64_t control = id(builder, label);
            const _calendar_state_t *stored = (const _calendar_state_t *)state(builder, control, kind);
            _calendar_state_t page = {};
            if (stored && stored->opened)
            {
                page = *stored;
            }
            else
            {
                date_time_t anchor = date_time_valid(*value) ? *value : today;
                page.view = options.initial_view;
                page.year = anchor.year;
                page.month = anchor.month;
                page.opened = true;
            }
            // **The clock's today changes at midnight, and asks for the frame it changes in**
            // - where this calendar draws something that reads it: the marker,
            // in the days view, and the Today button, which today may enable or not. No input
            // comes with a day. A pinned today never changes, and a calendar that shows the
            // months of a year and has no button reads it nowhere and asks for nothing.
            bool reads_today = (page.view == calendar_view_t::days && !options.no_today_marker) || options.today_button;
            if (!date_time_valid(options.today) && reads_today)
            {
                // By seconds and never late: the civil clock is another clock than the frame's, so
                // no time of the frame clock is midnight exactly - narrowed toward now, the door's
                // sum toward now too, and a frame that still finds the old day asks again.
                float64_t until = _seconds_to_midnight();
                float32_t seconds = (float32_t)until;
                request_frame(builder, (float64_t)seconds > until ? nextafterf(seconds, 0.0f) : seconds, source);
            }

            // The title, and what `<` `>` would move to - asked before anything is declared, so
            // the arrows can be disabled on the frame they run out of range rather than after.
            const char *title = "";
            int32_t decade_start = (page.year / 10) * 10;
            int32_t century_start = (page.year / 100) * 100;
            date_time_t before_page = {};
            date_time_t after_page = {};
            switch (page.view)
            {
            case calendar_view_t::days:
            {
                date_time_t first = date(page.year, page.month, 1);
                if (month_count > 1)
                {
                    // The run's title names the whole span, since each grid already names its
                    // own month underneath it.
                    char from[32] = {};
                    char to[32] = {};
                    date_time_to_string(from, sizeof(from), first, "MMM YYYY", names);
                    date_time_to_string(to, sizeof(to), date_time_add_months(first, (int32_t)month_count - 1), "MMM YYYY", names);
                    title = format(builder, "%s \xe2\x80\x93 %s", from, to);
                }
                else
                {
                    char whole[32] = {};
                    date_time_to_string(whole, sizeof(whole), first, "MMMM YYYY", names);
                    title = format(builder, "%s", whole);
                }
                before_page = date_time_add_months(first, -(int32_t)month_count);
                after_page = date_time_add_months(first, (int32_t)month_count);
                break;
            }
            case calendar_view_t::months:
                title = format(builder, "%d", page.year);
                before_page = date(page.year - 1, 12, 31);
                after_page = date(page.year + 1, 1, 1);
                break;
            case calendar_view_t::years:
                title = format(builder, "%d \xe2\x80\x93 %d", decade_start, decade_start + 9);
                before_page = date(decade_start - 1, 12, 31);
                after_page = date(decade_start + 10, 1, 1);
                break;
            case calendar_view_t::decades:
            default:
                title = format(builder, "%d \xe2\x80\x93 %d", century_start, century_start + 99);
                before_page = date(century_start - 1, 12, 31);
                after_page = date(century_start + 100, 1, 1);
                break;
            }
            bool previous_allowed = _span_allowed(before_page, before_page, options.minimum, options.maximum);
            bool next_allowed = _span_allowed(after_page, after_page, options.minimum, options.maximum);

            begin_box(builder,
                      {.id = label,
                       .width = options.width > 0.0f ? fixed(options.width) : fit(),
                       .gap = points(metrics.spacing_y),
                       .style = {.text = solid(tokens.text)},
                       .source = source},
                      source);
            _calendar_header_t header = _calendar_header(builder, title, previous_allowed, next_allowed, page.view != calendar_view_t::decades, source);
            if (header.zoom_out && page.view != calendar_view_t::decades)
            {
                page.view = (calendar_view_t)((uint32_t)page.view + 1);
            }
            if (header.previous || header.next)
            {
                int32_t direction = header.next ? +1 : -1;
                switch (page.view)
                {
                case calendar_view_t::days:
                {
                    date_time_t stepped = date_time_add_months(date(page.year, page.month, 1), direction * (int32_t)month_count);
                    page.year = stepped.year;
                    page.month = stepped.month;
                    break;
                }
                case calendar_view_t::months:
                    page.year += direction;
                    break;
                case calendar_view_t::years:
                    page.year = decade_start + direction * 10;
                    break;
                case calendar_view_t::decades:
                default:
                    page.year = century_start + direction * 100;
                    break;
                }
            }

            if (page.view == calendar_view_t::days)
            {
                begin_box(builder, {.id = "grids", .direction = direction_t::row, .gap = points(metrics.spacing_x * 2.0f), .source = source}, source);
                for (uint32_t month_index = 0; month_index < month_count; month_index++)
                {
                    date_time_t month_page = date_time_add_months(date(page.year, page.month, 1), (int32_t)month_index);
                    begin_box(builder, {.key = month_index + 1, .gap = points(metrics.spacing_y * 0.5f), .align_x = alignment_t::center, .source = source}, source);
                    if (month_count > 1)
                    {
                        char caption[32] = {};
                        date_time_to_string(caption, sizeof(caption), month_page, "MMMM YYYY", names);
                        text(builder, caption, {.source = source}, source);
                    }
                    begin_box(builder, {.id = "heads", .direction = direction_t::row, .source = source}, source);
                    if (options.week_numbers)
                    {
                        spacer(builder, cell);
                    }
                    for (uint32_t column = 0; column < CALENDAR_COLUMNS; column++)
                    {
                        uint32_t weekday = ((uint32_t)options.week_start + column) % 7u;
                        text(builder, names->weekdays_narrow[weekday],
                             {.align = pyco::text::align_t::center, .width = fixed(cell), .style = {.text = solid(tokens.text_muted)}, .source = source}, source);
                    }
                    end_box(builder);

                    // The grid starts on the week the 1st falls in, so the columns line up
                    // whatever weekday the month begins on.
                    date_time_t first = date(month_page.year, month_page.month, 1);
                    int32_t lead = (int32_t)(((uint32_t)day_of_week(first) + 7u - (uint32_t)options.week_start) % 7u);
                    date_time_t start_day = date_time_add_days(first, -lead);

                    // The hovered day, before any cell is declared: the range preview lights
                    // every cell from the start to it, including cells that come *first* in
                    // declaration order. Asked through interaction(), which answers from the
                    // resolve, so nothing has to be kept from last frame.
                    uint64_t grid = child_id(child_id(control, nullptr, month_index + 1), "grid");
                    date_time_t hovered = {};
                    if (options.range_preview && date_time_valid(options.range_start) && !date_time_valid(options.range_end))
                    {
                        for (uint32_t index = 0; index < CALENDAR_ROWS * CALENDAR_COLUMNS; index++)
                        {
                            date_time_t at = date_time_add_days(start_day, (int32_t)index);
                            if (interaction(builder, child_id(grid, format(builder, "%u", (uint32_t)at.day), index + 1)).hovered)
                            {
                                hovered = at;
                                break;
                            }
                        }
                    }
                    date_time_t span_start = options.range_start;
                    date_time_t span_end = date_time_valid(options.range_end) ? options.range_end : hovered;
                    if (date_time_valid(span_start) && date_time_valid(span_end) && date_time_compare(span_end, span_start) < 0)
                    {
                        date_time_t swapped = span_start; // dragging backwards previews the same span
                        span_start = span_end;
                        span_end = swapped;
                    }

                    // One wrapping row: seven cells to a line, eight with a week number. The
                    // solver breaks the lines, so there are no rows to place and no arithmetic.
                    begin_box(builder, {.id = "grid", .width = fixed(grid_width), .direction = direction_t::row, .wrap = true, .source = source}, source);
                    date_time_t cursor_day = start_day;
                    for (uint32_t row = 0; row < CALENDAR_ROWS; row++)
                    {
                        if (options.week_numbers)
                        {
                            const char *week_text = format(builder, "%u", iso_week_of_year(cursor_day));
                            box_t week = {};
                            week.key = CALENDAR_WEEK_KEY + row;
                            week.width = fixed(cell);
                            week.height = fixed(cell);
                            week.align_x = alignment_t::center;
                            week.align_y = alignment_t::center;
                            week.style.text = solid(tokens.text_disabled);
                            week.source = source;
                            begin_box(builder, week, source);
                            text(builder, week_text, {.source = source}, source);
                            end_box(builder);
                        }
                        for (uint32_t column = 0; column < CALENDAR_COLUMNS; column++)
                        {
                            uint32_t index = row * CALENDAR_COLUMNS + column;
                            bool outside = cursor_day.month != month_page.month || cursor_day.year != month_page.year;
                            if (!outside || options.adjacent_days)
                            {
                                calendar_day_t day_info = {};
                                day_info.disabled = !_day_allowed(cursor_day, options.minimum, options.maximum);
                                if (!day_info.disabled && options.day)
                                {
                                    options.day(options.user_data, cursor_day, &day_info);
                                }
                                // Both ends of a range read as ends: the picker's own value is
                                // only ever one of them, and a span with one solid end looks
                                // like a half-made selection.
                                bool selected = _same_day(cursor_day, *value) || _same_day(cursor_day, options.range_start) || _same_day(cursor_day, options.range_end);
                                bool in_range = date_time_valid(span_start) && date_time_valid(span_end) && date_time_compare(cursor_day, span_start) >= 0 &&
                                                date_time_compare(cursor_day, date_time_add_days(span_end, 1)) < 0;
                                _calendar_cell_t drawn =
                                    _calendar_cell(builder, index + 1, cell, cell, format(builder, "%u", (uint32_t)cursor_day.day), selected, in_range,
                                                   !options.no_today_marker && _same_day(cursor_day, today), day_info.disabled || options.read_only, outside,
                                                   day_info.mark, source);
                                if (drawn.pressed && !options.read_only)
                                {
                                    // The time of day survives: a calendar behind a datetime
                                    // field must not reset the clock every time a day is picked.
                                    date_time_t result = *value;
                                    result.year = cursor_day.year;
                                    result.month = cursor_day.month;
                                    result.day = cursor_day.day;
                                    *value = date_time_valid(result) ? result : cursor_day;
                                    picked = true;
                                    page.year = cursor_day.year;
                                    page.month = cursor_day.month;
                                }
                            }
                            else
                            {
                                spacer(builder, cell); // a blank keeps the column, so the grid never reflows
                            }
                            cursor_day = date_time_add_days(cursor_day, 1);
                        }
                    }
                    end_box(builder); // grid
                    end_box(builder); // this month
                }
                end_box(builder); // grids
            }
            else
            {
                // Months, years and decades all lay out as four lines of three, so one loop
                // draws every zoomed-out view and the only difference is what a cell says.
                float32_t wide = (grid_width * (float32_t)month_count) / 3.0f;
                begin_box(builder, {.id = "zoom", .width = fixed(wide * 3.0f), .direction = direction_t::row, .wrap = true, .source = source}, source);
                for (uint32_t index = 0; index < 12; index++)
                {
                    const char *label_text = "";
                    date_time_t cell_first = {};
                    date_time_t cell_last = {};
                    int32_t cell_year = page.year;
                    uint32_t cell_month = 1;
                    bool muted = false;
                    if (page.view == calendar_view_t::months)
                    {
                        cell_month = index + 1;
                        cell_first = date(page.year, cell_month, 1);
                        cell_last = date(page.year, cell_month, days_in_month(page.year, cell_month));
                        label_text = names->months_short[index];
                    }
                    else if (page.view == calendar_view_t::years)
                    {
                        // Twelve cells over a ten-year decade, so the years either side are
                        // there too - muted, and picking one pages to its decade.
                        cell_year = decade_start - 1 + (int32_t)index;
                        muted = cell_year < decade_start || cell_year > decade_start + 9;
                        cell_first = date(cell_year, 1, 1);
                        cell_last = date(cell_year, 12, 31);
                        label_text = format(builder, "%d", cell_year);
                    }
                    else
                    {
                        cell_year = century_start - 10 + (int32_t)index * 10;
                        muted = cell_year < century_start || cell_year > century_start + 90;
                        cell_first = date(cell_year, 1, 1);
                        cell_last = date(cell_year + 9, 12, 31);
                        label_text = format(builder, "%d", cell_year);
                    }
                    bool allowed = _span_allowed(cell_first, cell_last, options.minimum, options.maximum);
                    bool selected = date_time_valid(*value) && (page.view == calendar_view_t::months  ? value->year == page.year && value->month == cell_month
                                                                : page.view == calendar_view_t::years ? value->year == cell_year
                                                                                                      : value->year >= cell_year && value->year <= cell_year + 9);
                    _calendar_cell_t drawn = _calendar_cell(builder, index + 1, wide, cell, label_text, selected, false, false,
                                                            !allowed || options.read_only, muted, color_t{}, source);
                    if (drawn.pressed)
                    {
                        // Picking a cell zooms back in on it, which is the other half of the
                        // three-press rule.
                        page.year = cell_year;
                        page.month = page.view == calendar_view_t::months ? (uint8_t)cell_month : page.month;
                        page.view = (calendar_view_t)((uint32_t)page.view - 1);
                    }
                }
                end_box(builder); // zoom
            }

            if (options.today_button)
            {
                bool allowed = _day_allowed(today, options.minimum, options.maximum) && !options.read_only;
                if (button(builder, "Today", {.kind = button_kind_t::ghost, .width = grid_width * (float32_t)month_count, .disabled = !allowed}, source))
                {
                    date_time_t result = *value;
                    result.year = today.year;
                    result.month = today.month;
                    result.day = today.day;
                    *value = date_time_valid(result) ? result : today;
                    page.view = calendar_view_t::days;
                    page.year = today.year;
                    page.month = today.month;
                    picked = true;
                }
            }
            end_box(builder);

            if (!stored || stored->view != page.view || stored->year != page.year || stored->month != page.month || !stored->opened)
            {
                _calendar_state_t *write = (_calendar_state_t *)write_state(builder, control, kind);
                if (write)
                {
                    *write = page;
                }
            }
            return picked;
        }

        // ---- the fields ----------------------------------------------------------------------
        //
        // The field frame, the segment run inside it, and a layer behind the **leading glyph** -
        // the calendar for a date, a clock for a time. The glyph is the door for the same reason
        // a color field's swatch is: it is a picture of what is being chosen, it sits where the
        // eye already is, and a chevron at the other end would be a second way into one layer
        // paid for out of the value's width - which a run of fixed-width segments has none of to
        // spare. The layer is opened the way a combo field's list is (`layer_focus_t::leave`), so
        // the segments keep the keyboard while it is up, and Alt + arrow opens it from the
        // keyboard without the arrows stepping the segment they would otherwise step.

        constexpr const char *DATE_FORMAT_DEFAULT = "YYYY-MM-DD";
        constexpr const char *RANGE_SEPARATOR_DEFAULT = " \xe2\x80\x93 "; // an en dash with room either side
        constexpr uint32_t TIME_LIST_MAXIMUM = 24 * 60;                   // one row per minute of the day, at worst
        constexpr float32_t DATETIME_DATE_WIDTH = 154.0f;                 // what "YYYY-MM-DD" and its calendar glyph take
        constexpr float32_t DATETIME_TIME_WIDTH = 122.0f;                 // "hh:mm AM" and its clock
        constexpr float32_t DATETIME_TIME_SECONDS_WIDTH = 150.0f;         // with the seconds segment

        // Every field here shares this: the frame, the run, the leading glyph that opens the
        // layer, and the event. What differs is the pattern, the bounds and what goes in it.
        struct _date_field_t
        {
            _field_t field;
            _segment_edit_t edit;
            _field_result_t trailing;
            uint64_t layer;
            bool open;
        };

        static _date_field_t _date_frame(builder_t builder, const char *label, const _segments_t &pattern, _segment_value_t *values, uint32_t value_count,
                                         const date_time_names_t *names, float32_t width, const _field_decorations_t &decorations, bool has_layer,
                                         bool auto_focus, bool focus_now, source_t source)
        {
            _date_field_t result = {};
            uint64_t control = id(builder, label);
            result.layer = child_id(control, "picker");
            result.open = is_open(builder, result.layer);
            // A date field keeps the programmer's form: named by its label (left for later).
            result.field = _field_begin(builder, _label(builder, label, nullptr), width, 0.0f, decorations, source);
            bool dimmed = result.field.state == control_state_t::disabled;
            result.edit = _segment_editor(builder, "value", pattern, values, value_count, names, decorations.read_only, dimmed, source);
            result.trailing = _field_end(builder, result.field, decorations, source);
            // the run takes the keyboard as the field appears, where it asked to: its caret on its first part
            _field_auto_focus(builder, result.field.value_id, auto_focus, focus_now, dimmed);

            // Alt + Down and Alt + Up open and close it from the keyboard - the chord the
            // segment editor deliberately does not take, so the day is not stepped as the
            // calendar comes up.
            bool pressed = result.field.leading_disclosed || result.edit.disclosed || result.trailing.disclosed;
            bool toggle = pressed;
            for (uint32_t index = 0; index < result.edit.run.key_count && has_layer; index++)
            {
                const key_event_t &event = result.edit.run.keys[index];
                bool arrow = event.key == application::key_t::down || event.key == application::key_t::up;
                toggle = toggle || (arrow && (event.modifiers & application::MODIFIER_ALT) != 0);
            }
            if (has_layer && toggle && !decorations.disabled)
            {
                if (result.open)
                {
                    close(builder, result.layer);
                }
                else
                {
                    open(builder, result.layer,
                         {.kind = layer_kind_t::popup, .anchor_id = result.field.surface.id, .placement = {.gap = POPUP_GAP}, .focus = layer_focus_t::leave});
                    // The picker and the segments come up together, whichever opened them. The
                    // glyph is a press when it is a press, and Alt+Down is a key: the ring
                    // follows whichever it was.
                    focus(builder, child_id(control, "value"), pressed ? focus_reason_t::pointer : focus_reason_t::keyboard);
                }
            }
            if (result.edit.deactivated || result.edit.cancelled)
            {
                if (is_open(builder, result.layer))
                {
                    close(builder, result.layer); // the keyboard left the field; its picker is not a control of its own
                }
            }
            return result;
        }

        field_event_t date_field(builder_t builder, const char *label, date_time_t *value, const date_field_options_t &options, source_t source)
        {
            field_event_t event = {};
            if (!value)
            {
                set_error("ui::date_field: a date is required");
                return event;
            }
            // The option, where set, wins - `box_t::source`'s rule, and every field's. It was read by
            // nothing here.
            source = options.source.file ? options.source : source;
            const date_time_names_t *names = options.names ? options.names : date_time_names_english();
            _segments_t pattern = {};
            _segments_append(&pattern, options.format ? options.format : DATE_FORMAT_DEFAULT, 0);
            _segment_value_t values[1] = {{value, options.minimum, options.maximum, options.today}};

            _field_decorations_t decorations = {};
            // The calendar glyph is the **door**, so a field with no calendar behind it draws
            // none: a mark that opens nothing is a mark that lies about what a press does, and
            // it would take the width it costs for nothing. An app that wants one there anyway
            // says so - `leading_set` is a decoration in that case and the door in this one, so
            // its own picture opens the calendar rather than sitting beside a second mark.
            bool door = !options.no_calendar;
            decorations.leading_set = options.leading_set ? options.leading_set : (door ? &builtin_icons() : nullptr);
            decorations.leading_icon = options.leading_set ? options.leading_icon : _builtin_icon("calendar");
            decorations.leading_text = options.leading_text;
            decorations.leading_opens = door;
            decorations.leading_label = "calendar";
            decorations.clear_button = options.clear_button;
            decorations.has_value = date_time_valid(*value);
            decorations.invalid = options.invalid;
            decorations.read_only = options.read_only;

            _date_field_t frame = _date_frame(builder, label, pattern, values, 1, names, options.width, decorations, !options.no_calendar, options.auto_focus, options.focus, source);
            event = {.changed = frame.edit.changed, .committed = frame.edit.committed, .cancelled = frame.edit.cancelled, .activated = frame.edit.activated, .deactivated = frame.edit.deactivated}; // by name: `field_event_t` grows in its middle
            if (frame.trailing.cleared)
            {
                *value = {};
                event.changed = true;
                event.committed = true;
            }
            if (!options.no_calendar && begin_floating(builder, frame.layer, _popup_box(builder, popup_kind_t::panel, 0.0f), {}, source))
            {
                if (calendar(builder, "##calendar", value,
                             {.minimum = options.minimum,
                              .maximum = options.maximum,
                              .day = options.day,
                              .user_data = options.user_data,
                              .week_start = options.week_start,
                              .week_numbers = options.week_numbers,
                              .adjacent_days = options.adjacent_days,
                              .today_button = options.today_button,
                              .today = options.today,
                              .read_only = options.read_only},
                             source))
                {
                    event.changed = true;
                    event.committed = true;
                    close(builder, frame.layer); // a day picked is the whole answer: the calendar closes with it
                }
                end_floating(builder);
            }
            return event;
        }

        field_event_t date_range_field(builder_t builder, const char *label, date_time_t *start, date_time_t *end, const date_range_field_options_t &options,
                                       source_t source)
        {
            field_event_t event = {};
            if (!start || !end)
            {
                set_error("ui::date_range_field: both ends are required");
                return event;
            }
            // The option, where set, wins - `box_t::source`'s rule, and every field's. It was read by
            // nothing here.
            source = options.source.file ? options.source : source;
            const date_time_names_t *names = options.names ? options.names : date_time_names_english();
            const char *format = options.format ? options.format : DATE_FORMAT_DEFAULT;
            // One run of segments over two dates with the separator between, so the caret walks
            // from the start's last part to the end's first with nothing to special-case - and a
            // calendar before each end, because a field holding two dates has two things to mark
            // and one door at the frame's leading edge can only stand before the first of them.
            const shapes::figure_set_t *marks = options.leading_set ? options.leading_set : &builtin_icons();
            uint32_t mark = options.leading_set ? options.leading_icon : _builtin_icon("calendar");
            _segments_t pattern = {};
            _segments_glyph(&pattern, marks, mark, 0);
            _segments_append(&pattern, format, 0);
            _segments_literal(&pattern, options.separator ? options.separator : RANGE_SEPARATOR_DEFAULT, 0);
            _segments_glyph(&pattern, marks, mark, 1);
            _segments_append(&pattern, format, 1);
            // Each end holds the other as a limit, so a typed value cannot cross over any more
            // than a picked one can.
            _segment_value_t values[2] = {
                {start, options.minimum, date_time_valid(*end) ? *end : options.maximum, options.today},
                {end, date_time_valid(*start) ? *start : options.minimum, options.maximum, options.today},
            };

            _field_decorations_t decorations = {};
            decorations.clear_button = options.clear_button;
            decorations.has_value = date_time_valid(*start) || date_time_valid(*end);
            decorations.invalid = options.invalid;
            decorations.read_only = options.read_only;

            _date_field_t frame = _date_frame(builder, label, pattern, values, 2, names, options.width, decorations, true, options.auto_focus, options.focus, source);
            event = {.changed = frame.edit.changed, .committed = frame.edit.committed, .cancelled = frame.edit.cancelled, .activated = frame.edit.activated, .deactivated = frame.edit.deactivated}; // by name: `field_event_t` grows in its middle
            if (frame.trailing.cleared)
            {
                *start = {};
                *end = {};
                event.changed = true;
                event.committed = true;
            }
            if (begin_floating(builder, frame.layer, _popup_box(builder, popup_kind_t::panel, 0.0f), {}, source))
            {
                begin_box(builder, {.id = "body", .direction = direction_t::row, .gap = points(_metrics(builder).spacing_x * 2.0f), .source = source}, source);
                if (options.presets && options.preset_count)
                {
                    // The app's own spans: a library cannot know what "last quarter" means to a
                    // fiscal year, so the names and the dates are both the caller's.
                    begin_box(builder, {.id = "presets", .width = fixed(120.0f), .gap = points(2.0f), .source = source}, source);
                    for (uint32_t index = 0; index < options.preset_count; index++)
                    {
                        if (_menu_row(builder, options.presets[index].label, _same_day(*start, options.presets[index].start) && _same_day(*end, options.presets[index].end),
                                      false, source))
                        {
                            *start = options.presets[index].start;
                            *end = options.presets[index].end;
                            event.changed = true;
                            event.committed = true;
                        }
                    }
                    end_box(builder);
                }
                // Picking runs start-then-end: the first press sets the start and arms the end,
                // and the grid previews the span to whatever day is hovered until the second.
                bool arming = date_time_valid(*start) && !date_time_valid(*end);
                date_time_t picked_day = arming ? *end : *start;
                if (calendar(builder, "##calendar", &picked_day,
                             {.minimum = options.minimum,
                              .maximum = options.maximum,
                              .day = options.day,
                              .user_data = options.user_data,
                              .week_start = options.week_start,
                              .months = maximum(options.months, 2u),
                              .range_start = *start,
                              .range_end = *end,
                              .range_preview = true,
                              .week_numbers = options.week_numbers,
                              .today_button = options.today_button,
                              .today = options.today,
                              .read_only = options.read_only},
                             source))
                {
                    if (arming)
                    {
                        // Backwards is the same span: the day that comes first is the start.
                        if (date_time_compare(picked_day, *start) < 0)
                        {
                            *end = *start;
                            *start = picked_day;
                        }
                        else
                        {
                            *end = picked_day;
                        }
                        close(builder, frame.layer); // the span is complete
                    }
                    else
                    {
                        *start = picked_day;
                        *end = {};
                    }
                    event.changed = true;
                    event.committed = true;
                }
                end_box(builder);
                end_floating(builder);
            }
            return event;
        }

        field_event_t time_field(builder_t builder, const char *label, date_time_t *value, const time_field_options_t &options, source_t source)
        {
            field_event_t event = {};
            if (!value)
            {
                set_error("ui::time_field: a time is required");
                return event;
            }
            // The option, where set, wins - `box_t::source`'s rule, and every field's. It was read by
            // nothing here.
            source = options.source.file ? options.source : source;
            const date_time_names_t *names = options.names ? options.names : date_time_names_english();
            uint32_t step = maximum(options.step, 1u);
            uint32_t earliest = options.earliest_minute;
            uint32_t latest = options.latest_minute > options.earliest_minute ? options.latest_minute : 24u * 60u - 1u;

            _segments_t pattern = {};
            _segments_append(&pattern, options.hour12 ? (options.seconds ? "hh:mm:ss A" : "hh:mm A") : (options.seconds ? "HH:mm:ss" : "HH:mm"), 0);
            // The time half's bounds are minutes of the day on whatever date the value carries,
            // so the segments clamp to them exactly as a date field's clamp to its range.
            date_time_t floor_time = date_time_valid(*value) ? *value : _today(options.today);
            date_time_t ceiling_time = floor_time;
            floor_time.hour = (uint8_t)(earliest / 60u);
            floor_time.minute = (uint8_t)(earliest % 60u);
            floor_time.second = 0;
            ceiling_time.hour = (uint8_t)(latest / 60u);
            ceiling_time.minute = (uint8_t)(latest % 60u);
            ceiling_time.second = 59;
            _segment_value_t values[1] = {{value, floor_time, ceiling_time, options.today}};

            _field_decorations_t decorations = {};
            // The clock is the door to the list, and there is only one when `list` asks for it -
            // the same rule the calendar follows: no layer, no mark.
            decorations.leading_set = options.leading_set ? options.leading_set : (options.list ? &builtin_icons() : nullptr);
            decorations.leading_icon = options.leading_set ? options.leading_icon : _builtin_icon("clock");
            decorations.leading_text = options.leading_text;
            decorations.leading_opens = options.list;
            decorations.leading_label = "clock";
            decorations.clear_button = options.clear_button;
            decorations.has_value = date_time_valid(*value);
            decorations.invalid = options.invalid;
            decorations.read_only = options.read_only;

            _date_field_t frame = _date_frame(builder, label, pattern, values, 1, names, options.width, decorations, options.list, options.auto_focus, options.focus, source);
            event = {.changed = frame.edit.changed, .committed = frame.edit.committed, .cancelled = frame.edit.cancelled, .activated = frame.edit.activated, .deactivated = frame.edit.deactivated}; // by name: `field_event_t` grows in its middle
            if (frame.trailing.cleared)
            {
                *value = {};
                event.changed = true;
                event.committed = true;
            }
            if (options.list && begin_floating(builder, frame.layer, _popup_box(builder, popup_kind_t::menu, 0.0f), {}, source))
            {
                date_time_t base = date_time_valid(*value) ? *value : _today(options.today);
                uint32_t current = date_time_valid(*value) ? (uint32_t)value->hour * 60u + value->minute : TIME_LIST_MAXIMUM;
                uint64_t list = frame.layer;
                for (uint32_t minute = earliest; minute <= latest; minute += step)
                {
                    char row[16] = {};
                    date_time_t at = base;
                    at.hour = (uint8_t)(minute / 60u);
                    at.minute = (uint8_t)(minute % 60u);
                    at.second = 0;
                    date_time_to_string(row, sizeof(row), at, options.hour12 ? "h:mm A" : "HH:mm", names);
                    bool chosen = current / step * step == minute && current <= latest;
                    if (_menu_row(builder, format(builder, "%s", row), chosen, false, source) && !options.read_only)
                    {
                        *value = at;
                        event.changed = true;
                        event.committed = true;
                        close(builder, list);
                    }
                    if (chosen)
                    {
                        _reveal_element(builder, list, id(builder, format(builder, "%s", row)));
                    }
                }
                end_floating(builder);
            }
            return event;
        }

        field_event_t datetime_field(builder_t builder, const char *label, date_time_t *value, const datetime_field_options_t &options, source_t source)
        {
            field_event_t event = {};
            if (!value)
            {
                set_error("ui::datetime_field: a value is required");
                return event;
            }
            // The option, where set, wins - `box_t::source`'s rule, and every field's. It was read by
            // nothing here.
            source = options.source.file ? options.source : source;
            // The two fields in one run over one value: the date half writes the date and leaves
            // the clock, the time half writes the clock and leaves the date, so nothing has to
            // reconcile them.
            _metrics_t metrics = _metrics(builder);
            // Both halves are given widths, so the run is given their sum: an input group with
            // no width of its own grows into the room it is offered (as every field in one
            // does), and a run wider than its two halves would show its own fill past them.
            float32_t whole = options.width;
            float32_t time_width = options.time_width > 0.0f ? options.time_width
                                                             : (whole > 0.0f ? whole / 3.0f : (options.seconds ? DATETIME_TIME_SECONDS_WIDTH : DATETIME_TIME_WIDTH));
            float32_t date_width = whole > 0.0f ? maximum(whole - time_width, 0.0f) : DATETIME_DATE_WIDTH;
            const char *visible = _visible_label(builder, label);
            bool labelled = visible && visible[0];
            if (labelled)
            {
                begin_box(builder,
                          {.width = whole > 0.0f ? fit() : grow(),
                           .direction = direction_t::row,
                           .gap = points(metrics.spacing_x),
                           .align_y = alignment_t::center,
                           .source = source},
                          source);
            }
            begin_input_group(builder, {.id = label, .width = date_width + time_width, .disabled = false}, source);
            field_event_t date_half = date_field(builder, "##date", value,
                                                 {.format = options.date_format,
                                                  .minimum = options.minimum,
                                                  .maximum = options.maximum,
                                                  .day = options.day,
                                                  .user_data = options.user_data,
                                                  .week_start = options.week_start,
                                                  .width = date_width,
                                                  .today_button = options.today_button,
                                                  .today = options.today,
                                                  .read_only = options.read_only,
                                                  .invalid = options.invalid,
                                                  .names = options.names},
                                                 source);
            field_event_t time_half = time_field(builder, "##time", value,
                                                 {.hour12 = options.hour12,
                                                  .seconds = options.seconds,
                                                  .step = options.step,
                                                  .earliest_minute = options.earliest_minute,
                                                  .latest_minute = options.latest_minute,
                                                  .today = options.today,
                                                  .width = time_width,
                                                  .list = options.time_list,
                                                  .read_only = options.read_only,
                                                  .invalid = options.invalid,
                                                  .names = options.names},
                                                 source);
            end_input_group(builder);
            if (labelled)
            {
                text(builder, visible, {.source = source}, source);
                end_box(builder);
            }
            event.changed = date_half.changed || time_half.changed;
            event.committed = date_half.committed || time_half.committed;
            event.cancelled = date_half.cancelled || time_half.cancelled;
            event.activated = date_half.activated || time_half.activated;
            event.deactivated = date_half.deactivated || time_half.deactivated;
            return event;
        }
    } // namespace ui
} // namespace pyco
